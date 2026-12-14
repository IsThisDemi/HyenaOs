/* virtio_gpu.c — driver virtio-gpu 2D su virtio-mmio legacy v1 (M-ARM.8).
 *
 * Usa la control virtqueue (coda 0) per la sequenza classica:
 *   RESOURCE_CREATE_2D → RESOURCE_ATTACH_BACKING → SET_SCANOUT →
 *   TRANSFER_TO_HOST_2D → RESOURCE_FLUSH
 * così un framebuffer in RAM (0x00RRGGBB) viene mostrato a schermo.
 * Riusa la split virtqueue di M-ARM.6. */
#include <stdint.h>
#include "arm64.h"
#include "platform.h"

#define UART0_DR UART0_DR_REG
static void up(const char *s){ while(*s){ if(*s=='\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uh(uint64_t v){ up("0x"); for(int i=60;i>=0;i-=4){int d=(v>>i)&0xf; klog_putc((uint32_t)(d<10?'0'+d:'a'+d-10));} }

#define VIO_MAGIC 0x000
#define VIO_VERSION 0x004
#define VIO_DEVICE_ID 0x008
#define VIO_DEV_FEAT 0x010
#define VIO_DRV_FEAT 0x020
#define VIO_GUEST_PGSZ 0x028
#define VIO_Q_SEL 0x030
#define VIO_Q_NUM_MAX 0x034
#define VIO_Q_NUM 0x038
#define VIO_Q_ALIGN 0x03c
#define VIO_Q_PFN 0x040
#define VIO_Q_NOTIFY 0x050
#define VIO_INT_STATUS 0x060
#define VIO_INT_ACK 0x064
#define VIO_STATUS 0x070
#define ST_ACK 1u
#define ST_DRV 2u
#define ST_DRV_OK 4u

static volatile uint8_t *g_vio;
#define REG(off) (*(volatile uint32_t *)(g_vio + (off)))

#define QSZ 8
struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vq_avail { uint16_t flags, idx; uint16_t ring[QSZ]; uint16_t used_event; };
struct vq_used_elem { uint32_t id, len; };
struct vq_used { uint16_t flags, idx; struct vq_used_elem ring[QSZ]; uint16_t avail_event; };
#define VRING_DESC_F_NEXT 1
#define VRING_DESC_F_WRITE 2

static uint8_t ctl_vq[8192] __attribute__((aligned(4096)));
#define DESC  ((struct vq_desc  *)(ctl_vq))
#define AVAIL ((struct vq_avail *)(ctl_vq + 16 * QSZ))
#define USED  ((struct vq_used  *)(ctl_vq + 4096))
static uint16_t g_seen = 0;

/* ── Comandi virtio-gpu ──────────────────────────────────────────────────── */
#define CMD_GET_DISPLAY_INFO    0x0100
#define CMD_RESOURCE_CREATE_2D  0x0101
#define CMD_RESOURCE_UNREF      0x0102
#define CMD_SET_SCANOUT         0x0103
#define CMD_RESOURCE_FLUSH      0x0104
#define CMD_TRANSFER_TO_HOST_2D 0x0105
#define CMD_RESOURCE_ATTACH_BACKING 0x0106
#define RESP_OK_NODATA          0x1100
#define FMT_B8G8R8X8            2      /* byte: B,G,R,X → parola 0x00RRGGBB LE */

struct ctrl_hdr { uint32_t type, flags; uint64_t fence_id; uint32_t ctx_id, padding; };
struct rect { uint32_t x, y, width, height; };
struct res_create_2d { struct ctrl_hdr hdr; uint32_t resource_id, format, width, height; };
struct mem_entry { uint64_t addr; uint32_t length, padding; };
struct res_attach_backing { struct ctrl_hdr hdr; uint32_t resource_id, nr_entries; struct mem_entry entry; };
struct set_scanout { struct ctrl_hdr hdr; struct rect r; uint32_t scanout_id, resource_id; };
struct transfer_2d { struct ctrl_hdr hdr; struct rect r; uint64_t offset; uint32_t resource_id, padding; };
struct res_flush { struct ctrl_hdr hdr; struct rect r; uint32_t resource_id, padding; };

#define FBW 1920
#define FBH 1080
uint32_t g_fb[FBW * FBH] __attribute__((aligned(4096)));   /* 0x00RRGGBB */

static uint8_t  g_req[512] __attribute__((aligned(16)));
static struct ctrl_hdr g_resp __attribute__((aligned(16)));

static inline void mb(void){ __asm__ volatile("dsb sy" ::: "memory"); }

/* Invia un comando dalla control queue e attende la risposta. Ritorna resp.type. */
static uint32_t gpu_cmd(const void *req, uint32_t reqlen) {
    for (uint32_t i = 0; i < reqlen; i++) g_req[i] = ((const uint8_t *)req)[i];
    g_resp.type = 0;

    DESC[0].addr = V2P(g_req);  DESC[0].len = reqlen;
    DESC[0].flags = VRING_DESC_F_NEXT; DESC[0].next = 1;
    DESC[1].addr = V2P(&g_resp); DESC[1].len = sizeof g_resp;
    DESC[1].flags = VRING_DESC_F_WRITE; DESC[1].next = 0;

    AVAIL->ring[AVAIL->idx % QSZ] = 0;
    mb(); AVAIL->idx++; mb();
    REG(VIO_Q_NOTIFY) = 0;

    uint32_t spins = 0;
    while (USED->idx == g_seen) { mb(); if (++spins > 200000000u) { up("gpu: timeout\n"); return 0; } }
    g_seen = USED->idx;
    REG(VIO_INT_ACK) = REG(VIO_INT_STATUS);
    return g_resp.type;
}

static volatile uint8_t *find_gpu(void) {
    for (int i = 0; i < 32; i++) {
        volatile uint8_t *b = virtio_mmio_slot(i);
        if (!b) break;
        if (*(volatile uint32_t *)(b + VIO_MAGIC) != 0x74726976u) continue;
        if (*(volatile uint32_t *)(b + VIO_DEVICE_ID) == 16) return b;   /* 16 = gpu */
    }
    return 0;
}

int virtio_gpu_init(void) {
    g_vio = find_gpu();
    if (!g_vio) { up("virtio-gpu: nessun device\n"); return -1; }
    up("virtio-gpu: a "); uh((uint64_t)(uintptr_t)g_vio); up(" v="); uh(REG(VIO_VERSION)); up("\n");

    REG(VIO_STATUS) = 0;
    REG(VIO_STATUS) = ST_ACK;
    REG(VIO_STATUS) = ST_ACK | ST_DRV;
    (void)REG(VIO_DEV_FEAT);
    REG(VIO_DRV_FEAT) = 0;
    REG(VIO_GUEST_PGSZ) = 4096;

    REG(VIO_Q_SEL) = 0;
    if (REG(VIO_Q_NUM_MAX) < QSZ) { up("virtio-gpu: coda piccola\n"); return -1; }
    for (unsigned k = 0; k < sizeof ctl_vq; k++) ctl_vq[k] = 0;
    REG(VIO_Q_NUM) = QSZ;
    REG(VIO_Q_ALIGN) = 4096;
    REG(VIO_Q_PFN) = (uint32_t)(V2P(ctl_vq) >> 12);
    REG(VIO_STATUS) = ST_ACK | ST_DRV | ST_DRV_OK;
    up("virtio-gpu: pronto\n");
    return 0;
}

/* Mostra il framebuffer g_fb (FBW×FBH) sullo scanout 0. */
int virtio_gpu_present(void) {
    const uint32_t RID = 1;

    struct res_create_2d c = {0};
    c.hdr.type = CMD_RESOURCE_CREATE_2D; c.resource_id = RID;
    c.format = FMT_B8G8R8X8; c.width = FBW; c.height = FBH;
    if (gpu_cmd(&c, sizeof c) != RESP_OK_NODATA) { up("gpu: create_2d fallito\n"); return -1; }

    struct res_attach_backing a = {0};
    a.hdr.type = CMD_RESOURCE_ATTACH_BACKING; a.resource_id = RID; a.nr_entries = 1;
    a.entry.addr = V2P(g_fb); a.entry.length = sizeof g_fb;
    if (gpu_cmd(&a, sizeof a) != RESP_OK_NODATA) { up("gpu: attach_backing fallito\n"); return -1; }

    struct set_scanout s = {0};
    s.hdr.type = CMD_SET_SCANOUT; s.r.width = FBW; s.r.height = FBH;
    s.scanout_id = 0; s.resource_id = RID;
    if (gpu_cmd(&s, sizeof s) != RESP_OK_NODATA) { up("gpu: set_scanout fallito\n"); return -1; }

    struct transfer_2d t = {0};
    t.hdr.type = CMD_TRANSFER_TO_HOST_2D; t.r.width = FBW; t.r.height = FBH;
    t.offset = 0; t.resource_id = RID;
    if (gpu_cmd(&t, sizeof t) != RESP_OK_NODATA) { up("gpu: transfer fallito\n"); return -1; }

    struct res_flush f = {0};
    f.hdr.type = CMD_RESOURCE_FLUSH; f.r.width = FBW; f.r.height = FBH; f.resource_id = RID;
    if (gpu_cmd(&f, sizeof f) != RESP_OK_NODATA) { up("gpu: flush fallito\n"); return -1; }

    up("virtio-gpu: frame presentato\n");
    return 0;
}

/* Aggiorna lo schermo dopo aver riscritto g_fb (risorsa/scanout già impostati
 * da virtio_gpu_present): solo transfer + flush.  Usato da fb.c (backbuf→schermo). */
int virtio_gpu_flush(void) {
    if (!g_vio) return 0;                             /* no virtio GPU: the firmware framebuffer needs no flush */
    const uint32_t RID = 1;
    struct transfer_2d t = {0};
    t.hdr.type = CMD_TRANSFER_TO_HOST_2D; t.r.width = FBW; t.r.height = FBH;
    t.offset = 0; t.resource_id = RID;
    if (gpu_cmd(&t, sizeof t) != RESP_OK_NODATA) return -1;
    struct res_flush f = {0};
    f.hdr.type = CMD_RESOURCE_FLUSH; f.r.width = FBW; f.r.height = FBH; f.resource_id = RID;
    if (gpu_cmd(&f, sizeof f) != RESP_OK_NODATA) return -1;
    return 0;
}

/* Puntatore al framebuffer virtio-gpu (per fb.c). */
unsigned int *virtio_gpu_fb(void) { return g_fb; }

/* Presents ONLY a rectangle (partial transfer + flush): a cursor move or a
 * terminal character costs a few KB instead of the whole 8 MB frame. */
int virtio_gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g_vio) return 0;                             /* no virtio GPU: the firmware framebuffer needs no flush */
    const uint32_t RID = 1;
    if (!g_vio || !w || !h) return -1;
    struct transfer_2d t = {0};
    t.hdr.type = CMD_TRANSFER_TO_HOST_2D;
    t.r.x = x; t.r.y = y; t.r.width = w; t.r.height = h;
    t.offset = (uint64_t)y * FBW * 4u + (uint64_t)x * 4u; t.resource_id = RID;
    if (gpu_cmd(&t, sizeof t) != RESP_OK_NODATA) return -1;
    struct res_flush f = {0};
    f.hdr.type = CMD_RESOURCE_FLUSH;
    f.r.x = x; f.r.y = y; f.r.width = w; f.r.height = h; f.resource_id = RID;
    if (gpu_cmd(&f, sizeof f) != RESP_OK_NODATA) return -1;
    return 0;
}
