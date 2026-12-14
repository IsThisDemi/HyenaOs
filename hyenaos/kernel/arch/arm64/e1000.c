/* e1000.c — Intel gigabit Ethernet, the e1000 / e1000e family: 82540EM and
 * 82545EM (QEMU's "e1000"), 82574L (QEMU's "e1000e", sbsa-ref's network card,
 * and the Intel Gigabit CT card), 82583V.
 *
 * As the OSDev wiki's and QEMU's own test driver (tests/qtest/libqos) do it:
 * reset, link up, the MAC address from the receive address registers the
 * card loads from its EEPROM, one receive and one transmit ring of legacy
 * descriptors, polled by the network stack like the virtio driver (net.c).
 * Intel's "PCIe GbE Controllers Open Source Software Developer's Manual" and
 * the 82574 datasheet give the registers. */
#include <stdint.h>
#include "arm64.h"
#include "pci.h"

extern void *pmm_alloc_frames(uint32_t n);
extern uint8_t g_mac[6];
extern uint64_t g_net_rx_bytes, g_net_rx_packets, g_net_tx_bytes, g_net_tx_packets, g_net_tx_errors;
static void up(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uh2(uint8_t v) { const char *h = "0123456789abcdef"; klog_putc((uint32_t)h[v >> 4]); klog_putc((uint32_t)h[v & 15]); }

enum { CTRL = 0x0000, STATUS = 0x0008, ICR = 0x00c0, IMC = 0x00d8, RCTL = 0x0100, TCTL = 0x0400, TIPG = 0x0410,
       RDBAL = 0x2800, RDBAH = 0x2804, RDLEN = 0x2808, RDH = 0x2810, RDT = 0x2818,
       TDBAL = 0x3800, TDBAH = 0x3804, TDLEN = 0x3808, TDH = 0x3810, TDT = 0x3818,
       MTA = 0x5200, RAL0 = 0x5400, RAH0 = 0x5404 };

#define NDESC 128                                 /* 128 × 16 B: in one page */
#define BUFSZ 2048
typedef struct { uint64_t addr; uint16_t len, csum; uint8_t status, errors; uint16_t special; } rxd_t;
typedef struct { uint64_t addr; uint16_t len; uint8_t cso, cmd, status, css; uint16_t special; } txd_t;

static volatile uint8_t *g_regs;
static volatile rxd_t *g_rx;
static volatile txd_t *g_tx;
static uint8_t *g_rxbuf, *g_txbuf;
static uint32_t g_rx_cur, g_tx_cur;
int g_e1000_ready;

static uint32_t R(uint32_t r) { return mmio_r32(g_regs + r); }
static void W(uint32_t r, uint32_t v) { mmio_w32(g_regs + r, v); }
static void spin_us(uint64_t us) {
    uint64_t c, f, t; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c)); __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    t = c + us * (f / 1000000);
    do __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c)); while (c < t);
}

static int supported(uint16_t dev) {
    return dev == 0x100e || dev == 0x100f || dev == 0x10d3 || dev == 0x10f6 || dev == 0x150c;
}

