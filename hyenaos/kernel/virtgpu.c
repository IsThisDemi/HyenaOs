/* kernel/virtgpu.c — Driver virtio-gpu (modern PCI 1.0) per HyenaOS
 *
 * Usa il transport modern virtio PCI 1.0 (MMIO tramite capability list PCI),
 * compatibile con QEMU >= 5.0 che non espone un I/O BAR legacy.
 *
 * Sequenza:
 *   1. Individua il dispositivo PCI virtio-gpu (vendor=0x1AF4, did=0x1050 o
 *      subsys=0x0010).
 *   2. Scansiona la capability list PCI per trovare COMMON_CFG e NOTIFY_CFG.
 *   3. Mappa le regioni MMIO dei BAR tramite fb_map_mmio().
 *   4. Inizializza il controller virtio via MMIO (feature negotiation, vqueue).
 *   5. Esegue GET_DISPLAY_INFO → RESOURCE_CREATE_2D → ATTACH_BACKING →
 *      SET_SCANOUT.
 *   6. Chiama fb_init() con il framebuffer PMM (low memory, già mappato).
 *   7. virtgpu_flush_pending() → TRANSFER_TO_HOST_2D + RESOURCE_FLUSH.
 */

#include "../include/virtgpu.h"
#include "../include/pci.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include "../include/fb.h"
#include "../include/serial.h"
#include <stdint.h>
#include <stddef.h>

/* ── Debug helpers (serial) ─────────────────────────────────────────────── */
static void dbg_str(const char *s) { for (; *s; s++) serial_putchar(*s); }
static void dbg_hex(uint32_t v) {
    static const char *h = "0123456789ABCDEF";
    dbg_str("0x");
    for (int i = 28; i >= 0; i -= 4) serial_putchar(h[(v>>i)&0xF]);
}

/* ── Virtio PCI capability types ────────────────────────────────────────── */
#define VIRTIO_PCI_CAP_COMMON_CFG  1u
#define VIRTIO_PCI_CAP_NOTIFY_CFG  2u
#define VIRTIO_PCI_CAP_ISR_CFG     3u
#define VIRTIO_PCI_CAP_DEVICE_CFG  4u

/* ── Common config register offsets ─────────────────────────────────────── */
#define VCCFG_DEVICE_FEATURE_SEL   0u
#define VCCFG_DEVICE_FEATURE       4u
#define VCCFG_DRIVER_FEATURE_SEL   8u
#define VCCFG_DRIVER_FEATURE      12u
#define VCCFG_MSIX_CONFIG         16u
#define VCCFG_NUM_QUEUES          18u
#define VCCFG_DEVICE_STATUS       20u
#define VCCFG_CONFIG_GEN          21u
#define VCCFG_QUEUE_SEL           22u
#define VCCFG_QUEUE_SIZE          24u
#define VCCFG_QUEUE_MSIX_VECTOR   26u
#define VCCFG_QUEUE_ENABLE        28u
#define VCCFG_QUEUE_NOTIFY_OFF    30u
#define VCCFG_QUEUE_DESC          32u
#define VCCFG_QUEUE_DRIVER        40u
#define VCCFG_QUEUE_DEVICE        48u

/* ── Virtio status bits ──────────────────────────────────────────────────── */
#define VSTS_ACKNOWLEDGE  0x01u
#define VSTS_DRIVER       0x02u
#define VSTS_DRIVER_OK    0x04u
#define VSTS_FEATURES_OK  0x08u
#define VSTS_FAILED       0x80u

/* ── Virtio GPU command types ────────────────────────────────────────────── */
#define VIRTIO_GPU_CMD_GET_DISPLAY_INFO        0x0100u
#define VIRTIO_GPU_CMD_RESOURCE_CREATE_2D      0x0101u
#define VIRTIO_GPU_CMD_SET_SCANOUT             0x0103u
#define VIRTIO_GPU_CMD_RESOURCE_FLUSH          0x0104u
#define VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D     0x0105u
#define VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING 0x0106u
#define VIRTIO_GPU_RESP_OK_NODATA              0x1100u
#define VIRTIO_GPU_RESP_OK_DISPLAY_INFO        0x1101u
#define VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM       2u

