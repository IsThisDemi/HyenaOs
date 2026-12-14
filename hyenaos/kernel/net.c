/* kernel/net.c — Minimal networking for HyenaOS
 *
 * NIC driver : Realtek RTL8139
 *   QEMU flag: -device rtl8139,netdev=net0 -netdev user,id=net0
 * Stack      : Ethernet / ARP / IPv4 / UDP
 * Protocols  : DHCP (client) · NTP · DNS (A record)
 * Bonus      : CMOS/RTC read for approximate wall time at boot
 *
 * Identity-mapped kernel: virtual address == physical address.
 * No large variables on the stack — only static/BSS buffers.
 */

#include "../include/net.h"
#include <stdint.h>
#include <stddef.h>
#ifdef HYENA_ARM64
/* ── ARM64: la NIC è virtio-net; le primitive x86 (port I/O, v2p, RTC, PCI) non
 * servono — sono stub, e i corpi rtl8139/RTC sono sostituiti nei blocchi #ifdef
 * più sotto.  `timer_ticks` è fornito dal timer ARM (irq.c). ───────────────── */
static inline uint8_t  inb (uint16_t p){ (void)p; return 0; }
static inline void     outb(uint16_t p, uint8_t  v){ (void)p; (void)v; }
static inline uint16_t inw (uint16_t p){ (void)p; return 0; }
static inline void     outw(uint16_t p, uint16_t v){ (void)p; (void)v; }
static inline uint32_t inl (uint16_t p){ (void)p; return 0; }
static inline void     outl(uint16_t p, uint32_t v){ (void)p; (void)v; }
static inline uint64_t v2p(const void *x){ return (uint64_t)(uintptr_t)x; }
extern volatile uint32_t timer_ticks;
extern int  netdev_init(void);              /* the network card: arch/arm64/netdev.c */
extern int  netdev_tx(const void *, unsigned);
extern int  netdev_rx(void *, unsigned);
extern unsigned char g_mac[6];
#define CPU_HALT() __asm__ volatile("wfi")   /* attesa interrupt (ARM) */
#else
#include "../include/io.h"
#include "../include/pci.h"
#include "../include/sched.h"
#include "../include/mm.h"    /* v2p(): indirizzo fisico di buffer BSS per DMA */
#define CPU_HALT() __asm__ volatile("hlt")   /* attesa interrupt (x86) */
#endif

/* ── Byte-order helpers ─────────────────────────────────────────────────── */
static inline uint16_t bswap16(uint16_t x) {
    return (uint16_t)((x >> 8) | (x << 8));
}
static inline uint32_t bswap32(uint32_t x) {
    return ((x >> 24) & 0x000000FFu)
         | ((x >>  8) & 0x0000FF00u)
         | ((x <<  8) & 0x00FF0000u)
         | ((x << 24) & 0xFF000000u);
}
#define htons(x)  bswap16((uint16_t)(x))
#define ntohs(x)  bswap16((uint16_t)(x))
#define htonl(x)  bswap32((uint32_t)(x))
#define ntohl(x)  bswap32((uint32_t)(x))

/* ── Tiny memory helpers (no libc) ─────────────────────────────────────── */
static void nmemcpy(void *d, const void *s, uint32_t n) {
    uint8_t *dd = d; const uint8_t *ss = s;
    for (uint32_t i = 0; i < n; i++) dd[i] = ss[i];
}
static void nmemset(void *d, uint8_t v, uint32_t n) {
    uint8_t *dd = d;
    for (uint32_t i = 0; i < n; i++) dd[i] = v;
}
static int nstrlen(const char *s) {
    int n = 0; while (*s++) n++; return n;
}

/* ── RTL8139 register offsets (relative to I/O base) ───────────────────── */
#define RTL_IDR0     0x00u   /* MAC address (6 bytes)           */
#define RTL_TSD0     0x10u   /* TX Status Descriptor 0 (+4 each)*/
#define RTL_TSAD0    0x20u   /* TX Start Address 0   (+4 each)  */
#define RTL_RBSTART  0x30u   /* RX buffer physical address      */
#define RTL_CMD      0x37u   /* Command register                */
#define RTL_CAPR     0x38u   /* Current Address of Packet Read  */
#define RTL_CBR      0x3Au   /* Current Buffer Address          */
#define RTL_IMR      0x3Cu   /* Interrupt Mask Register         */
#define RTL_ISR      0x3Eu   /* Interrupt Status Register       */
#define RTL_TCR      0x40u   /* Transmit Config                 */
#define RTL_RCR      0x44u   /* Receive Config                  */
#define RTL_CONFIG1  0x52u   /* Config Register 1               */

/* CMD bits */
#define CMD_RST  0x10u
#define CMD_RE   0x08u
#define CMD_TE   0x04u

/* ISR bits */
#define ISR_ROK  0x0001u
#define ISR_TOK  0x0004u

/* RCR: accept Physical-Match + Broadcast + Multicast + wrap; max DMA burst;
 * RBLEN=11 (0x1800) = ring RX da 64K → assorbe i burst dei trasferimenti grandi
 * (TLS/pagine web) senza overflow del FIFO (che causava corruzione). */
#define RCR_INIT (0x0002u | 0x0008u | 0x0004u | 0x0080u | 0x0700u | 0x1800u)

/* ── DMA buffers in BSS (identity-mapped → phys == virt) ───────────────── */
#define RX_BUF_SIZE  (65536u + 16u + 2048u) /* 64K ring + wrap margin      */
#define TX_BUF_SIZE  1600u
#define TX_DESCS     4

static uint8_t __attribute__((aligned(4))) g_rx_buf[RX_BUF_SIZE];
static uint8_t __attribute__((aligned(4))) g_tx_buf[TX_DESCS][TX_BUF_SIZE];
static int     g_tx_cur = 0;

/* ── Public network state ─────────────────────────────────────────────── */
mac_addr_t       g_net_mac;
ip4_t            g_net_ip    = 0;
ip4_t            g_net_gw    = 0;
ip4_t            g_net_mask  = 0;
ip4_t            g_net_dns   = 0;
int              g_net_ready = 0;
int              g_net_hw_ok = 0;

volatile uint64_t g_wall_time = 0;
volatile uint32_t g_wall_tick = 0;

/* ── Internal state ───────────────────────────────────────────────────── */
static uint16_t g_iobase = 0;

/* ARP cache (single entry for gateway) */
static ip4_t      g_arp_ip  = 0;
static mac_addr_t g_arp_mac;
static int        g_arp_ok  = 0;

/* DHCP session */
static uint32_t g_dhcp_xid     = 0x48594E41u;   /* "HYNA" */
static ip4_t    g_dhcp_offered = 0;
static ip4_t    g_dhcp_server  = 0;
static ip4_t    g_dhcp_mask    = 0;
static ip4_t    g_dhcp_gw      = 0;
static ip4_t    g_dhcp_dns     = 0;
static int      g_dhcp_acked   = 0;

/* NTP session */
static uint64_t g_ntp_time = 0;
static int      g_ntp_ok   = 0;

/* DNS session */
static uint16_t g_dns_txid   = 0;
static ip4_t    g_dns_result = 0;
static int      g_dns_ok     = 0;

/* ── ICMP ping state ────────────────────────────────────────────────────── */
static uint16_t g_icmp_id  = 0;   /* identifier for outstanding request  */
static uint16_t g_icmp_seq = 0;   /* sequence number of received reply   */
static int      g_icmp_got = 0;   /* set when matching echo reply arrives */

