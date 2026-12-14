/* virtio_net.c — driver virtio-net su virtio-mmio legacy v1 (M-ARM.7).
 *
 * Riusa la split virtqueue di M-ARM.6, con DUE code: 0 = receive, 1 = transmit.
 * Ogni pacchetto è preceduto da un virtio_net_hdr (10 byte, legacy senza
 * MRG_RXBUF).  Espone init/tx/rx e il MAC letto dallo spazio di configurazione. */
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
#define VIO_CONFIG 0x100

#define ST_ACK 1u
#define ST_DRV 2u
#define ST_DRV_OK 4u
#define VIRTIO_NET_F_MAC (1u << 5)

static volatile uint8_t *g_vio;
#define REG(off) (*(volatile uint32_t *)(g_vio + (off)))

#define QSZ 8
struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags; uint16_t next; };
struct vq_avail { uint16_t flags, idx; uint16_t ring[QSZ]; uint16_t used_event; };
struct vq_used_elem { uint32_t id, len; };
struct vq_used { uint16_t flags, idx; struct vq_used_elem ring[QSZ]; uint16_t avail_event; };
#define VRING_DESC_F_NEXT 1
#define VRING_DESC_F_WRITE 2

static uint8_t rx_vq[8192] __attribute__((aligned(4096)));
static uint8_t tx_vq[8192] __attribute__((aligned(4096)));
#define DESC(q)  ((struct vq_desc  *)(q))
#define AVAIL(q) ((struct vq_avail *)((q) + 16 * QSZ))
#define USED(q)  ((struct vq_used  *)((q) + 4096))

#define RXBUFS 8
#define RXBUFSZ 2048
static uint8_t rx_buf[RXBUFS][RXBUFSZ] __attribute__((aligned(16)));
static uint16_t rx_seen = 0, tx_seen = 0;

static uint8_t g_net_hdr_tx[10] __attribute__((aligned(16)));
uint8_t g_mac[6];
/* interface counters (/proc/net/dev, /sys/class/net/eth0/statistics) */
uint64_t g_net_rx_bytes, g_net_rx_packets, g_net_tx_bytes, g_net_tx_packets, g_net_tx_errors;

static inline void mb(void){ __asm__ volatile("dsb sy" ::: "memory"); }

static void vq_setup(uint32_t sel, uint8_t *q) {
    for (unsigned k = 0; k < 8192; k++) q[k] = 0;
    REG(VIO_Q_SEL) = sel;
    REG(VIO_Q_NUM) = QSZ;
    REG(VIO_Q_ALIGN) = 4096;
    REG(VIO_Q_PFN) = (uint32_t)(V2P(q) >> 12);
}

static volatile uint8_t *find_net(void) {
    for (int i = 0; i < 32; i++) {
        volatile uint8_t *b = virtio_mmio_slot(i);
        if (!b) break;
        if (*(volatile uint32_t *)(b + VIO_MAGIC) != 0x74726976u) continue;
        if (*(volatile uint32_t *)(b + VIO_DEVICE_ID) == 1) return b;   /* 1 = net */
    }
    return 0;
}

int virtio_net_init(void) {
    g_vio = find_net();
    if (!g_vio) { up("virtio-net: nessun device\n"); return -1; }
    up("virtio-net: a "); uh((uint64_t)(uintptr_t)g_vio); up(" v="); uh(REG(VIO_VERSION)); up("\n");

    REG(VIO_STATUS) = 0;
    REG(VIO_STATUS) = ST_ACK;
    REG(VIO_STATUS) = ST_ACK | ST_DRV;
    uint32_t feat = REG(VIO_DEV_FEAT);
    REG(VIO_DRV_FEAT) = feat & VIRTIO_NET_F_MAC;     /* accetta solo F_MAC */
    REG(VIO_GUEST_PGSZ) = 4096;

    vq_setup(0, rx_vq);
    vq_setup(1, tx_vq);
    REG(VIO_STATUS) = ST_ACK | ST_DRV | ST_DRV_OK;

    for (int i = 0; i < 6; i++) g_mac[i] = *(volatile uint8_t *)(g_vio + VIO_CONFIG + i);

    /* Posta i buffer di ricezione (device-writable). */
    for (int i = 0; i < RXBUFS; i++) {
        DESC(rx_vq)[i].addr = V2P(rx_buf[i]);
        DESC(rx_vq)[i].len = RXBUFSZ;
        DESC(rx_vq)[i].flags = VRING_DESC_F_WRITE;
        DESC(rx_vq)[i].next = 0;
        AVAIL(rx_vq)->ring[i] = (uint16_t)i;
    }
    mb();
    AVAIL(rx_vq)->idx = RXBUFS;
    mb();
    REG(VIO_Q_NOTIFY) = 0;

    up("virtio-net: MAC ");
    for (int i = 0; i < 6; i++) { uh(g_mac[i]); if (i<5) up(":"); }
    up("\n");
    return 0;
}

/* Trasmette un frame ethernet (len byte). */
int virtio_net_tx(const void *frame, uint32_t len) {
    for (int i = 0; i < 10; i++) g_net_hdr_tx[i] = 0;
    DESC(tx_vq)[0].addr = V2P(g_net_hdr_tx); DESC(tx_vq)[0].len = 10;
    DESC(tx_vq)[0].flags = VRING_DESC_F_NEXT; DESC(tx_vq)[0].next = 1;
    DESC(tx_vq)[1].addr = V2P(frame); DESC(tx_vq)[1].len = len;
    DESC(tx_vq)[1].flags = 0; DESC(tx_vq)[1].next = 0;

    AVAIL(tx_vq)->ring[AVAIL(tx_vq)->idx % QSZ] = 0;
    mb(); AVAIL(tx_vq)->idx++; mb();
    REG(VIO_Q_NOTIFY) = 1;

    uint32_t spins = 0;
    while (USED(tx_vq)->idx == tx_seen) { mb(); if (++spins > 200000000u) { g_net_tx_errors++; return -1; } }
    tx_seen = USED(tx_vq)->idx;
    g_net_tx_bytes += len; g_net_tx_packets++;
    return 0;
}

/* Riceve un frame (senza il net_hdr) in buf; ritorna la lunghezza o 0 se niente. */
int virtio_net_rx(void *buf, uint32_t maxlen) {
    if (USED(rx_vq)->idx == rx_seen) return 0;
    struct vq_used_elem *e = &USED(rx_vq)->ring[rx_seen % QSZ];
    uint32_t id = e->id, tot = e->len;
    uint32_t plen = tot > 10 ? tot - 10 : 0;      /* togli il virtio_net_hdr */
    if (plen > maxlen) plen = maxlen;
    const uint8_t *src = rx_buf[id] + 10;
    uint8_t *dst = (uint8_t *)buf;
    for (uint32_t i = 0; i < plen; i++) dst[i] = src[i];

    /* ripposta il buffer */
    AVAIL(rx_vq)->ring[AVAIL(rx_vq)->idx % QSZ] = (uint16_t)id;
    mb(); AVAIL(rx_vq)->idx++; mb();
    REG(VIO_Q_NOTIFY) = 0;
    rx_seen++;
    g_net_rx_bytes += plen; g_net_rx_packets++;
    return (int)plen;
}