/* ── Strutture GPU ──────────────────────────────────────────────────────── */
typedef struct __attribute__((packed)) {
    uint32_t type;
    uint32_t flags;
    uint64_t fence_id;
    uint32_t ctx_id;
    uint32_t padding;
} gpu_hdr_t;

typedef struct __attribute__((packed)) {
    uint32_t x, y, width, height;
} gpu_rect_t;

typedef struct __attribute__((packed)) {
    gpu_hdr_t hdr;
    struct {
        gpu_rect_t r;
        uint32_t   enabled;
        uint32_t   flags;
    } pmodes[16];
} gpu_display_info_t;

typedef struct __attribute__((packed)) {
    gpu_hdr_t hdr;
    uint32_t  resource_id;
    uint32_t  format;
    uint32_t  width;
    uint32_t  height;
} gpu_create2d_t;

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t length;
    uint32_t padding;
} gpu_mem_entry_t;

typedef struct __attribute__((packed)) {
    gpu_hdr_t hdr;
    uint32_t  resource_id;
    uint32_t  nr_entries;
} gpu_attach_t;

typedef struct __attribute__((packed)) {
    gpu_hdr_t  hdr;
    gpu_rect_t r;
    uint32_t   scanout_id;
    uint32_t   resource_id;
} gpu_set_scanout_t;

typedef struct __attribute__((packed)) {
    gpu_hdr_t  hdr;
    gpu_rect_t r;
    uint64_t   offset;
    uint32_t   resource_id;
    uint32_t   padding;
} gpu_transfer_t;

typedef struct __attribute__((packed)) {
    gpu_hdr_t  hdr;
    gpu_rect_t r;
    uint32_t   resource_id;
    uint32_t   padding;
} gpu_flush_t;

/* ── Strutture virtqueue ─────────────────────────────────────────────────── */
#define VQUEUE_SIZE 8u

typedef struct __attribute__((packed)) {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} vq_desc_t;

typedef struct __attribute__((packed)) {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[VQUEUE_SIZE];
    uint16_t used_event;
} vq_avail_t;

typedef struct __attribute__((packed)) {
    uint32_t id;
    uint32_t len;
} vq_used_elem_t;

typedef struct __attribute__((packed)) {
    uint16_t       flags;
    uint16_t       idx;
    vq_used_elem_t ring[VQUEUE_SIZE];
    uint16_t       avail_event;
} vq_used_t;

/* ── Stato driver ────────────────────────────────────────────────────────── */
static vq_desc_t  *g_desc      = 0;
static vq_avail_t *g_avail     = 0;
static vq_used_t  *g_used      = 0;
static uint8_t    *g_req_page  = 0;
static uint8_t    *g_resp_page = 0;

static uint8_t  *g_fbmem      = 0;
static uint32_t  g_fb_nframes = 0;
static uint32_t  g_fb_width   = 0;
static uint32_t  g_fb_height  = 0;

static int      g_ready           = 0;
static uint16_t g_used_last       = 0;
static uint16_t g_queue_notify_off = 0;
static uint32_t g_notify_mult     = 0;

/* MMIO base pointers (set dopo fb_map_mmio + scan caps) */
static volatile uint8_t *g_common = 0;  /* virtio common config MMIO */
static volatile uint8_t *g_notify = 0;  /* virtio notify MMIO base   */