/* TCP lives in kernel/tcp.c. */
extern void tcp_input(ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len);
extern int  tcp_tick(void);

/* Shared packet build buffer */
static uint8_t g_pkt[1600];

/* ── RTL8139 I/O ──────────────────────────────────────────────────────── */
#define RTLB(r,v)  outb ((uint16_t)(g_iobase+(r)),(v))
#define RTLW(r,v)  outw ((uint16_t)(g_iobase+(r)),(v))
#define RTLL(r,v)  outl ((uint16_t)(g_iobase+(r)),(v))
#define rRTLB(r)   inb  ((uint16_t)(g_iobase+(r)))
#define rRTLW(r)   inw  ((uint16_t)(g_iobase+(r)))
#define rRTLL(r)   inl  ((uint16_t)(g_iobase+(r)))

/* ── RTL8139 init ──────────────────────────────────────────────────────── */
static int rtl8139_init(void) {
#ifdef HYENA_ARM64
    if (netdev_init() != 0) return 0;
    for (int i = 0; i < 6; i++) g_net_mac.b[i] = g_mac[i];
    return 1;
#else
    uint8_t bus, dev, func;
    if (!pci_find_device(0x10ECu, 0x8139u, &bus, &dev, &func)) return 0;

    pci_enable_busmaster(bus, dev, func);

    uint32_t bar0 = pci_bar(bus, dev, func, 0);
    if (!(bar0 & 1u)) return 0;            /* must be I/O space */
    g_iobase = (uint16_t)(bar0 & 0xFFFCu);

    RTLB(RTL_CONFIG1, 0x00u);             /* power on */

    RTLB(RTL_CMD, CMD_RST);               /* soft reset */
    for (int t = 0; t < 100000; t++) {
        if (!(rRTLB(RTL_CMD) & CMD_RST)) break;
    }

    /* Read MAC from IDR registers */
    for (int i = 0; i < 6; i++)
        g_net_mac.b[i] = rRTLB(RTL_IDR0 + (uint16_t)i);

    /* Set up RX ring buffer */
    RTLL(RTL_RBSTART, (uint32_t)v2p(g_rx_buf));   /* fisico del buffer RX (DMA) */

    /* Explicitly initialise CAPR to 0xFFF0 so that cur = CAPR+16 = 0x0000,
     * matching the NIC's write position after reset.  QEMU resets CAPR to
     * 0x0000 (not 0xFFF0), which would cause a 16-byte position mismatch.  */
    RTLW(RTL_CAPR, 0xFFF0u);

    /* Clear any stale ISR flags */
    RTLW(RTL_ISR, 0xFFFFu);

    /* IMR = 0: pure polling — the ISR status bits still update in HW but
     * no PCI IRQ is fired, avoiding issues with unregistered IRQ vectors. */
    RTLW(RTL_IMR, 0u);

    /* RX config: promiscuous (AAP) + Physical Match + Broadcast + Multicast
                  ring wraps, unlimited DMA burst, 8 KB buffer              */
    RTLL(RTL_RCR, RCR_INIT | 0x0001u);  /* 0x0001 = AAP (accept all) */

    /* TX config: IFG = 11 (96-bit), max DMA burst */
    RTLL(RTL_TCR, 0x03000700u);

    /* Enable RX + TX */
    RTLB(RTL_CMD, CMD_RE | CMD_TE);

    return 1;
#endif
}

/* ── RTL8139 TX ────────────────────────────────────────────────────────── */
static void rtl8139_tx(const uint8_t *data, uint16_t len) {
    if (!g_net_hw_ok) return;
#ifdef HYENA_ARM64
    {   /* one frame at a time: netd and syscalls both send */
        uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");
        netdev_tx(data, len);
        __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
    }
    return;
#else
    if (len > (uint16_t)TX_BUF_SIZE) len = (uint16_t)TX_BUF_SIZE;

    int desc = g_tx_cur;
    g_tx_cur = (g_tx_cur + 1) % TX_DESCS;

    nmemcpy(g_tx_buf[desc], data, len);
    if (len < 60u) { nmemset(g_tx_buf[desc] + len, 0, 60u - len); len = 60u; }

    uint16_t tsd_reg  = (uint16_t)(RTL_TSD0  + (uint16_t)desc * 4u);
    uint16_t tsad_reg = (uint16_t)(RTL_TSAD0 + (uint16_t)desc * 4u);
    RTLL(tsad_reg, (uint32_t)v2p(g_tx_buf[desc]));   /* fisico del buffer TX (DMA) */
    RTLL(tsd_reg,  (uint32_t)len);    /* writing size starts TX; NIC clears OWN */

    /* Spin-wait for TOK (max 200 ms ≈ 20 ticks at 100 Hz) */
    uint32_t t_end = timer_ticks + 20u;
    while (timer_ticks < t_end) {
        if (rRTLL(tsd_reg) & (1u << 15)) break;  /* TOK */
        for (volatile int d = 0; d < 200; d++);
    }
#endif
}

/* ── Ethernet frame helper ──────────────────────────────────────────────── */
static const mac_addr_t MAC_BCAST = {{ 0xFF,0xFF,0xFF,0xFF,0xFF,0xFF }};
static const mac_addr_t MAC_ZERO  = {{ 0,0,0,0,0,0 }};

/* Fill g_pkt[0..13] and return pointer to payload area. */
static uint8_t *eth_frame(const mac_addr_t *dst, uint16_t ethertype) {
    nmemcpy(g_pkt,     dst->b,       6);
    nmemcpy(g_pkt + 6, g_net_mac.b,  6);
    g_pkt[12] = (uint8_t)(ethertype >> 8);
    g_pkt[13] = (uint8_t)(ethertype & 0xFFu);
    return g_pkt + 14;
}

