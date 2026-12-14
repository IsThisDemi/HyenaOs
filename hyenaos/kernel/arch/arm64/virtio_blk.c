/* virtio_blk.c — driver virtio-blk su transport virtio-mmio LEGACY v1 (M-ARM.6).
 *
 * QEMU -M virt espone gli slot virtio-mmio a 0x0a00_0000 (32 slot da 0x200) in
 * versione 1 (legacy): la virtqueue è una regione CONTIGUA (desc | avail | pad |
 * used) e si comunica al device tramite QueuePFN + GuestPageSize/QueueAlign.
 * Implementa una lettura di settore sincrona (poll dell'used ring).  È
 * l'infrastruttura virtqueue riusata poi da gpu/net/input. */
#include <stdint.h>
#include "arm64.h"
#include "platform.h"
#include "blkdev.h"

#define UART0_DR UART0_DR_REG
static void up(const char *s){ while(*s){ if(*s=='\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uh(uint64_t v){ up("0x"); for(int i=60;i>=0;i-=4){int d=(v>>i)&0xf; klog_putc((uint32_t)(d<10?'0'+d:'a'+d-10));} }

/* ── Registri virtio-mmio (legacy v1) ────────────────────────────────────── */
#define VIO_MAGIC        0x000
#define VIO_VERSION      0x004
#define VIO_DEVICE_ID    0x008
#define VIO_DEV_FEAT     0x010
#define VIO_DRV_FEAT     0x020
#define VIO_GUEST_PGSZ   0x028   /* solo legacy */
#define VIO_Q_SEL        0x030
#define VIO_Q_NUM_MAX    0x034
#define VIO_Q_NUM        0x038
#define VIO_Q_ALIGN      0x03c   /* solo legacy */
#define VIO_Q_PFN        0x040   /* solo legacy */
#define VIO_Q_NOTIFY     0x050
#define VIO_INT_STATUS   0x060
#define VIO_INT_ACK      0x064
#define VIO_STATUS       0x070

#define ST_ACK 1u
#define ST_DRV 2u
#define ST_DRV_OK 4u

/* ── Disks: every virtio-blk device, each with its own queue ─────────────── */
#define QSZ 8
struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vq_avail { uint16_t flags, idx; uint16_t ring[QSZ]; uint16_t used_event; };
struct vq_used_elem { uint32_t id, len; };
struct vq_used { uint16_t flags, idx; struct vq_used_elem ring[QSZ]; uint16_t avail_event; };
#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2

struct blk_hdr { uint32_t type; uint32_t reserved; uint64_t sector; };
#define VIRTIO_BLK_T_IN  0
#define VIRTIO_BLK_T_OUT 1
#define BLK_MAX_SECTORS 128          /* 64 KB per request */
#define MAX_DISKS 8

typedef struct {
    volatile uint8_t *mmio;
    uint64_t sectors;                                 /* capacity, 512-byte sectors */
    uint16_t used_seen;
    struct blk_hdr hdr __attribute__((aligned(16)));
    volatile uint8_t status __attribute__((aligned(16)));
} vblk_t;
/* Legacy layout: descriptors at 0, avail after them, used at QueueAlign (4096). */
static uint8_t g_vqs[MAX_DISKS][8192] __attribute__((aligned(4096)));
static vblk_t g_disk[MAX_DISKS];
static int g_ndisks;
#define REGD(d, off) (*(volatile uint32_t *)((d)->mmio + (off)))
#define DESC(i)  ((struct vq_desc  *)(g_vqs[i]))
#define AVAIL(i) ((struct vq_avail *)(g_vqs[i] + 16 * QSZ))
#define USED(i)  ((struct vq_used  *)(g_vqs[i] + 4096))

static inline void mb(void){ __asm__ volatile("dsb sy" ::: "memory"); }

/* Disks in command-line order: QEMU gives the first -device the highest
 * virtio-mmio slot, so the slots are probed downwards (vda, vdb…). */
int virtio_blk_init(void) {
    if (g_ndisks) return 0;
    for (int slot = 31; slot >= 0 && g_ndisks < MAX_DISKS; slot--) {
        volatile uint8_t *b = virtio_mmio_slot(slot);
        if (!b) break;
        if (*(volatile uint32_t *)(b + VIO_MAGIC) != 0x74726976u || *(volatile uint32_t *)(b + VIO_DEVICE_ID) != 2) continue;
        int i = g_ndisks;
        vblk_t *d = &g_disk[i]; d->mmio = b;
        REGD(d, VIO_STATUS) = 0;
        REGD(d, VIO_STATUS) = ST_ACK;
        REGD(d, VIO_STATUS) = ST_ACK | ST_DRV;
        (void)REGD(d, VIO_DEV_FEAT);
        REGD(d, VIO_DRV_FEAT) = 0;                    /* legacy: no optional features */
        REGD(d, VIO_GUEST_PGSZ) = 4096;
        REGD(d, VIO_Q_SEL) = 0;
        if (REGD(d, VIO_Q_NUM_MAX) < QSZ) { up("virtio-blk: queue too small\n"); continue; }
        for (unsigned k = 0; k < sizeof g_vqs[i]; k++) g_vqs[i][k] = 0;
        REGD(d, VIO_Q_NUM)   = QSZ;
        REGD(d, VIO_Q_ALIGN) = 4096;
        REGD(d, VIO_Q_PFN)   = (uint32_t)(V2P(g_vqs[i]) >> 12);
        REGD(d, VIO_STATUS) = ST_ACK | ST_DRV | ST_DRV_OK;
        d->sectors = (uint64_t)REGD(d, 0x100) | (uint64_t)REGD(d, 0x104) << 32;   /* config: capacity */
        g_ndisks++;
        { char nm[8] = "vd?"; nm[2] = (char)('a' + i);
          extern int vblk_rw(void *, int, uint64_t, uint32_t, void *);
          blkdev_register(nm, vblk_rw, (void *)(uintptr_t)i, d->sectors, 254); }
        up("virtio-blk: vd"); klog_putc((uint32_t)('a' + i)); up(" at "); uh((uint64_t)(uintptr_t)b);
        up(", "); uh(d->sectors >> 11); up(" MB\n");
    }
    if (!g_ndisks) { up("virtio-blk: no device\n"); return -1; }
    return 0;
}
int virtio_blk_count(void) { return g_ndisks; }
uint64_t virtio_blk_sectors(int disk) { return disk >= 0 && disk < g_ndisks ? g_disk[disk].sectors : 0; }

/* Synchronous request of `count` sectors (≤ BLK_MAX_SECTORS) in one descriptor
 * chain.  IRQs are masked for the duration: the queue and header are shared and
 * the polling completes in microseconds under HVF. */
static int blk_request(int disk, uint32_t type, uint64_t sector, uint32_t count, void *buf) {
    if (disk < 0 || disk >= g_ndisks) return -1;
    vblk_t *d = &g_disk[disk];
    if (sector + count > d->sectors) return -1;       /* beyond the end of the disk */
    uint64_t daif;
    __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    d->hdr.type = type; d->hdr.reserved = 0; d->hdr.sector = sector;
    d->status = 0xff;

    struct vq_desc *desc = DESC(disk);
    desc[0].addr = V2P(&d->hdr);  desc[0].len = 16;
    desc[0].flags = VRING_DESC_F_NEXT;           desc[0].next = 1;
    desc[1].addr = V2P(buf);      desc[1].len = count * 512u;
    desc[1].flags = VRING_DESC_F_NEXT | (type == VIRTIO_BLK_T_IN ? VRING_DESC_F_WRITE : 0);
    desc[1].next = 2;
    desc[2].addr = V2P(&d->status); desc[2].len = 1;
    desc[2].flags = VRING_DESC_F_WRITE;          desc[2].next = 0;

    AVAIL(disk)->ring[AVAIL(disk)->idx % QSZ] = 0;
    mb();
    AVAIL(disk)->idx++;
    mb();
    REGD(d, VIO_Q_NOTIFY) = 0;

    /* Wait for this request's own completion (the next used-ring slot).  It is
     * never abandoned: the device owns the header, the buffer and the status
     * byte until it completes, and giving up would let the next request see
     * this one's completion as its own.  A busy host can make a request slow,
     * so the wait only warns now and then. */
    int rc = 0;
    uint16_t want = (uint16_t)(d->used_seen + 1);
    uint64_t freq, t0, now;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t0));
    uint64_t next_warn = t0 + freq * 5;
    while ((int16_t)(*(volatile uint16_t *)&USED(disk)->idx - want) < 0) {
        mb();
        __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
        if (now > next_warn) { up("virtio-blk: request slow, still waiting\n"); next_warn = now + freq * 5; }
    }
    d->used_seen = want;
    REGD(d, VIO_INT_ACK) = REGD(d, VIO_INT_STATUS);
    mb();
    if (d->status != 0) {
        static int reported;
        if (reported++ < 10) { up("virtio-blk: I/O error, status="); uh(d->status); up(" type="); uh(type); up(" sector="); uh(sector); up(" count="); uh(count); up("\n"); }
        rc = -1;
    }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    return rc;
}

/* Multi-sector read/write on any disk, split into ≤ 64 KB requests. */
int vblk_read(int disk, uint64_t sector, uint32_t count, void *buf) {
    uint8_t *p = (uint8_t *)buf;
    while (count) {
        uint32_t n = count > BLK_MAX_SECTORS ? BLK_MAX_SECTORS : count;
        if (blk_request(disk, VIRTIO_BLK_T_IN, sector, n, p) != 0) return -1;
        sector += n; count -= n; p += (uint64_t)n * 512u;
    }
    return 0;
}
int vblk_write(int disk, uint64_t sector, uint32_t count, const void *buf) {
    const uint8_t *p = (const uint8_t *)buf;
    while (count) {
        uint32_t n = count > BLK_MAX_SECTORS ? BLK_MAX_SECTORS : count;
        if (blk_request(disk, VIRTIO_BLK_T_OUT, sector, n, (void *)p) != 0) return -1;
        sector += n; count -= n; p += (uint64_t)n * 512u;
    }
    return 0;
}

/* blkdev.c's entry point for a virtio disk (ctx = its index here). */
int vblk_rw(void *ctx, int write, uint64_t sector, uint32_t count, void *buf) {
    int d = (int)(uintptr_t)ctx;
    return write ? vblk_write(d, sector, count, buf) : vblk_read(d, sector, count, buf);
}

/* The first disk (early boot messages). */
int virtio_blk_read(uint64_t sector, void *buf) { return vblk_read(0, sector, 1, buf); }