/* ── MMIO helpers (common config) ───────────────────────────────────────── */
static inline uint8_t  cm_r8 (uint32_t o){return *(volatile uint8_t *)(g_common+o);}
static inline uint16_t cm_r16(uint32_t o){return *(volatile uint16_t*)(g_common+o);}
static inline void cm_w8 (uint32_t o,uint8_t  v){*(volatile uint8_t *)(g_common+o)=v;}
static inline void cm_w16(uint32_t o,uint16_t v){*(volatile uint16_t*)(g_common+o)=v;}
static inline void cm_w32(uint32_t o,uint32_t v){*(volatile uint32_t*)(g_common+o)=v;}
/* 64-bit split in due write da 32 bit per massima compatibilità */
static inline void cm_w64(uint32_t o,uint64_t v){
    cm_w32(o,     (uint32_t)v);
    cm_w32(o + 4, (uint32_t)(v >> 32));
}

/* ── Cerca virtio-gpu PCI ────────────────────────────────────────────────── */
static int pci_find_virtgpu(uint8_t *bus_o, uint8_t *dev_o, uint8_t *func_o) {
    for (uint8_t bus = 0; bus < 32; bus++) {
        for (uint8_t d = 0; d < 32; d++) {
            uint32_t id0 = pci_read32(bus, d, 0, 0);
            if ((id0 & 0xFFFFu) != 0x1AF4u) continue;
            /* Modern virtio-gpu: device ID 0x1050 */
            uint16_t did = (uint16_t)(id0 >> 16);
            if (did == 0x1050u) { *bus_o=bus; *dev_o=d; *func_o=0; return 1; }
            /* Legacy subsystem device ID 0x0010 */
            uint32_t sub = pci_read32(bus, d, 0, 0x2Cu);
            if ((uint16_t)(sub >> 16) == 0x0010u) {
                *bus_o=bus; *dev_o=d; *func_o=0; return 1;
            }
        }
    }
    return 0;
}

/* ── Scansiona PCI capability list per virtio transport ─────────────────── */
static int scan_virtio_caps(uint8_t bus, uint8_t dev, uint8_t func,
                            uint64_t *common_phys, uint32_t *common_bar_off,
                            uint64_t *notify_phys, uint32_t *notify_bar_off,
                            uint32_t *notify_mult_out) {
    /* Il capability pointer è al byte 0x34 dello spazio config PCI */
    uint8_t cap_ptr = (uint8_t)(pci_read32(bus, dev, func, 0x34) & 0xFCu);
    if (cap_ptr == 0) return 0;

    int found_common = 0, found_notify = 0;
    int iter = 0;

    while (cap_ptr != 0 && ++iter < 32) {
        /* [cap_vndr | cap_next | cap_len | cfg_type] */
        uint32_t w0 = pci_read32(bus, dev, func, cap_ptr);
        uint8_t cap_vndr = (uint8_t)(w0        & 0xFFu);
        uint8_t cap_next = (uint8_t)((w0 >>  8) & 0xFFu);
        uint8_t cfg_type = (uint8_t)((w0 >> 24) & 0xFFu);

        if (cap_vndr == 0x09u) {  /* Vendor-specific */
            /* [bar | pad | pad | pad] */
            uint32_t w1 = pci_read32(bus, dev, func, (uint8_t)(cap_ptr + 4u));
            uint8_t  bar = (uint8_t)(w1 & 0xFFu);
            /* offset within BAR */
            uint32_t bar_off = pci_read32(bus, dev, func, (uint8_t)(cap_ptr + 8u));

            /* Leggi indirizzo fisico del BAR */
            uint32_t raw = pci_bar(bus, dev, func, (int)bar);
            uint64_t phys = (uint64_t)(raw & ~0xFu);
            if (((raw >> 1) & 3u) == 2u) {  /* 64-bit BAR */
                uint32_t hi = pci_bar(bus, dev, func, (int)(bar + 1));
                phys |= ((uint64_t)hi << 32);
            }

            if (cfg_type == VIRTIO_PCI_CAP_COMMON_CFG && !found_common) {
                *common_phys    = phys;
                *common_bar_off = bar_off;
                found_common = 1;
                dbg_str("[virtgpu] common_cfg bar="); dbg_hex(bar);
                dbg_str(" phys="); dbg_hex((uint32_t)phys);
                dbg_str("+"); dbg_hex(bar_off); dbg_str("\n");
            } else if (cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG && !found_notify) {
                *notify_phys    = phys;
                *notify_bar_off = bar_off;
                *notify_mult_out = pci_read32(bus, dev, func,
                                             (uint8_t)(cap_ptr + 16u));
                found_notify = 1;
                dbg_str("[virtgpu] notify_cfg bar="); dbg_hex(bar);
                dbg_str(" phys="); dbg_hex((uint32_t)phys);
                dbg_str("+"); dbg_hex(bar_off);
                dbg_str(" mult="); dbg_hex(*notify_mult_out); dbg_str("\n");
            }
        }
        cap_ptr = cap_next;
    }

    return (found_common && found_notify) ? 1 : 0;
}