void e1000_probe(pci_dev_t *d) {
    if (g_e1000_ready || d->vendor != 0x8086 || !supported(d->device)) return;
    pci_enable(d);
    g_regs = pci_map_bar(d, 0);
    if (!g_regs) { up("e1000: registers out of reach\n"); return; }

    W(IMC, 0xffffffffu);                          /* interrupts off: polled */
    W(CTRL, R(CTRL) | (1u << 26));                /* reset */
    spin_us(10000);
    for (int i = 0; i < 1000 && (R(CTRL) & (1u << 26)); i++) spin_us(100);
    W(IMC, 0xffffffffu);
    (void)R(ICR);
    /* link: set link up, auto speed detection; no link reset, no loss-of-signal inversion, PHY not in reset */
    W(CTRL, (R(CTRL) | (1u << 6) | (1u << 5)) & ~((1u << 3) | (1u << 7) | (1u << 31)));

    uint32_t lo = R(RAL0), hi = R(RAH0);
    for (int i = 0; i < 4; i++) g_mac[i] = (uint8_t)(lo >> (8 * i));
    g_mac[4] = (uint8_t)hi; g_mac[5] = (uint8_t)(hi >> 8);
    if (!(hi & (1u << 31))) { up("e1000: no MAC address in the card\n"); return; }
    for (int i = 0; i < 128; i++) W(MTA + 4 * i, 0);   /* no multicast filter entries */

    g_rx = pmm_alloc_frames(1); g_tx = pmm_alloc_frames(1);
    g_rxbuf = pmm_alloc_frames(NDESC * BUFSZ / 4096); g_txbuf = pmm_alloc_frames(NDESC * BUFSZ / 4096);
    if (!g_rx || !g_tx || !g_rxbuf || !g_txbuf) { up("e1000: out of memory\n"); return; }
    for (int i = 0; i < NDESC; i++) {
        g_rx[i].addr = V2P(g_rxbuf + i * BUFSZ); g_rx[i].status = 0;
        g_tx[i].addr = V2P(g_txbuf + i * BUFSZ); g_tx[i].status = 1;   /* "done": free */
        g_tx[i].cmd = 0;
    }
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t rx = V2P((void *)g_rx), tx = V2P((void *)g_tx);
    W(RDBAL, (uint32_t)rx); W(RDBAH, (uint32_t)(rx >> 32)); W(RDLEN, NDESC * 16);
    W(RDH, 0); W(RDT, NDESC - 1);
    g_rx_cur = 0;
    /* receive: on, broadcasts, 2 KB buffers, CRC stripped */
    W(RCTL, (1u << 1) | (1u << 15) | (1u << 26));
    W(TDBAL, (uint32_t)tx); W(TDBAH, (uint32_t)(tx >> 32)); W(TDLEN, NDESC * 16);
    W(TDH, 0); W(TDT, 0);
    g_tx_cur = 0;
    /* transmit: on, pad short packets, collision threshold 15, distance 64 */
    W(TCTL, (1u << 1) | (1u << 3) | (15u << 4) | (64u << 12));
    W(TIPG, 8u | (8u << 10) | (6u << 20));

    for (int i = 0; i < 300 && !(R(STATUS) & 2); i++) spin_us(10000);   /* link up: up to 3 s */
    up("e1000: Intel 8086:"); uh2((uint8_t)(d->device >> 8)); uh2((uint8_t)d->device);
    up(", MAC "); for (int i = 0; i < 6; i++) { uh2(g_mac[i]); if (i < 5) klog_putc(':'); }
    up(R(STATUS) & 2 ? ", link up\n" : ", no link yet\n");
    g_e1000_ready = 1;
}

/* Sends one Ethernet frame; 0 = queued. */
int e1000_tx(const void *frame, uint32_t len) {
    if (!g_e1000_ready || len > BUFSZ) return -1;
    volatile txd_t *t = &g_tx[g_tx_cur];
    for (int i = 0; !(t->status & 1); i++) {      /* the slot's previous frame still going out */
        if (i > 100000) { g_net_tx_errors++; return -1; }
        spin_us(1);
    }
    uint8_t *b = g_txbuf + g_tx_cur * BUFSZ;
    const uint8_t *s = frame;
    for (uint32_t i = 0; i < len; i++) b[i] = s[i];
    t->len = (uint16_t)len; t->cso = 0; t->css = 0; t->special = 0;
    t->cmd = (1u << 0) | (1u << 1) | (1u << 3);   /* end of packet, insert CRC, report status */
    t->status = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    g_tx_cur = (g_tx_cur + 1) % NDESC;
    W(TDT, g_tx_cur);
    g_net_tx_bytes += len; g_net_tx_packets++;
    return 0;
}

/* Takes one received frame into buf; returns its length, 0 if none. */
int e1000_rx(void *buf, uint32_t maxlen) {
    if (!g_e1000_ready) return 0;
    volatile rxd_t *r = &g_rx[g_rx_cur];
    if (!(r->status & 1)) return 0;               /* descriptor done? */
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t len = r->len;
    int ok = (r->status & 2) && !r->errors;       /* whole frame, no error */
    if (len > maxlen) len = maxlen;
    if (ok) {
        const uint8_t *s = g_rxbuf + g_rx_cur * BUFSZ;
        uint8_t *dst = buf;
        for (uint32_t i = 0; i < len; i++) dst[i] = s[i];
        g_net_rx_bytes += len; g_net_rx_packets++;
    }
    r->status = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    W(RDT, g_rx_cur);                             /* give the slot back */
    g_rx_cur = (g_rx_cur + 1) % NDESC;
    return ok ? (int)len : 0;
}