/* ── IP checksum ────────────────────────────────────────────────────────── */
static uint16_t ip_cksum(const void *buf, uint32_t len) {
    const uint16_t *p = (const uint16_t *)buf;
    uint32_t sum = 0;
    while (len > 1u) { sum += *p++; len -= 2u; }
    if (len) sum += *(const uint8_t *)p;
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

/* ── IPv4 output for TCP and userspace UDP ─────────────────────────────────
 * Builds the frame in its own buffer (callers run concurrently: netd sends
 * ACKs while syscalls send data) and goes through the gateway, whose MAC is
 * cached after the first resolution. */
static int arp_resolve(ip4_t ip, mac_addr_t *out);
static void arp_request(ip4_t target);
static volatile int g_in_netpoll;
int net_ip_output(ip4_t dst, uint8_t proto, const uint8_t *payload, uint16_t len) {
    if (!g_net_ready || len > 1480u) return -1;
    mac_addr_t mac;
    uint64_t daif; __asm__ volatile("mrs %0, daif" : "=r"(daif));
    if (g_arp_ok && g_arp_ip == g_net_gw) mac = g_arp_mac;
    else if (g_in_netpoll || (daif & 0x80)) { arp_request(g_net_gw); return -1; }   /* cannot wait here: TCP retransmits */
    else if (!arp_resolve(g_net_gw, &mac)) return -1;
    uint8_t frame[1536] __attribute__((aligned(8)));
    nmemcpy(frame, mac.b, 6); nmemcpy(frame + 6, g_net_mac.b, 6);
    frame[12] = 0x08; frame[13] = 0x00;
    uint8_t *ip = frame + 14;
    uint16_t ip_len = (uint16_t)(20u + len);
    static uint16_t ip_id;
    ip[0] = 0x45u; ip[1] = 0; ip[2] = (uint8_t)(ip_len >> 8); ip[3] = (uint8_t)ip_len;
    uint16_t id = ip_id++;
    ip[4] = (uint8_t)(id >> 8); ip[5] = (uint8_t)id; ip[6] = 0x40; ip[7] = 0;   /* DF */
    ip[8] = 64u; ip[9] = proto; ip[10] = 0; ip[11] = 0;
    uint32_t s_be = htonl(g_net_ip), d_be = htonl(dst);
    nmemcpy(ip + 12, &s_be, 4); nmemcpy(ip + 16, &d_be, 4);
    *(uint16_t *)(ip + 10) = ip_cksum(ip, 20u);
    nmemcpy(ip + 20, payload, len);
    rtl8139_tx(frame, (uint16_t)(14u + ip_len));
    return (int)len;
}
ip4_t net_local_ip(void) { return g_net_ip; }

/* ── ARP ────────────────────────────────────────────────────────────────── */
static void arp_request(ip4_t target) {
    uint8_t *p = eth_frame(&MAC_BCAST, 0x0806u);
    p[0]=0; p[1]=1;           /* HTYPE=ethernet */
    p[2]=0x08; p[3]=0x00;     /* PTYPE=IPv4 */
    p[4]=6;    p[5]=4;        /* HLEN, PLEN */
    p[6]=0;    p[7]=1;        /* OP=request */
    nmemcpy(p+8,  g_net_mac.b, 6);  /* sender MAC */
    uint32_t sip = htonl(g_net_ip);
    nmemcpy(p+14, &sip, 4);         /* sender IP */
    nmemset(p+18, 0, 6);            /* target MAC unknown */
    uint32_t tip = htonl(target);
    nmemcpy(p+24, &tip, 4);
    rtl8139_tx(g_pkt, 14u + 28u);
}

static void arp_handle(const uint8_t *pkt, uint16_t len) {
    if (len < 28u) return;
    uint16_t op = (uint16_t)((pkt[6]<<8)|pkt[7]);

    uint32_t sender_be, target_be;
    nmemcpy(&sender_be, pkt+14, 4);
    nmemcpy(&target_be, pkt+24, 4);
    ip4_t sender_ip = ntohl(sender_be);
    ip4_t target_ip = ntohl(target_be);

    if (op == 1u && g_net_ip && target_ip == g_net_ip) {
        /* Reply to ARP request for our IP */
        mac_addr_t sm; nmemcpy(sm.b, pkt+8, 6);
        uint8_t *r = eth_frame(&sm, 0x0806u);
        r[0]=0; r[1]=1; r[2]=0x08; r[3]=0x00; r[4]=6; r[5]=4;
        r[6]=0; r[7]=2;  /* OP=reply */
        nmemcpy(r+8,  g_net_mac.b, 6);
        uint32_t myip = htonl(g_net_ip);
        nmemcpy(r+14, &myip, 4);
        nmemcpy(r+18, sm.b, 6);
        nmemcpy(r+24, &sender_be, 4);
        rtl8139_tx(g_pkt, 14u + 28u);
    }
    if (op == 2u) {
        /* Cache ARP reply (especially gateway) */
        if (!g_arp_ok || g_arp_ip == sender_ip) {
            g_arp_ip = sender_ip;
            nmemcpy(g_arp_mac.b, pkt+8, 6);
            g_arp_ok = 1;
        }
    }
}

/* ── IPv4 / UDP send ────────────────────────────────────────────────────── */
static void udp_send(const mac_addr_t *dmac,
                     ip4_t dip, ip4_t sip,
                     uint16_t sport, uint16_t dport,
                     const uint8_t *payload, uint16_t plen) {
    uint8_t *ip = eth_frame(dmac, 0x0800u);
    uint16_t udp_len = (uint16_t)(8u + plen);
    uint16_t ip_len  = (uint16_t)(20u + udp_len);

    ip[0]  = 0x45u;
    ip[1]  = 0;
    ip[2]  = (uint8_t)(ip_len >> 8);
    ip[3]  = (uint8_t)(ip_len & 0xFFu);
    ip[4]  = 0; ip[5] = 0;    /* ID */
    ip[6]  = 0; ip[7] = 0;    /* flags/frag */
    ip[8]  = 64u;              /* TTL */
    ip[9]  = 17u;              /* protocol=UDP */
    ip[10] = 0; ip[11] = 0;   /* checksum — filled below */
    uint32_t s_be = htonl(sip), d_be = htonl(dip);
    nmemcpy(ip+12, &s_be, 4);
    nmemcpy(ip+16, &d_be, 4);
    /* ip_cksum sums LE words of a BE buffer → result is bswap16(correct).
     * Storing as native uint16_t writes the bytes in the right order. */
    *(uint16_t *)(ip + 10) = ip_cksum(ip, 20u);

    uint8_t *u = ip + 20u;
    u[0] = (uint8_t)(sport >> 8); u[1] = (uint8_t)(sport & 0xFFu);
    u[2] = (uint8_t)(dport >> 8); u[3] = (uint8_t)(dport & 0xFFu);
    u[4] = (uint8_t)(udp_len >> 8); u[5] = (uint8_t)(udp_len & 0xFFu);
    u[6] = 0; u[7] = 0;   /* checksum = 0 (optional in IPv4) */
    nmemcpy(u + 8u, payload, plen);

    rtl8139_tx(g_pkt, (uint16_t)(14u + ip_len));
}

/* ── ICMP echo request ──────────────────────────────────────────────────── */
static void icmp_send_echo(const mac_addr_t *gw_mac, ip4_t target,
                           uint16_t id, uint16_t seq) {
    uint8_t *ip = eth_frame(gw_mac, 0x0800u);
    uint16_t icmp_len = 16u;           /* 8-byte ICMP header + 8-byte payload */
    uint16_t ip_len   = (uint16_t)(20u + icmp_len);

    ip[0]=0x45u; ip[1]=0;
    ip[2]=(uint8_t)(ip_len>>8); ip[3]=(uint8_t)(ip_len);
    ip[4]=0; ip[5]=0; ip[6]=0; ip[7]=0;
    ip[8]=64u; ip[9]=1u;    /* TTL=64, protocol=ICMP */
    ip[10]=0; ip[11]=0;
    uint32_t s_be=htonl(g_net_ip), d_be=htonl(target);
    nmemcpy(ip+12,&s_be,4); nmemcpy(ip+16,&d_be,4);
    *(uint16_t*)(ip+10) = ip_cksum(ip, 20u);

    uint8_t *icmp = ip + 20u;
    icmp[0]=8u;   /* type: echo request */
    icmp[1]=0u;   /* code */
    icmp[2]=0u; icmp[3]=0u;            /* checksum filled below */
    icmp[4]=(uint8_t)(id>>8);  icmp[5]=(uint8_t)(id);
    icmp[6]=(uint8_t)(seq>>8); icmp[7]=(uint8_t)(seq);
    /* 8-byte payload: send timestamp (ticks, big-endian) + padding */
    uint32_t ts = htonl(timer_ticks);
    nmemcpy(icmp+8, &ts, 4u);
    icmp[12]=0x48u; icmp[13]=0x59u; icmp[14]=0x4Eu; icmp[15]=0x41u; /* HYNA */
    *(uint16_t*)(icmp+2) = ip_cksum(icmp, icmp_len);

    rtl8139_tx(g_pkt, (uint16_t)(14u + ip_len));
}

/* ── DHCP ───────────────────────────────────────────────────────────────── */
#define DHCP_MAGIC 0x63825363u

static uint8_t g_dhcp_pkt[300];

static void dhcp_build(uint8_t mtype, ip4_t req_ip, ip4_t srv_ip) {
    nmemset(g_dhcp_pkt, 0, sizeof(g_dhcp_pkt));
    g_dhcp_pkt[0] = 1u;   /* BOOTREQUEST */
    g_dhcp_pkt[1] = 1u;   /* HTYPE=ethernet */
    g_dhcp_pkt[2] = 6u;   /* HLEN */
    uint32_t xid = htonl(g_dhcp_xid);
    nmemcpy(g_dhcp_pkt+4, &xid, 4);
    g_dhcp_pkt[10] = 0x80u; g_dhcp_pkt[11] = 0x00u;  /* flags=broadcast */
    nmemcpy(g_dhcp_pkt+28, g_net_mac.b, 6);           /* chaddr */
    uint32_t magic = htonl(DHCP_MAGIC);
    nmemcpy(g_dhcp_pkt+236, &magic, 4);

    int oi = 240;
    /* Option 53: message type */
    g_dhcp_pkt[oi++] = 53u; g_dhcp_pkt[oi++] = 1u; g_dhcp_pkt[oi++] = mtype;
    if (mtype == 3u) {          /* Request */
        /* Option 54: server identifier */
        g_dhcp_pkt[oi++] = 54u; g_dhcp_pkt[oi++] = 4u;
        uint32_t s = htonl(srv_ip); nmemcpy(g_dhcp_pkt+oi, &s, 4); oi += 4;
        /* Option 50: requested IP */
        g_dhcp_pkt[oi++] = 50u; g_dhcp_pkt[oi++] = 4u;
        uint32_t r = htonl(req_ip); nmemcpy(g_dhcp_pkt+oi, &r, 4); oi += 4;
    }
    /* Option 55: parameter request (subnet, router, DNS) */
    g_dhcp_pkt[oi++] = 55u; g_dhcp_pkt[oi++] = 3u;
    g_dhcp_pkt[oi++] = 1u; g_dhcp_pkt[oi++] = 3u; g_dhcp_pkt[oi++] = 6u;
    g_dhcp_pkt[oi++] = 255u;  /* end */
}

static void dhcp_parse(const uint8_t *d, uint16_t len) {
    if (len < 240u + 5u) return;
    if (d[0] != 2u) return;              /* must be BOOTREPLY */
    uint32_t xid; nmemcpy(&xid, d+4, 4);
    if (ntohl(xid) != g_dhcp_xid) return;
    uint32_t magic; nmemcpy(&magic, d+236, 4);
    if (ntohl(magic) != DHCP_MAGIC) return;

    uint32_t yip_be; nmemcpy(&yip_be, d+16, 4);
    ip4_t offered = ntohl(yip_be);

    uint8_t mtype = 0;
    ip4_t sid = 0, mask = 0, gw = 0, dns = 0;
    int p = 240;
    while (p < (int)len) {
        uint8_t opt = d[p++]; if (opt == 255u) break; if (opt == 0u) continue;
        if (p >= (int)len) break;
        uint8_t ol = d[p++]; if (p + ol > (int)len) break;
        if (opt == 53u && ol >= 1u) mtype = d[p];
        else if (opt == 54u && ol >= 4u) { uint32_t v; nmemcpy(&v,d+p,4); sid  = ntohl(v); }
        else if (opt ==  1u && ol >= 4u) { uint32_t v; nmemcpy(&v,d+p,4); mask = ntohl(v); }
        else if (opt ==  3u && ol >= 4u) { uint32_t v; nmemcpy(&v,d+p,4); gw   = ntohl(v); }
        else if (opt ==  6u && ol >= 4u) { uint32_t v; nmemcpy(&v,d+p,4); dns  = ntohl(v); }
        p += ol;
    }
    if (mtype == 2u) {         /* Offer */
        g_dhcp_offered = offered;
        g_dhcp_server  = sid;
        g_dhcp_mask    = mask;
        g_dhcp_gw      = gw;
        g_dhcp_dns     = dns;
    } else if (mtype == 5u) {  /* ACK */
        g_net_ip   = offered;
        g_net_mask = mask ? mask : g_dhcp_mask;
        g_net_gw   = gw   ? gw   : g_dhcp_gw;
        g_net_dns  = dns  ? dns  : g_dhcp_dns;
        g_dhcp_acked = 1;
    }
}

/* ── NTP ────────────────────────────────────────────────────────────────── */
#define NTP_UNIX_OFFSET 2208988800u    /* seconds from 1900-01-01 to 1970-01-01 */

static uint8_t g_ntp_pkt[48];

static void ntp_parse(const uint8_t *d, uint16_t len) {
    if (len < 48u) return;
    /* Transmit Timestamp at offset 40: 32-bit seconds since 1900 */
    uint32_t secs_be; nmemcpy(&secs_be, d+40, 4);
    uint32_t secs = ntohl(secs_be);
    if (secs < NTP_UNIX_OFFSET) return;   /* sanity: pre-1970? */
    g_ntp_time = (uint64_t)secs - NTP_UNIX_OFFSET;
    g_ntp_ok   = 1;
}

/* ── DNS ────────────────────────────────────────────────────────────────── */
static uint8_t  g_dns_q[512];
static uint16_t g_dns_qlen;

static int dns_encode_name(const char *name, uint8_t *out, int max) {
    int oi = 0;
    while (*name && oi < max - 2) {
        /* count label length */
        int ll = 0; const char *p = name;
        while (*p && *p != '.') { p++; ll++; }
        if (ll > 63 || oi + 1 + ll >= max) return -1;
        out[oi++] = (uint8_t)ll;
        for (int i = 0; i < ll; i++) out[oi++] = name[i];
        name = *p ? p + 1 : p;
    }
    out[oi++] = 0u;
    return oi;
}

static void dns_build(const char *name, uint16_t txid) {
    nmemset(g_dns_q, 0, sizeof(g_dns_q));
    g_dns_q[0] = (uint8_t)(txid >> 8);
    g_dns_q[1] = (uint8_t)(txid & 0xFFu);
    g_dns_q[2] = 0x01u; g_dns_q[3] = 0x00u;   /* flags: standard query */
    g_dns_q[4] = 0x00u; g_dns_q[5] = 0x01u;   /* QDCOUNT=1 */
    int nlen = dns_encode_name(name, g_dns_q + 12, 500);
    if (nlen < 0) { g_dns_qlen = 0; return; }
    int qi = 12 + nlen;
    g_dns_q[qi++] = 0x00u; g_dns_q[qi++] = 0x01u;  /* QTYPE=A */
    g_dns_q[qi++] = 0x00u; g_dns_q[qi++] = 0x01u;  /* QCLASS=IN */
    g_dns_qlen = (uint16_t)qi;
}

/* Skip a DNS name (handles pointer compression). Returns new pos. */
static int dns_skip_name(const uint8_t *d, int pos, int len) {
    while (pos < len) {
        if ((d[pos] & 0xC0u) == 0xC0u) { return pos + 2; }
        if (!d[pos]) { return pos + 1; }
        pos += d[pos] + 1;
    }
    return len;
}

static void dns_parse(const uint8_t *d, uint16_t len) {
    if (len < 12u) return;
    uint16_t rxid = (uint16_t)((d[0]<<8)|d[1]);
    if (rxid != g_dns_txid) return;
    if (!(d[2] & 0x80u)) return;    /* not a response */

    uint16_t qdcount = (uint16_t)((d[4]<<8)|d[5]);
    uint16_t ancount = (uint16_t)((d[6]<<8)|d[7]);
    if (!ancount) return;

    int pos = 12;
    /* Skip question section */
    for (int q = 0; q < (int)qdcount && pos < (int)len; q++) {
        pos = dns_skip_name(d, pos, len);
        pos += 4;   /* QTYPE + QCLASS */
    }
    /* Parse answer section */
    for (int a = 0; a < (int)ancount && pos < (int)len; a++) {
        pos = dns_skip_name(d, pos, len);
        if (pos + 10 > (int)len) break;
        uint16_t rtype  = (uint16_t)((d[pos]<<8)|d[pos+1]);
        uint16_t rdlen  = (uint16_t)((d[pos+8]<<8)|d[pos+9]);
        pos += 10;
        if (rtype == 1u && rdlen == 4u && pos + 4 <= (int)len) {
            uint32_t ip_be; nmemcpy(&ip_be, d+pos, 4);
            g_dns_result = ntohl(ip_be);
            g_dns_ok = 1;
            return;
        }
        pos += rdlen;
    }
}

/* ── ICMP receive dispatcher ────────────────────────────────────────────── */
static void dispatch_icmp(ip4_t sip, const uint8_t *icmp, uint16_t len) {
    (void)sip;
    if (len < 8u) return;
    if (icmp[0] != 0u) return;   /* only care about echo reply (type=0) */
    uint16_t id  = (uint16_t)((icmp[4]<<8)|icmp[5]);
    uint16_t seq = (uint16_t)((icmp[6]<<8)|icmp[7]);
    if (id == g_icmp_id) {
        g_icmp_seq = seq;
        g_icmp_got = 1;
    }
}

/* ── Packet dispatcher ──────────────────────────────────────────────────── */
/* ── Socket UDP generico (uno alla volta) per l'ABI Linux ────────────────── */
static uint16_t g_udp_lport = 0;          /* porta locale attiva (0 = nessuna) */
static volatile int g_udp_rx_ready = 0;
static uint8_t  g_udp_rx[2048];
static uint32_t g_udp_rx_len = 0;
static ip4_t    g_udp_rx_src = 0;
static uint16_t g_udp_rx_sport = 0;

/* ── UDP sockets ───────────────────────────────────────────────────────────
 * A table of datagram sockets for userspace: each has its local port (bound
 * or ephemeral, 49152–65535) and a queue of received datagrams with their
 * source address.  Every process resolving names has its own socket, so
 * concurrent DNS lookups no longer steal each other's replies. */
static int arp_resolve(ip4_t ip, mac_addr_t *out);
#define UDP_SOCKS 64
#define UDP_QLEN  32
#define UDP_MAXD  1472
typedef struct { uint16_t len, sport; ip4_t src; uint8_t data[UDP_MAXD]; } udp_dgram_t;
typedef struct { int used; uint16_t lport; udp_dgram_t *q; int qh, qn; uint32_t gen; } udp_sock_t;
static udp_sock_t g_udp[UDP_SOCKS];
/* Queue updates run in netd (delivery) and in syscalls (reads): no preemption inside. */
#ifdef __aarch64__
static inline uint64_t udp_lock(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void udp_unlock(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }
#else
static inline uint64_t udp_lock(void) { return 0; }
static inline void udp_unlock(uint64_t d) { (void)d; }
#endif
static uint16_t   g_udp_next_eph = 49152;
extern void *kmalloc(uint64_t);
extern void  kfree(void *);

static int udp_port_used(uint16_t port) {
    if (port == 68u || port == 1053u || port == 1123u) return 1;    /* the kernel's own clients */
    for (int i = 0; i < UDP_SOCKS; i++) if (g_udp[i].used && g_udp[i].lport == port) return 1;
    return 0;
}
static int udp_valid(int id) { return id >= 0 && id < UDP_SOCKS && g_udp[id].used; }
int net_udp_socket(void) {
    for (int i = 0; i < UDP_SOCKS; i++) if (!g_udp[i].used) {
        udp_dgram_t *q = kmalloc(sizeof(udp_dgram_t) * UDP_QLEN);
        if (!q) return -12;
        g_udp[i].used = 1; g_udp[i].lport = 0; g_udp[i].q = q; g_udp[i].qh = g_udp[i].qn = 0;
        return i;
    }
    return -24;                                                      /* -EMFILE */
}
/* port 0 = any free ephemeral port.  Returns the port or -EADDRINUSE. */
int net_udp_bind(int id, uint16_t port) {
    if (!udp_valid(id)) return -9;
    if (port) { if (udp_port_used(port)) return -98; g_udp[id].lport = port; return port; }
    { extern void random_bytes(void *, uint64_t); uint16_t r; random_bytes(&r, sizeof r);
      g_udp_next_eph = (uint16_t)(49152 + r % 16384); }          /* random start (RFC 6056) */
    for (int k = 0; k < 16384; k++) {
        uint16_t p = g_udp_next_eph;
        g_udp_next_eph = (uint16_t)(g_udp_next_eph == 65535 ? 49152 : g_udp_next_eph + 1);
        if (!udp_port_used(p)) { g_udp[id].lport = p; return p; }
    }
    return -98;
}
uint16_t net_udp_port(int id) { return udp_valid(id) ? g_udp[id].lport : 0; }
void net_udp_free(int id) {
    if (!udp_valid(id)) return;
    kfree(g_udp[id].q); g_udp[id].q = 0; g_udp[id].used = 0; g_udp[id].lport = 0;
}
int net_udp_pending(int id) { return udp_valid(id) ? g_udp[id].qn : 0; }
uint32_t net_udp_gen(int id) { return udp_valid(id) ? g_udp[id].gen : 0; }
static void udp_deliver(uint16_t dport, ip4_t src, uint16_t sport, const uint8_t *p, uint16_t n) {
    for (int i = 0; i < UDP_SOCKS; i++) {
        udp_sock_t *s = &g_udp[i];
        if (!s->used || s->lport != dport) continue;
        uint64_t f = udp_lock();
        if (s->qn == UDP_QLEN) { udp_unlock(f); return; }            /* full: dropped, as UDP may */
        udp_dgram_t *d = &s->q[(s->qh + s->qn) % UDP_QLEN];
        if (n > UDP_MAXD) n = UDP_MAXD;
        for (uint16_t k = 0; k < n; k++) d->data[k] = p[k];
        d->len = n; d->src = src; d->sport = sport;
        s->qn++; s->gen++;
        udp_unlock(f);
        return;
    }
}
/* Sends one datagram (binding an ephemeral port first if needed). */
int net_udp_send(int id, ip4_t dst, uint16_t dport, const uint8_t *data, uint32_t len) {
    if (!udp_valid(id)) return -9;
    if (!g_udp[id].lport && net_udp_bind(id, 0) < 0) return -98;
    if (len > UDP_MAXD) return -90;                                  /* -EMSGSIZE (no fragmentation) */
    if ((dst >> 24) == 127u || (g_net_ip && dst == g_net_ip)) {      /* loopback */
        udp_deliver(dport, dst, g_udp[id].lport, data, (uint16_t)len);
        return (int)len;
    }
    uint8_t seg[8 + UDP_MAXD];
    uint16_t ul = (uint16_t)(8u + len), sp = g_udp[id].lport;
    seg[0] = (uint8_t)(sp >> 8); seg[1] = (uint8_t)sp; seg[2] = (uint8_t)(dport >> 8); seg[3] = (uint8_t)dport;
    seg[4] = (uint8_t)(ul >> 8); seg[5] = (uint8_t)ul; seg[6] = 0; seg[7] = 0;   /* checksum optional in IPv4 */
    nmemcpy(seg + 8, data, len);
    if (net_ip_output(dst, 17u, seg, ul) < 0) return -113;           /* -EHOSTUNREACH */
    return (int)len;
}
/* Takes the oldest datagram: -EAGAIN when none.  A datagram longer than
 * `max` is truncated (the rest is lost, as on Linux); *full gets its length. */
int net_udp_recv_from(int id, uint8_t *buf, uint32_t max, ip4_t *src, uint16_t *sport, uint32_t *full, int peek) {
    if (!udp_valid(id)) return -9;
    udp_sock_t *s = &g_udp[id];
    uint64_t lk = udp_lock();
    if (!s->qn) { udp_unlock(lk); return -11; }
    udp_dgram_t *d = &s->q[s->qh];
    uint32_t n = d->len < max ? d->len : max;
    for (uint32_t k = 0; k < n; k++) buf[k] = d->data[k];
    if (src) *src = d->src;
    if (sport) *sport = d->sport;
    if (full) *full = d->len;
    if (!peek) { s->qh = (s->qh + 1) % UDP_QLEN; s->qn--; s->gen++; }
    udp_unlock(lk);
    return (int)n;
}

static void dispatch_udp(ip4_t src_ip, const uint8_t *u, uint16_t ulen) {
    if (ulen < 8u) return;
    uint16_t dport = (uint16_t)((u[2]<<8)|u[3]);
    const uint8_t *payload = u + 8u;
    uint16_t plen = (uint16_t)(ulen - 8u);

    if (dport == 68u)   dhcp_parse(payload, plen);  /* DHCP reply  */
    else if (dport == 1123u) ntp_parse(payload, plen);  /* NTP reply   */
    else if (dport == 1053u) dns_parse(payload, plen);  /* DNS reply   */
    else if (dport != g_udp_lport || !g_udp_lport)
        udp_deliver(dport, src_ip, (uint16_t)((u[0] << 8) | u[1]), payload, plen);
    else {                                                  /* the legacy single socket */
        uint32_t n = plen; if (n > sizeof(g_udp_rx)) n = sizeof(g_udp_rx);
        for (uint32_t i = 0; i < n; i++) g_udp_rx[i] = payload[i];
        g_udp_rx_len   = n;
        g_udp_rx_src   = src_ip;
        g_udp_rx_sport = (uint16_t)((u[0] << 8) | u[1]);
        g_udp_rx_ready = 1;
    }
}

static void dispatch_ipv4(const uint8_t *ip, uint16_t len) {
    if (len < 20u) return;
    uint8_t ihl = (uint8_t)((ip[0] & 0x0Fu) * 4u);
    if (ihl < 20u || ihl > len) return;
    uint16_t iptotal = (uint16_t)((ip[2]<<8)|ip[3]);

    uint32_t dip_be; nmemcpy(&dip_be, ip+16, 4); ip4_t dip = ntohl(dip_be);
    uint32_t sip_be; nmemcpy(&sip_be, ip+12, 4); ip4_t sip = ntohl(sip_be);

    /* Accept: our IP, broadcast 255.255.255.255, or pre-DHCP (ip==0) */
    if (dip != g_net_ip && dip != 0xFFFFFFFFu) {
        if (g_net_ip != 0u) return;
    }

    uint16_t payload_len = (uint16_t)(iptotal - ihl);
    if (payload_len > len - ihl) payload_len = (uint16_t)(len - ihl);

    if (ip[9] == 1u) {   /* ICMP */
        dispatch_icmp(sip, ip + ihl, payload_len);
    } else if (ip[9] == 17u) {   /* UDP */
        dispatch_udp(sip, ip + ihl, payload_len);
    } else if (ip[9] == 6u) {   /* TCP */
        tcp_input(sip, dip, ip + ihl, payload_len);
    }
}

static void dispatch_eth(const uint8_t *frame, uint16_t len) {
    if (len < 14u) return;
    uint16_t et = (uint16_t)((frame[12]<<8)|frame[13]);
    if      (et == 0x0806u) arp_handle(frame+14, (uint16_t)(len-14u));
    else if (et == 0x0800u) dispatch_ipv4(frame+14, (uint16_t)(len-14u));
}

/* ── RTL8139 RX poll ────────────────────────────────────────────────────── */
static uint8_t g_rx_pkt[1600];  /* copy buffer (BSS) */

void net_poll(void) {
    if (!g_net_hw_ok) return;
#ifdef HYENA_ARM64
    /* ARM: frames from virtio-net → dispatch_eth (up to 64 per round).  Both
     * the netd kernel task and blocking readers call this: a try-lock keeps
     * it from running twice at once (the scheduler is preemptive). */
    static volatile int busy;
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    int mine = !busy; if (mine) busy = 1;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    if (!mine) return;
    static unsigned char rxf[2048];
    int got = 0;
    g_in_netpoll = 1;
    for (int k = 0; k < 64; k++) {
        int n = netdev_rx(rxf, sizeof rxf);
        if (n <= 0) break;
        dispatch_eth(rxf, (uint16_t)n);
        got++;
    }
    got += tcp_tick();                           /* retransmissions, loopback, TIME_WAIT */
    g_in_netpoll = 0;
    busy = 0;
    if (got) { extern void task_wake_events(void); task_wake_events(); }
    return;
#else
    /* Guardia anti-reentrancy: net_poll è chiamato sia dal loop di lettura
     * (interruzioni ON) sia dal timer IRQ → non deve rientrare su se stesso.
     * Check+set atomico (IF off), poi si ripristina l'IF del chiamante. */
    static volatile int g_np_busy = 0;
    uint64_t fl;
    __asm__ volatile("pushfq; pop %0; cli" : "=r"(fl) :: "memory");
    if (g_np_busy) { __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc"); return; }
    g_np_busy = 1;
    __asm__ volatile("push %0; popfq" :: "r"(fl) : "memory", "cc");

    for (int iter = 0; iter < 128; iter++) {
        /* Get read position (chip stores CAPR - 16) */
        uint16_t cur = (uint16_t)(rRTLW(RTL_CAPR) + 16u);
        uint16_t end = rRTLW(RTL_CBR);
        if (cur == end) break;              /* ring buffer empty */

        uint32_t off = cur;   /* ring 64K → offset = cur (uint16_t) */

        /* 4-byte RX header: status[1:0] length[3:2] (con wrap a 64K) */
        uint16_t rx_status = (uint16_t)(g_rx_buf[off % 65536u]
                           | ((uint16_t)g_rx_buf[(off+1u) % 65536u]<<8));
        uint16_t rx_size   = (uint16_t)(g_rx_buf[(off+2u) % 65536u]
                           | ((uint16_t)g_rx_buf[(off+3u) % 65536u]<<8));

        if (!(rx_status & 0x0001u)) break;  /* ROK not set — packet not ready */
        if (rx_size < 4u || rx_size > 1518u) {
            /* Bad packet: skip to end of ring */
            RTLW(RTL_CAPR, (uint16_t)(end - 16u));
            break;
        }

        /* Copy packet (strip 4-byte CRC) — con wrap a 64K (il pacchetto può
         * essere spezzato al bordo dell'anello). */
        uint16_t pkt_len = (uint16_t)(rx_size - 4u);
        for (uint32_t i = 0; i < pkt_len && i < 1600u; i++)
            g_rx_pkt[i] = g_rx_buf[(off + 4u + i) % 65536u];

        /* Advance CAPR: 4-byte-aligned next position, minus 16 */
        uint16_t new_cur = (uint16_t)((cur + 4u + rx_size + 3u) & ~3u);
        RTLW(RTL_CAPR, (uint16_t)(new_cur - 16u));

        /* Acknowledge ROK */
        RTLW(RTL_ISR, (uint16_t)ISR_ROK);

        dispatch_eth(g_rx_pkt, pkt_len);
    }

    /* ACK di TX-OK e — se capitato — recovery da RX overflow/FIFO-over:
     * risincronizza il puntatore di lettura al buffer corrente e pulisce i bit,
     * così il ring riparte pulito invece di restare corrotto. */
    uint16_t isr = rRTLW(RTL_ISR);
    if (isr & (0x0010u | 0x0040u)) {   /* RxOverflow | RxFIFOOver */
        RTLW(RTL_CAPR, (uint16_t)(rRTLW(RTL_CBR) - 16u));
        RTLW(RTL_ISR, (uint16_t)(0x0010u | 0x0040u | ISR_ROK));
    }
    if (isr & ISR_TOK) RTLW(RTL_ISR, (uint16_t)ISR_TOK);

    g_np_busy = 0;
#endif
}

/* ── ARP resolver (blocking, up to 5 s) ────────────────────────────────── */
static int arp_resolve(ip4_t ip, mac_addr_t *out) {
    if (g_arp_ok && g_arp_ip == ip) { *out = g_arp_mac; return 1; }
    g_arp_ip = ip; g_arp_ok = 0;

    uint32_t deadline = timer_ticks + 500u;
    while (timer_ticks < deadline) {
        arp_request(ip);
        uint32_t w = timer_ticks + 50u;
        while (timer_ticks < w) {
            net_poll();
            if (g_arp_ok && g_arp_ip == ip) { *out = g_arp_mac; return 1; }
            CPU_HALT();
        }
    }
    return 0;
}

/* ── CMOS / RTC read ────────────────────────────────────────────────────── */
static uint8_t cmos_read(uint8_t reg) {
    outb(0x70u, (uint8_t)(0x80u | reg));   /* disable NMI + select register */
    return inb(0x71u);
}
static uint8_t bcd2bin(uint8_t v) { return (uint8_t)((v >> 4) * 10u + (v & 0x0Fu)); }

/* Gregorian date → days since Unix epoch (Howard Hinnant algorithm) */
static int64_t civil_to_days(int y, int m, int d) {
    if (m <= 2) y--;
    int era = (y >= 0 ? y : y - 399) / 400;
    int yoe = y - era * 400;
    int doy = (153*(m + (m > 2 ? -3 : 9)) + 2)/5 + d - 1;
    int doe = yoe*365 + yoe/4 - yoe/100 + doy;
    return (int64_t)era * 146097 + doe - 719468;
}
static uint64_t civil_to_unix(int y, int mo, int d, int h, int mi, int s) {
    int64_t days = civil_to_days(y, mo, d);
    return (uint64_t)((uint64_t)(days * 86400)
           + (uint64_t)h * 3600u + (uint64_t)mi * 60u + (uint64_t)s);
}

static void rtc_read_time(void) {
#ifdef HYENA_ARM64
    return;   /* niente CMOS RTC su ARM (l'ora sarà 0/da NTP) */
#endif
    /* Wait until RTC update not in progress */
    for (int i = 0; i < 10000; i++) {
        if (!(cmos_read(0x0Au) & 0x80u)) break;
    }
    uint8_t sec  = cmos_read(0x00u);
    uint8_t min  = cmos_read(0x02u);
    uint8_t hour = cmos_read(0x04u);
    uint8_t day  = cmos_read(0x07u);
    uint8_t mon  = cmos_read(0x08u);
    uint8_t year = cmos_read(0x09u);
    uint8_t cent = cmos_read(0x32u);  /* not reliable on all hw */
    uint8_t statb = cmos_read(0x0Bu);

    int is_bcd = !(statb & 0x04u);
    if (is_bcd) {
        sec  = bcd2bin(sec);  min  = bcd2bin(min);
        hour = bcd2bin(hour); day  = bcd2bin(day);
        mon  = bcd2bin(mon);  year = bcd2bin(year);
        cent = bcd2bin(cent);
    }
    int full_year = cent ? (int)cent * 100 + year : 2000 + year;

    g_wall_time = civil_to_unix(full_year, mon, day, hour, min, sec);
    g_wall_tick = timer_ticks;
}

/* ── Public: net_init ───────────────────────────────────────────────────── */
void net_init(void) {
    /* Read RTC for approximate wall time (NTP will refine later) */
    rtc_read_time();

    /* Initialise NIC */
    if (rtl8139_init()) {
        g_net_hw_ok = 1;
    }
}

/* ── Public: net_up (DHCP 4-way) ────────────────────────────────────────── */
int net_up(void) {
    if (!g_net_hw_ok) return 0;

    /* Phase 1: Discover */
    g_dhcp_offered = 0; g_dhcp_server = 0; g_dhcp_acked = 0;
    dhcp_build(1u, 0, 0);

    uint32_t deadline = timer_ticks + 500u;
    while (timer_ticks < deadline) {
        udp_send(&MAC_BCAST, 0xFFFFFFFFu, 0u, 68u, 67u, g_dhcp_pkt, 300u);
        uint32_t w = timer_ticks + 100u;
        while (timer_ticks < w) {
            net_poll();
            if (g_dhcp_offered) goto got_offer;
            CPU_HALT();
        }
    }
    return 0;

got_offer:
    /* Phase 2: Request */
    dhcp_build(3u, g_dhcp_offered, g_dhcp_server);
    deadline = timer_ticks + 500u;
    while (timer_ticks < deadline) {
        udp_send(&MAC_BCAST, 0xFFFFFFFFu, 0u, 68u, 67u, g_dhcp_pkt, 300u);
        uint32_t w = timer_ticks + 100u;
        while (timer_ticks < w) {
            net_poll();
            if (g_dhcp_acked) goto got_ack;
            CPU_HALT();
        }
    }
    return 0;

got_ack:
    g_net_ready = 1;
    /* Pre-warm ARP cache for gateway */
    { mac_addr_t dummy; arp_resolve(g_net_gw, &dummy); }
    return 1;
}

/* ── Public: net_ntp ────────────────────────────────────────────────────── */
int net_ntp(ip4_t server_ip, uint64_t *unix_out) {
    if (!g_net_ready) return 0;

    mac_addr_t gw_mac;
    if (!arp_resolve(g_net_gw, &gw_mac)) return 0;

    nmemset(g_ntp_pkt, 0, 48u);
    g_ntp_pkt[0] = 0x23u;   /* LI=0, VN=4, Mode=3 (client) */
    g_ntp_ok = 0; g_ntp_time = 0;

    uint32_t deadline = timer_ticks + 500u;
    while (timer_ticks < deadline) {
        udp_send(&gw_mac, server_ip, g_net_ip, 1123u, 123u, g_ntp_pkt, 48u);
        uint32_t w = timer_ticks + 100u;
        while (timer_ticks < w) {
            net_poll();
            if (g_ntp_ok) {
                *unix_out = g_ntp_time;
                /* Update wall clock */
                g_wall_time = g_ntp_time;
                g_wall_tick = timer_ticks;
                return 1;
            }
            CPU_HALT();
        }
    }
    return 0;
}

/* ── Public: net_dns_resolve ────────────────────────────────────────────── */
int net_dns_resolve(const char *name, ip4_t *out) {
    if (!g_net_ready || !g_net_dns) return 0;

    mac_addr_t gw_mac;
    if (!arp_resolve(g_net_gw, &gw_mac)) return 0;

    g_dns_txid   = (uint16_t)(timer_ticks ^ 0xABCDu);
    g_dns_ok     = 0;
    g_dns_result = 0;
    dns_build(name, g_dns_txid);
    if (!g_dns_qlen) return 0;

    uint32_t deadline = timer_ticks + 500u;
    while (timer_ticks < deadline) {
        udp_send(&gw_mac, g_net_dns, g_net_ip, 1053u, 53u, g_dns_q, g_dns_qlen);
        uint32_t w = timer_ticks + 100u;
        while (timer_ticks < w) {
            net_poll();
            if (g_dns_ok) { *out = g_dns_result; return 1; }
            CPU_HALT();
        }
    }
    return 0;
}

/* ── Public: time helpers ───────────────────────────────────────────────── */
uint64_t net_get_time(void) {
    if (!g_wall_time) return 0;
    return g_wall_time + (timer_ticks - g_wall_tick) / 100u;
}

/* Days since epoch → calendar date (Howard Hinnant) */
static void days_to_date(uint64_t days, int *y, int *mo, int *d) {
    int64_t z  = (int64_t)days + 719468;
    int64_t era_l = (z >= 0 ? z : z - 146096) / 146097;
    int era = (int)era_l;
    int doe = (int)(z - era_l * 146097);
    int yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
    int yy  = yoe + era * 400;
    int doy = doe - (365*yoe + yoe/4 - yoe/100);
    int mp  = (5*doy + 2) / 153;
    *d  = doy - (153*mp + 2)/5 + 1;
    *mo = mp < 10 ? mp + 3 : mp - 9;
    *y  = *mo <= 2 ? yy + 1 : yy;
}

void net_fmt_time(uint64_t ts, char *buf26) {
    int s  = (int)(ts % 60u); ts /= 60u;
    int mi = (int)(ts % 60u); ts /= 60u;
    int h  = (int)(ts % 24u); ts /= 24u;
    int y, mo, d;
    days_to_date(ts, &y, &mo, &d);

    /* Format: "YYYY-MM-DD HH:MM:SS UTC" */
    static const char digits[] = "0123456789";
    int i = 0;
    buf26[i++] = digits[(y/1000)%10]; buf26[i++] = digits[(y/100)%10];
    buf26[i++] = digits[(y/10)%10];   buf26[i++] = digits[y%10];
    buf26[i++] = '-';
    buf26[i++] = digits[mo/10]; buf26[i++] = digits[mo%10];
    buf26[i++] = '-';
    buf26[i++] = digits[d/10];  buf26[i++] = digits[d%10];
    buf26[i++] = ' ';
    buf26[i++] = digits[h/10];  buf26[i++] = digits[h%10];
    buf26[i++] = ':';
    buf26[i++] = digits[mi/10]; buf26[i++] = digits[mi%10];
    buf26[i++] = ':';
    buf26[i++] = digits[s/10];  buf26[i++] = digits[s%10];
    buf26[i++] = ' '; buf26[i++] = 'U'; buf26[i++] = 'T'; buf26[i++] = 'C';
    buf26[i++] = '\0';
}

void net_fmt_ip(ip4_t ip, char *buf16) {
    /* "A.B.C.D\0" — max 15 chars */
    uint8_t b[4] = {
        (uint8_t)(ip >> 24), (uint8_t)(ip >> 16),
        (uint8_t)(ip >>  8), (uint8_t)(ip)
    };
    int i = 0;
    for (int j = 0; j < 4; j++) {
        if (j) buf16[i++] = '.';
        uint8_t v = b[j];
        if (v >= 100u) { buf16[i++] = (char)('0' + v/100u); v %= 100u; buf16[i++] = (char)('0'+v/10u); }
        else if (v >= 10u) { buf16[i++] = (char)('0'+v/10u); }
        buf16[i++] = (char)('0' + v % 10u);
    }
    buf16[i] = '\0';
}

/* ── UDP socket API (per l'ABI Linux: socket SOCK_DGRAM, DNS di musl) ─────── */
int net_udp_open(void) {
    if (g_udp_lport == 0) g_udp_lport = 45001u;   /* porta locale fissa */
    g_udp_rx_ready = 0;
    return (int)g_udp_lport;
}
void net_udp_close(void) { g_udp_lport = 0; g_udp_rx_ready = 0; }

int net_udp_sendto(ip4_t dst, uint16_t dport, const uint8_t *data, uint32_t len) {
    if (g_udp_lport == 0) net_udp_open();
    mac_addr_t gw;
    if (!arp_resolve(g_net_gw, &gw)) return -1;
    if (len > 1400u) len = 1400u;
    udp_send(&gw, dst, g_net_ip, g_udp_lport, dport, data, (uint16_t)len);
    return (int)len;
}

/* Attende un datagramma UDP (fino a timeout_ticks).  Il chiamante deve avere
 * le interruzioni ABILITATE (net_poll + hlt: la NIC è pollata, il timer avanza
 * timer_ticks per il timeout). */
int net_udp_ready(void) { return g_udp_rx_ready; }
int net_udp_recv(uint8_t *buf, uint32_t maxlen, ip4_t *src, uint16_t *sport,
                 uint32_t timeout_ticks) {
    uint32_t deadline = timer_ticks + timeout_ticks;
    while (timer_ticks < deadline) {
        if (g_udp_rx_ready) {
            uint32_t n = g_udp_rx_len; if (n > maxlen) n = maxlen;
            for (uint32_t i = 0; i < n; i++) buf[i] = g_udp_rx[i];
            if (src)   *src   = g_udp_rx_src;
            if (sport) *sport = g_udp_rx_sport;
            g_udp_rx_ready = 0;
            return (int)n;
        }
        net_poll();
        CPU_HALT();
    }
    return -1;  /* timeout */
}

/* ── Public: net_ping ───────────────────────────────────────────────────── */
/* Send one ICMP echo request to target and wait for a reply.
 * Returns 0 on success (sets *rtt_ms_out to round-trip time in ms),
 * or -1 on timeout (5 s).                                                   */
int net_ping(ip4_t target, uint16_t id, uint16_t seq, uint32_t *rtt_ms_out) {
    if (!g_net_ready) return -1;

    mac_addr_t gw_mac;
    if (!arp_resolve(g_net_gw, &gw_mac)) return -1;

    g_icmp_id  = id;
    g_icmp_got = 0;

    uint32_t t_start = timer_ticks;
    icmp_send_echo(&gw_mac, target, id, seq);

    uint32_t deadline = timer_ticks + 500u;   /* 5 s timeout */
    while (timer_ticks < deadline) {
        net_poll();
        if (g_icmp_got && g_icmp_seq == seq) {
            uint32_t rtt_ticks = timer_ticks - t_start;
            if (rtt_ms_out) *rtt_ms_out = rtt_ticks * 10u;   /* 100 Hz → ms */
            return 0;
        }
        CPU_HALT();
    }
    return -1;
}

void net_fmt_mac(const mac_addr_t *mac, char *buf18) {
    static const char h[] = "0123456789abcdef";
    int i = 0;
    for (int j = 0; j < 6; j++) {
        if (j) buf18[i++] = ':';
        buf18[i++] = h[mac->b[j] >> 4];
        buf18[i++] = h[mac->b[j] & 0x0Fu];
    }
    buf18[i] = '\0';
}