/* ── Setup virtqueue 0 (controlq) — modern transport ────────────────────── */
static int vq_init(void) {
    cm_w16(VCCFG_QUEUE_SEL, 0u);
    uint16_t qsize = cm_r16(VCCFG_QUEUE_SIZE);
    dbg_str("[virtgpu] queue_size="); dbg_hex(qsize); dbg_str("\n");
    if (qsize == 0u || qsize < 2u) return 0;
    if (qsize > VQUEUE_SIZE) qsize = (uint16_t)VQUEUE_SIZE;

    /* Alloca 2 pagine fisiche per la virtqueue */
    uint8_t *page0 = (uint8_t *)pmm_alloc_frame();  /* desc + avail */
    uint8_t *page1 = (uint8_t *)pmm_alloc_frame();  /* used          */
    if (!page0 || !page1) return 0;
    for (int i = 0; i < 4096; i++) { page0[i] = 0; page1[i] = 0; }

    g_desc  = (vq_desc_t  *)page0;
    g_avail = (vq_avail_t *)(page0 + qsize * sizeof(vq_desc_t));
    g_used  = (vq_used_t  *)page1;

    g_req_page  = (uint8_t *)pmm_alloc_frame();
    g_resp_page = (uint8_t *)pmm_alloc_frame();
    if (!g_req_page || !g_resp_page) return 0;
    for (int i = 0; i < 4096; i++) { g_req_page[i] = 0; g_resp_page[i] = 0; }

    /* Comunica le physical address del descriptor/avail/used al dispositivo */
    cm_w64(VCCFG_QUEUE_DESC,   v2p(page0));
    cm_w64(VCCFG_QUEUE_DRIVER, v2p(g_avail));
    cm_w64(VCCFG_QUEUE_DEVICE, v2p(page1));

    /* Leggi il notify offset specifico per questa queue */
    g_queue_notify_off = cm_r16(VCCFG_QUEUE_NOTIFY_OFF);

    /* Abilita la queue */
    cm_w16(VCCFG_QUEUE_ENABLE, 1u);

    g_used_last = 0;
    return 1;
}

/* ── Invia req+resp alla controlq e aspetta risposta ────────────────────── */
static int vq_send(uint32_t req_len, uint32_t resp_len) {
    uint32_t req_phys  = (uint32_t)v2p(g_req_page);
    uint32_t resp_phys = (uint32_t)v2p(g_resp_page);

    g_desc[0].addr  = req_phys;
    g_desc[0].len   = req_len;
    g_desc[0].flags = 0x01u;   /* NEXT */
    g_desc[0].next  = 1u;

    g_desc[1].addr  = resp_phys;
    g_desc[1].len   = resp_len;
    g_desc[1].flags = 0x02u;   /* WRITE */
    g_desc[1].next  = 0u;

    uint16_t idx = g_avail->idx & (VQUEUE_SIZE - 1u);
    g_avail->ring[idx] = 0u;
    __asm__ volatile("mfence" ::: "memory");
    g_avail->idx++;
    __asm__ volatile("mfence" ::: "memory");

    /* Notifica la GPU: scrive il queue index nella notify region (MMIO) */
    uint32_t notify_off = (uint32_t)g_queue_notify_off * g_notify_mult;
    *(volatile uint16_t *)(g_notify + notify_off) = 0u;  /* queue index 0 */

    /* Polling: aspetta che la used ring avanzi (max 10M iterazioni) */
    for (int i = 0; i < 10000000; i++) {
        __asm__ volatile("mfence" ::: "memory");
        if (g_used->idx != g_used_last) {
            g_used_last = g_used->idx;
            return 1;
        }
    }
    dbg_str("[virtgpu] vq_send timeout\n");
    return 0;
}

