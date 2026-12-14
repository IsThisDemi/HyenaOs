/* virtio_input.c — virtio-input driver (keyboard + tablet/mouse) over virtio-mmio v1.
 *
 * Supports SEVERAL devices (QEMU: virtio-keyboard-device + virtio-tablet-device),
 * each with its own event queue (0).  The device writes struct virtio_input_event
 * (type, code, value) into pre-posted buffers.
 *
 * Events are interrupt driven: on QEMU -M virt, virtio-mmio slot i uses SPI 16+i,
 * i.e. GIC INTID 48+i.  The handler (IRQ context, IRQs masked) drains the queue
 * and hands every event to input_dispatch() (arm64_input.c), which translates
 * them for the window manager and the shell. */
#include <stdint.h>
#include "arm64.h"
#include "platform.h"

#define UART0_DR UART0_DR_REG
static void up(const char *s){ while(*s){ if(*s=='\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void ud(unsigned v){ char b[12]; int i=0; if(!v){klog_putc('0');return;} while(v){b[i++]=(char)('0'+v%10);v/=10;} while(i) klog_putc((uint32_t)b[--i]); }

#define VIO_MAGIC 0x000
#define VIO_DEVICE_ID 0x008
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
#define VIO_CONFIG 0x100
#define ST_ACK 1u
#define ST_DRV 2u
#define ST_DRV_OK 4u

#define QSZ 64
struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vq_avail { uint16_t flags, idx; uint16_t ring[QSZ]; uint16_t used_event; };
struct vq_used_elem { uint32_t id, len; };
struct vq_used { uint16_t flags, idx; struct vq_used_elem ring[QSZ]; uint16_t avail_event; };
#define VRING_DESC_F_WRITE 2

struct input_event { uint16_t type; uint16_t code; uint32_t value; };

#define MAX_DEV 4
typedef struct {
    uint8_t  vq[8192] __attribute__((aligned(4096)));   /* desc+avail | used */
    struct input_event ev[QSZ] __attribute__((aligned(16)));
    volatile uint8_t *base;
    int      slot;                     /* virtio-mmio slot index (→ INTID 48+slot) */
    uint16_t seen;
} vin_dev_t;

static vin_dev_t g_dev[MAX_DEV] __attribute__((aligned(4096)));
static int g_ndev = 0;

#define R(d, off) (*(volatile uint32_t *)((d)->base + (off)))
#define DESC(d)  ((struct vq_desc  *)((d)->vq))
#define AVAIL(d) ((struct vq_avail *)((d)->vq + 16 * QSZ))
#define USED(d)  ((volatile struct vq_used *)((d)->vq + 4096))

static inline void mb(void){ __asm__ volatile("dsb sy" ::: "memory"); }

extern void gic_enable_spi(unsigned intid);
extern void input_dispatch(uint16_t type, uint16_t code, int32_t value);

static void dev_setup(vin_dev_t *d) {
    R(d, VIO_STATUS) = 0;
    R(d, VIO_STATUS) = ST_ACK;
    R(d, VIO_STATUS) = ST_ACK | ST_DRV;
    R(d, VIO_DRV_FEAT) = 0;
    R(d, VIO_GUEST_PGSZ) = 4096;
    R(d, VIO_Q_SEL) = 0;
    for (unsigned k = 0; k < sizeof d->vq; k++) d->vq[k] = 0;
    R(d, VIO_Q_NUM) = QSZ;
    R(d, VIO_Q_ALIGN) = 4096;
    R(d, VIO_Q_PFN) = (uint32_t)(V2P(d->vq) >> 12);
    for (int i = 0; i < QSZ; i++) {
        DESC(d)[i].addr = V2P(&d->ev[i]);
        DESC(d)[i].len = sizeof(struct input_event);
        DESC(d)[i].flags = VRING_DESC_F_WRITE;
        DESC(d)[i].next = 0;
        AVAIL(d)->ring[i] = (uint16_t)i;
    }
    mb(); AVAIL(d)->idx = QSZ; mb();
    R(d, VIO_STATUS) = ST_ACK | ST_DRV | ST_DRV_OK;
    R(d, VIO_Q_NOTIFY) = 0;
    d->seen = 0;
}

/* Reads the device name from config space (select = ID_NAME). */
static void dev_name(vin_dev_t *d, char *out, int max) {
    volatile uint8_t *cfg = d->base + VIO_CONFIG;
    cfg[0] = 1; cfg[1] = 0; mb();              /* select = VIRTIO_INPUT_CFG_ID_NAME */
    int n = cfg[2]; if (n > max - 1) n = max - 1;
    for (int i = 0; i < n; i++) out[i] = (char)cfg[8 + i];
    out[n] = 0;
}

int virtio_input_init(void) {
    if (g_ndev) return 0;
    for (int i = 0; i < 32 && g_ndev < MAX_DEV; i++) {
        volatile uint8_t *b = virtio_mmio_slot(i);
        if (!b) break;
        if (*(volatile uint32_t *)(b + VIO_MAGIC) != 0x74726976u) continue;
        if (*(volatile uint32_t *)(b + VIO_DEVICE_ID) != 18) continue;   /* 18 = input */
        vin_dev_t *d = &g_dev[g_ndev++];
        d->base = b; d->slot = i;
        dev_setup(d);
        char name[48]; dev_name(d, name, sizeof name);
        up("virtio-input: slot "); ud((unsigned)i); up(" \""); up(name); up("\" (IRQ ");
        ud(48u + (unsigned)i); up(")\n");
        gic_enable_spi(48u + (unsigned)i);
    }
    if (!g_ndev) { up("virtio-input: no device\n"); return -1; }
    return 0;
}

/* Drains a device queue, passing every event to the dispatcher. */
static void dev_drain(vin_dev_t *d) {
    while (USED(d)->idx != d->seen) {
        mb();
        uint32_t id = USED(d)->ring[d->seen % QSZ].id % QSZ;
        struct input_event e = d->ev[id];
        AVAIL(d)->ring[AVAIL(d)->idx % QSZ] = (uint16_t)id;
        mb(); AVAIL(d)->idx++; mb();
        d->seen++;
        input_dispatch(e.type, e.code, (int32_t)e.value);
    }
    R(d, VIO_Q_NOTIFY) = 0;
}

/* Called by the IRQ dispatcher for INTIDs 48..79.  Returns 1 if handled. */
int virtio_input_irq(unsigned intid) {
    for (int i = 0; i < g_ndev; i++) {
        vin_dev_t *d = &g_dev[i];
        if (48u + (unsigned)d->slot != intid) continue;
        uint32_t st = R(d, VIO_INT_STATUS);
        R(d, VIO_INT_ACK) = st;
        dev_drain(d);
        return 1;
    }
    return 0;
}

/* Fallback polling (e.g. before IRQs are enabled). */
void virtio_input_poll_all(void) {
    for (int i = 0; i < g_ndev; i++) dev_drain(&g_dev[i]);
}