/* ── Helper: imposta l'header GPU ────────────────────────────────────────── */
static void set_hdr(void *buf, uint32_t type) {
    gpu_hdr_t *h = (gpu_hdr_t *)buf;
    h->type = type; h->flags = 0; h->fence_id = 0; h->ctx_id = 0; h->padding = 0;
}

/* ── virtgpu_init ────────────────────────────────────────────────────────── */
int virtgpu_init(void) {
    uint8_t bus, dev, func;
    dbg_str("[virtgpu] init start\n");

    if (!pci_find_virtgpu(&bus, &dev, &func)) {
        dbg_str("[virtgpu] PCI device not found\n");
        return 0;
    }
    dbg_str("[virtgpu] found bus="); dbg_hex(bus);
    dbg_str(" dev="); dbg_hex(dev); dbg_str("\n");

    pci_enable_busmaster(bus, dev, func);

    /* Scansiona capability list PCI per trovare common_cfg e notify_cfg */
    uint64_t common_phys = 0, notify_phys = 0;
    uint32_t common_off  = 0, notify_off  = 0, notify_mult = 0;
    if (!scan_virtio_caps(bus, dev, func,
                          &common_phys, &common_off,
                          &notify_phys, &notify_off, &notify_mult)) {
        dbg_str("[virtgpu] no virtio caps\n");
        return 0;
    }

    /* Mappa la finestra MMIO che copre entrambi i BAR (da 0xFE000000, 32 MB).
     * Sia BAR1 (common cfg ~0xFEBD1000) sia BAR4 (notify ~0xFE000000) cadono
     * nell'intervallo 0xFE000000–0xFFFFFFFF → PDPT[3] → pdt_fb_table.        */
    uint64_t mmio_base = (common_phys < notify_phys) ? common_phys : notify_phys;
    mmio_base &= ~((uint64_t)0x1FFFFFu);  /* allinea a 2 MB */
    fb_map_mmio(mmio_base, 0x2000000u);   /* 32 MB coprono entrambi i BAR */

    g_common      = (volatile uint8_t *)(uintptr_t)(common_phys + common_off);
    g_notify      = (volatile uint8_t *)(uintptr_t)(notify_phys + notify_off);
    g_notify_mult = notify_mult;

    dbg_str("[virtgpu] common="); dbg_hex((uint32_t)(uintptr_t)g_common);
    dbg_str(" notify="); dbg_hex((uint32_t)(uintptr_t)g_notify); dbg_str("\n");

    /* ── Reset e feature negotiation ─────────────────────────────────────── */
    cm_w8(VCCFG_DEVICE_STATUS, 0u);                           /* reset       */
    cm_w8(VCCFG_DEVICE_STATUS, VSTS_ACKNOWLEDGE);
    cm_w8(VCCFG_DEVICE_STATUS, VSTS_ACKNOWLEDGE | VSTS_DRIVER);

    /* Negozia VIRTIO_F_VERSION_1 (bit 32) — indica modern interface */
    cm_w32(VCCFG_DRIVER_FEATURE_SEL, 0u);
    cm_w32(VCCFG_DRIVER_FEATURE, 0u);                         /* bits 0-31   */
    cm_w32(VCCFG_DRIVER_FEATURE_SEL, 1u);
    cm_w32(VCCFG_DRIVER_FEATURE, 1u);                         /* bit 32 = VERSION_1 */

    cm_w8(VCCFG_DEVICE_STATUS,
          VSTS_ACKNOWLEDGE | VSTS_DRIVER | VSTS_FEATURES_OK);
    /* Verifica che FEATURES_OK sia rimasto settato */
    if (!(cm_r8(VCCFG_DEVICE_STATUS) & VSTS_FEATURES_OK)) {
        dbg_str("[virtgpu] FEATURES_OK not set\n");
        cm_w8(VCCFG_DEVICE_STATUS, VSTS_FAILED);
        return 0;
    }

    /* ── Inizializza virtqueue 0 ──────────────────────────────────────────── */
    dbg_str("[virtgpu] vq_init...\n");
    if (!vq_init()) {
        dbg_str("[virtgpu] vq_init FAILED\n");
        cm_w8(VCCFG_DEVICE_STATUS, VSTS_FAILED);
        return 0;
    }
    dbg_str("[virtgpu] vq_init OK\n");

    cm_w8(VCCFG_DEVICE_STATUS,
          VSTS_ACKNOWLEDGE | VSTS_DRIVER | VSTS_FEATURES_OK | VSTS_DRIVER_OK);

    /* ── GET_DISPLAY_INFO: scopri la risoluzione preferita ────────────────── */
    set_hdr(g_req_page, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
    uint32_t w = 1920u, h = 1080u;
    if (vq_send((uint32_t)sizeof(gpu_hdr_t), (uint32_t)sizeof(gpu_display_info_t))) {
        gpu_display_info_t *di = (gpu_display_info_t *)g_resp_page;
        if (di->hdr.type == VIRTIO_GPU_RESP_OK_DISPLAY_INFO &&
            di->pmodes[0].enabled && di->pmodes[0].r.width >= 640u) {
            w = di->pmodes[0].r.width;
            h = di->pmodes[0].r.height;
        }
    }
    if (w > 1920u) w = 1920u;
    if (h > 1080u) h = 1080u;
    dbg_str("[virtgpu] display "); dbg_hex(w); dbg_str("x"); dbg_hex(h); dbg_str("\n");

    /* ── Alloca framebuffer fisico (PMM, low memory già identity-mappato) ─── */
    uint32_t fb_bytes = w * h * 4u;
    uint32_t n_frames = (fb_bytes + 4095u) / 4096u;
    uint8_t *fb_mem   = (uint8_t *)pmm_alloc_frames(n_frames);
    if (!fb_mem) { cm_w8(VCCFG_DEVICE_STATUS, VSTS_FAILED); return 0; }
    for (uint32_t i = 0; i < fb_bytes; i++) fb_mem[i] = 0;
    g_fbmem = fb_mem; g_fb_nframes = n_frames;
    g_fb_width = w; g_fb_height = h;

    /* ── RESOURCE_CREATE_2D ────────────────────────────────────────────────── */
    {
        gpu_create2d_t *c2d = (gpu_create2d_t *)g_req_page;
        set_hdr(c2d, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
        c2d->resource_id = 1u;
        c2d->format      = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
        c2d->width       = w;
        c2d->height      = h;
        set_hdr(g_resp_page, 0u);
        dbg_str("[virtgpu] CREATE_2D... ");
        if (!vq_send((uint32_t)sizeof(gpu_create2d_t), (uint32_t)sizeof(gpu_hdr_t)))
            goto fail;
        if (((gpu_hdr_t *)g_resp_page)->type != VIRTIO_GPU_RESP_OK_NODATA) {
            dbg_str("bad resp=");
            dbg_hex(((gpu_hdr_t *)g_resp_page)->type); dbg_str("\n");
            goto fail;
        }
        dbg_str("OK\n");
    }

    /* ── RESOURCE_ATTACH_BACKING ───────────────────────────────────────────── */
    {
        gpu_attach_t    *at = (gpu_attach_t *)g_req_page;
        gpu_mem_entry_t *me = (gpu_mem_entry_t *)(g_req_page + sizeof(gpu_attach_t));
        set_hdr(at, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
        at->resource_id = 1u;
        at->nr_entries  = 1u;
        me->addr    = v2p(fb_mem);
        me->length  = fb_bytes;
        me->padding = 0u;
        set_hdr(g_resp_page, 0u);
        uint32_t req_sz = (uint32_t)sizeof(gpu_attach_t) + (uint32_t)sizeof(gpu_mem_entry_t);
        if (!vq_send(req_sz, (uint32_t)sizeof(gpu_hdr_t))) goto fail;
        if (((gpu_hdr_t *)g_resp_page)->type != VIRTIO_GPU_RESP_OK_NODATA) goto fail;
    }

    /* ── SET_SCANOUT ───────────────────────────────────────────────────────── */
    {
        gpu_set_scanout_t *ss = (gpu_set_scanout_t *)g_req_page;
        set_hdr(ss, VIRTIO_GPU_CMD_SET_SCANOUT);
        ss->r.x        = 0u; ss->r.y      = 0u;
        ss->r.width    = w;  ss->r.height = h;
        ss->scanout_id  = 0u;
        ss->resource_id = 1u;
        set_hdr(g_resp_page, 0u);
        if (!vq_send((uint32_t)sizeof(gpu_set_scanout_t),
                     (uint32_t)sizeof(gpu_hdr_t))) goto fail;
        if (((gpu_hdr_t *)g_resp_page)->type != VIRTIO_GPU_RESP_OK_NODATA) goto fail;
    }

    /* ── Inizializza fb.c con il framebuffer virtio ──────────────────────── */
    /* Formato BGRX: b_pos=0, g_pos=8, r_pos=16, X=24.
     * fb_init con addr in low memory (<128MB) non richiama fb_map_region.    */
    fb_init((uint64_t)(uintptr_t)fb_mem,
            w, h,
            w * 4u,   /* pitch */
            32u,
            16u, 8u,  /* R */
             8u, 8u,  /* G */
             0u, 8u); /* B */

    g_ready = 1;
    dbg_str("[virtgpu] init OK — "); dbg_hex(w); dbg_str("x"); dbg_hex(h); dbg_str("\n");
    return 1;

fail:
    pmm_free_frames(fb_mem, n_frames);
    cm_w8(VCCFG_DEVICE_STATUS, VSTS_FAILED);
    return 0;
}

/* ── virtgpu_flush_pending ───────────────────────────────────────────────── */
/* Trasferisce+flusha SOLO la regione [x,y,w,h] → host: molto più economico del
 * full-screen (8MB) quando cambia solo una parte (es. un frame di gioco).     */
void virtgpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g_ready || w == 0 || h == 0) return;
    if (x >= g_fb_width || y >= g_fb_height) return;
    if (x + w > g_fb_width)  w = g_fb_width  - x;
    if (y + h > g_fb_height) h = g_fb_height - y;
    uint64_t offset = ((uint64_t)y * g_fb_width + x) * 4ull;  /* 32bpp */

    gpu_transfer_t *tf = (gpu_transfer_t *)g_req_page;
    set_hdr(tf, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    tf->r.x = x; tf->r.y = y; tf->r.width = w; tf->r.height = h;
    tf->offset = offset; tf->resource_id = 1u; tf->padding = 0u;
    set_hdr(g_resp_page, 0u);
    if (!vq_send((uint32_t)sizeof(gpu_transfer_t), (uint32_t)sizeof(gpu_hdr_t))) return;

    gpu_flush_t *fl = (gpu_flush_t *)g_req_page;
    set_hdr(fl, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    fl->r.x = x; fl->r.y = y; fl->r.width = w; fl->r.height = h;
    fl->resource_id = 1u; fl->padding = 0u;
    set_hdr(g_resp_page, 0u);
    vq_send((uint32_t)sizeof(gpu_flush_t), (uint32_t)sizeof(gpu_hdr_t));
}

void virtgpu_flush_pending(void) {
    virtgpu_flush_rect(0u, 0u, g_fb_width, g_fb_height);
}

int virtgpu_ready(void) { return g_ready; }
