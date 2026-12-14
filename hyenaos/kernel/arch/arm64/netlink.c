/* netlink.c — AF_NETLINK sockets.
 *
 * NETLINK_ROUTE answers the queries programs make to learn the network
 * configuration (musl's getifaddrs and if_nameindex, `ip`, the X server's
 * list of local addresses, glib's network monitor): link, address and route
 * dumps, built from the live state of the TCP/IP stack.  Two interfaces
 * exist: lo (127.0.0.1/8) and, once the NIC is up, eth0 with the DHCP lease.
 * A process in a network namespace sees only lo.  Changing the
 * configuration over netlink is refused (EPERM / EOPNOTSUPP).
 *
 * NETLINK_KOBJECT_UEVENT sockets can be created and bound (device hot-plug
 * listeners); no events are ever sent, as no device appears at run time.
 *
 * Replies are queued synchronously when a request is sent (musl reads them
 * with MSG_DONTWAIT); each request's reply is one datagram. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);

typedef uint32_t ip4_t;
extern struct { uint8_t b[6]; } g_net_mac;
extern ip4_t g_net_ip, g_net_gw, g_net_mask;

#define AF_NETLINK     16
#define NETLINK_ROUTE  0
#define NETLINK_UEVENT 15
#define O_NONBLOCK     04000
#define MSG_PEEK       0x2
#define MSG_TRUNC      0x20
#define MSG_DONTWAIT   0x40

#define NLMSG_ERROR 2
#define NLMSG_DONE  3
#define NLM_F_REQUEST 0x1
#define NLM_F_MULTI   0x2
#define NLM_F_ACK     0x4
#define NLM_F_DUMP    0x300
#define RTM_NEWLINK 16
#define RTM_GETLINK 18
#define RTM_NEWADDR 20
#define RTM_GETADDR 22
#define RTM_NEWROUTE 24
#define RTM_GETROUTE 26

#define NL_QMAX (256 * 1024)                     /* queued reply bytes */

typedef struct nlpkt { struct nlpkt *next; uint32_t len; uint8_t data[]; } nlpkt_t;
typedef struct nlsock {
    int proto;
    uint32_t portid, groups;
    nlpkt_t *head, *tail;
    uint32_t queued, gen;
} nlsock_t;

static nlsock_t *nl_of(file_t *f) { return f && f->kind == F_NETLINK ? (nlsock_t *)f->priv : 0; }
static void zero(void *p, uint64_t n) { uint8_t *b = p; while (n--) *b++ = 0; }
static void copy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static uint32_t al4(uint32_t n) { return (n + 3) & ~3u; }

long netlink_socket(long type, long proto) {
    int t = (int)(type & 0xF);
    if (t != 3 /*RAW*/ && t != 2 /*DGRAM*/) return -94;          /* -ESOCKTNOSUPPORT */
    if (proto != NETLINK_ROUTE && proto != NETLINK_UEVENT) return -93;   /* -EPROTONOSUPPORT */
    nlsock_t *s = kmalloc(sizeof *s); if (!s) return -12;
    zero(s, sizeof *s);
    s->proto = (int)proto;
    file_t *f = file_new(F_NETLINK);
    if (!f) { kfree(s); return -12; }
    f->priv = s; f->mode = 0140777; f->flags = 2 | (int)(type & O_NONBLOCK);
    int fd = fd_install(proc_current(), f, 0, (type & 02000000) != 0);
    if (fd < 0) file_put(f);
    return fd;
}
void netlink_release(file_t *f) {
    nlsock_t *s = nl_of(f); if (!s) return;
    for (nlpkt_t *p = s->head, *n; p; p = n) { n = p->next; kfree(p); }
    kfree(s); f->priv = 0;
}
static void autobind(nlsock_t *s) { if (!s->portid) s->portid = (uint32_t)proc_current()->pid; }

long netlink_bind(file_t *f, const uint8_t *sa, long len) {
    nlsock_t *s = nl_of(f); if (!s) return -88;
    if (!sa || len < 12 || *(const uint16_t *)sa != AF_NETLINK) return -22;
    uint32_t pid = *(const uint32_t *)(sa + 4), groups = *(const uint32_t *)(sa + 8);
    if (groups && s->proto == NETLINK_UEVENT && cred_cur()->euid) return -1;   /* uevent multicast: root */
    s->portid = pid ? pid : (uint32_t)proc_current()->pid;
    s->groups = groups;
    return 0;
}
long netlink_getname(file_t *f, uint8_t *sa, uint32_t *lenp, int peer) {
    nlsock_t *s = nl_of(f); if (!s) return -88;
    if (!lenp) return -14;
    uint8_t a[12]; zero(a, 12);
    *(uint16_t *)a = AF_NETLINK;
    if (!peer) { autobind(s); *(uint32_t *)(a + 4) = s->portid; *(uint32_t *)(a + 8) = s->groups; }
    uint32_t n = *lenp < 12 ? *lenp : 12;
    if (sa) copy(sa, a, n);
    *lenp = 12;
    return 0;
}

/* ── building replies ──────────────────────────────────────────────────── */
typedef struct { uint8_t *b; uint32_t len, cap; } nlbuf_t;
static uint8_t *nb_put(nlbuf_t *nb, uint32_t n) {
    n = al4(n);
    if (nb->len + n > nb->cap) {
        uint32_t nc = nb->cap ? nb->cap * 2 : 4096;
        while (nc < nb->len + n) nc *= 2;
        uint8_t *nbuf = kmalloc(nc); if (!nbuf) return 0;
        if (nb->b) { copy(nbuf, nb->b, nb->len); kfree(nb->b); }
        nb->b = nbuf; nb->cap = nc;
    }
    uint8_t *p = nb->b + nb->len; zero(p, n); nb->len += n;
    return p;
}
/* starts a message; returns its offset (the length is fixed by nb_end) */
static uint32_t nb_msg(nlbuf_t *nb, uint16_t type, uint16_t flags, uint32_t seq, uint32_t pid, const void *body, uint32_t blen) {
    uint32_t off = nb->len;
    uint8_t *h = nb_put(nb, 16); if (!h) return off;
    *(uint16_t *)(h + 4) = type; *(uint16_t *)(h + 6) = flags;
    *(uint32_t *)(h + 8) = seq; *(uint32_t *)(h + 12) = pid;
    uint8_t *b = nb_put(nb, blen); if (b) copy(b, body, blen);
    return off;
}
static void nb_attr(nlbuf_t *nb, uint16_t type, const void *data, uint32_t n) {
    uint8_t *a = nb_put(nb, 4 + n); if (!a) return;
    *(uint16_t *)a = (uint16_t)(4 + n); *(uint16_t *)(a + 2) = type;
    copy(a + 4, data, n);
}
static void nb_u32(nlbuf_t *nb, uint16_t type, uint32_t v) { nb_attr(nb, type, &v, 4); }
static void nb_u8(nlbuf_t *nb, uint16_t type, uint8_t v) { nb_attr(nb, type, &v, 1); }
static void nb_end(nlbuf_t *nb, uint32_t off) { if (nb->b && off < nb->len) *(uint32_t *)(nb->b + off) = nb->len - off; }

static void be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static int prefix_of(uint32_t mask) { int n = 0; while (mask & 0x80000000u) { n++; mask <<= 1; } return n; }

/* the interfaces this process can see: 1 = lo, 2 = eth0 */
static int eth_visible(void) { return g_net_ip != 0 && !proc_current()->ns.net; }

static void link_msg(nlbuf_t *nb, int idx, uint16_t flags, uint32_t seq, uint32_t pid) {
    uint8_t ifi[16]; zero(ifi, 16);
    int lo = idx == 1;
    *(uint16_t *)(ifi + 2) = lo ? 772 : 1;                         /* ARPHRD_LOOPBACK / ETHER */
    *(int32_t *)(ifi + 4) = idx;
    *(uint32_t *)(ifi + 8) = lo ? 0x1 | 0x8 | 0x40 | 0x10000            /* UP LOOPBACK RUNNING LOWER_UP */
                                : 0x1 | 0x2 | 0x40 | 0x1000 | 0x10000;  /* UP BROADCAST RUNNING MULTICAST LOWER_UP */
    *(uint32_t *)(ifi + 12) = 0xFFFFFFFFu;
    uint32_t off = nb_msg(nb, RTM_NEWLINK, flags, seq, pid, ifi, 16);
    nb_attr(nb, 3, lo ? "lo" : "eth0", lo ? 3 : 5);                  /* IFLA_IFNAME */
    uint8_t mac[6], bc[6];
    for (int i = 0; i < 6; i++) { mac[i] = lo ? 0 : g_net_mac.b[i]; bc[i] = lo ? 0 : 0xFF; }
    nb_attr(nb, 1, mac, 6);                                          /* IFLA_ADDRESS */
    nb_attr(nb, 2, bc, 6);                                           /* IFLA_BROADCAST */
    nb_u32(nb, 4, lo ? 65536 : 1500);                                /* IFLA_MTU */
    nb_u32(nb, 13, lo ? 1000 : 1000);                                /* IFLA_TXQLEN */
    nb_u8(nb, 16, lo ? 0 : 6);                                       /* IFLA_OPERSTATE: unknown / up */
    nb_u8(nb, 17, 0);                                                /* IFLA_LINKMODE */
    nb_attr(nb, 6, "noqueue", 8);                                    /* IFLA_QDISC */
    nb_end(nb, off);
}
static void addr_msg(nlbuf_t *nb, int idx, uint16_t flags, uint32_t seq, uint32_t pid) {
    int lo = idx == 1;
    uint32_t ip = lo ? 0x7F000001u : g_net_ip, mask = lo ? 0xFF000000u : (g_net_mask ? g_net_mask : 0xFFFFFF00u);
    uint8_t ifa[8]; zero(ifa, 8);
    ifa[0] = 2; ifa[1] = (uint8_t)prefix_of(mask); ifa[2] = 0x80;  /* AF_INET, prefix, IFA_F_PERMANENT */
    ifa[3] = lo ? 254 : 0;                                           /* RT_SCOPE_HOST / UNIVERSE */
    *(uint32_t *)(ifa + 4) = (uint32_t)idx;
    uint32_t off = nb_msg(nb, RTM_NEWADDR, flags, seq, pid, ifa, 8);
    uint8_t a[4]; be32(a, ip);
    nb_attr(nb, 1, a, 4);                                            /* IFA_ADDRESS */
    nb_attr(nb, 2, a, 4);                                            /* IFA_LOCAL */
    if (!lo) { uint8_t b[4]; be32(b, (ip & mask) | ~mask); nb_attr(nb, 4, b, 4); }   /* IFA_BROADCAST */
    nb_attr(nb, 3, lo ? "lo" : "eth0", lo ? 3 : 5);                  /* IFA_LABEL */
    nb_end(nb, off);
}
static void route_msg(nlbuf_t *nb, int dflt, uint16_t flags, uint32_t seq, uint32_t pid) {
    uint32_t mask = g_net_mask ? g_net_mask : 0xFFFFFF00u;
    uint8_t rt[12]; zero(rt, 12);
    rt[0] = 2; rt[1] = dflt ? 0 : (uint8_t)prefix_of(mask);
    rt[4] = 254;                                                     /* RT_TABLE_MAIN */
    rt[5] = dflt ? 16 : 2;                                           /* RTPROT_DHCP / KERNEL */
    rt[6] = dflt ? 0 : 253;                                          /* scope universe / link */
    rt[7] = 1;                                                       /* RTN_UNICAST */
    uint32_t off = nb_msg(nb, RTM_NEWROUTE, flags, seq, pid, rt, 12);
    nb_u32(nb, 15, 254);                                             /* RTA_TABLE */
    uint8_t a[4];
    if (dflt) { be32(a, g_net_gw); nb_attr(nb, 5, a, 4); }           /* RTA_GATEWAY */
    else { be32(a, g_net_ip & mask); nb_attr(nb, 1, a, 4); be32(a, g_net_ip); nb_attr(nb, 7, a, 4); }   /* RTA_DST, RTA_PREFSRC */
    nb_u32(nb, 4, 2);                                                /* RTA_OIF: eth0 */
    nb_end(nb, off);
}
static void err_msg(nlbuf_t *nb, const uint8_t *req, int err, uint32_t pid) {
    uint8_t body[20]; *(int32_t *)body = err; copy(body + 4, req, 16);
    uint32_t off = nb_msg(nb, NLMSG_ERROR, err ? 0 : 0x100 /*NLM_F_CAPPED*/, *(const uint32_t *)(req + 8), pid, body, 20);
    nb_end(nb, off);
}

static void enqueue(nlsock_t *s, nlbuf_t *nb) {
    if (!nb->len) return;
    if (s->queued + nb->len > NL_QMAX) { kfree(nb->b); return; }   /* receive buffer full: dropped (ENOBUFS on Linux) */
    nlpkt_t *p = kmalloc(sizeof *p + nb->len);
    if (p) {
        p->next = 0; p->len = nb->len; copy(p->data, nb->b, nb->len);
        if (s->tail) s->tail->next = p; else s->head = p;
        s->tail = p; s->queued += p->len; s->gen++;
        task_wake_events();
    }
    kfree(nb->b);
}

/* One request message: its reply (possibly a multi-part dump) is queued. */
static void handle(nlsock_t *s, const uint8_t *m, uint32_t mlen) {
    uint16_t type = *(const uint16_t *)(m + 4), flags = *(const uint16_t *)(m + 6);
    uint32_t seq = *(const uint32_t *)(m + 8), pid = s->portid;
    nlbuf_t nb = { 0, 0, 0 };
    if (!(flags & NLM_F_REQUEST)) return;
    int dump = (flags & NLM_F_DUMP) == NLM_F_DUMP;
    uint8_t fam = mlen > 16 ? m[16] : 0;
    int neth = eth_visible() ? 2 : 1;
    if (s->proto != NETLINK_ROUTE) { err_msg(&nb, m, -95, pid); enqueue(s, &nb); return; }
    switch (type) {
    case RTM_GETLINK:
        if (dump) { for (int i = 1; i <= neth; i++) link_msg(&nb, i, NLM_F_MULTI, seq, pid); break; }
        else {
            int idx = mlen >= 24 ? *(const int32_t *)(m + 20) : 0;
            if (idx < 1 || idx > neth) { err_msg(&nb, m, -19, pid); enqueue(s, &nb); return; }   /* -ENODEV */
            link_msg(&nb, idx, 0, seq, pid);
            if (flags & NLM_F_ACK) err_msg(&nb, m, 0, pid);
            enqueue(s, &nb); return;
        }
    case RTM_GETADDR:
        if (fam == 0 || fam == 2) for (int i = 1; i <= neth; i++) addr_msg(&nb, i, NLM_F_MULTI, seq, pid);
        break;
    case RTM_GETROUTE:
        if ((fam == 0 || fam == 2) && neth == 2) {
            if (g_net_gw) route_msg(&nb, 1, NLM_F_MULTI, seq, pid);
            route_msg(&nb, 0, NLM_F_MULTI, seq, pid);
        }
        break;
    default:
        if ((type & 3) == 2 && dump) break;                          /* other GET dumps: empty */
        err_msg(&nb, m, cred_cur()->euid ? -1 : -95, pid);           /* changes: -EPERM / -EOPNOTSUPP */
        enqueue(s, &nb); return;
    }
    if (dump) { int32_t z = 0; uint32_t off = nb_msg(&nb, NLMSG_DONE, NLM_F_MULTI, seq, pid, &z, 4); nb_end(&nb, off); }
    enqueue(s, &nb);
}
static long nl_send(nlsock_t *s, const uint8_t *buf, long n) {
    autobind(s);
    long at = 0;
    while (at + 16 <= n) {
        uint32_t len = *(const uint32_t *)(buf + at);
        if (len < 16 || (uint64_t)at + len > (uint64_t)n) return -22;
        handle(s, buf + at, len);
        at += al4(len);
    }
    return n;
}

/* ── the socket calls ──────────────────────────────────────────────────── */
struct iovec { void *base; uint64_t len; };
struct msghdr { void *name; uint32_t namelen; struct iovec *iov; uint64_t iovlen; void *ctl; uint64_t ctllen; int flags; };

long netlink_write(file_t *f, const uint8_t *buf, long n) {
    nlsock_t *s = nl_of(f); if (!s) return -9;
    return nl_send(s, buf, n);
}
long netlink_sendto(file_t *f, const uint8_t *buf, long n, long flags, const uint8_t *sa, long salen) {
    (void)flags;
    nlsock_t *s = nl_of(f); if (!s) return -9;
    if (sa && salen >= 8 && *(const uint32_t *)(sa + 4) != 0) return -111;   /* only the kernel (port 0) answers */
    return nl_send(s, buf, n);
}
long netlink_sendmsg(file_t *f, const struct msghdr *m, long flags) {
    nlsock_t *s = nl_of(f); if (!s) return -9;
    if (!m) return -14;
    uint64_t total = 0;
    for (uint64_t i = 0; i < m->iovlen; i++) total += m->iov[i].len;
    if (total > 65536) return -90;                                   /* -EMSGSIZE */
    uint8_t *tmp = kmalloc(total ? total : 1); if (!tmp) return -12;
    uint64_t at = 0;
    for (uint64_t i = 0; i < m->iovlen; i++) { copy(tmp + at, m->iov[i].base, m->iov[i].len); at += m->iov[i].len; }
    long r = netlink_sendto(f, tmp, (long)total, flags, m->name, m->namelen);
    kfree(tmp);
    return r;
}
/* Takes (or peeks) the next datagram into the iovecs; returns its full
 * length with MSG_TRUNC in flags, else the bytes copied. */
static long nl_recv(file_t *f, nlsock_t *s, struct iovec *iov, uint64_t niov, long flags, int *mflags) {
    while (!s->head) {
        if ((flags & MSG_DONTWAIT) || (f->flags & O_NONBLOCK)) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    nlpkt_t *p = s->head;
    uint64_t at = 0;
    for (uint64_t i = 0; i < niov && at < p->len; i++) {
        uint64_t n = p->len - at < iov[i].len ? p->len - at : iov[i].len;
        copy(iov[i].base, p->data + at, n); at += n;
    }
    long full = p->len;
    if (at < p->len) *mflags |= MSG_TRUNC;
    if (!(flags & MSG_PEEK)) {
        s->head = p->next; if (!s->head) s->tail = 0;
        s->queued -= p->len; s->gen++;
        kfree(p);
    }
    return (flags & MSG_TRUNC) ? full : (long)at;
}
static void kernel_addr(uint8_t *sa, uint32_t *lenp) {
    if (!sa || !lenp) return;
    uint8_t a[12]; zero(a, 12); *(uint16_t *)a = AF_NETLINK;
    copy(sa, a, *lenp < 12 ? *lenp : 12); *lenp = 12;
}
long netlink_read(file_t *f, uint8_t *buf, long n) {
    nlsock_t *s = nl_of(f); if (!s) return -9;
    struct iovec v = { buf, (uint64_t)n }; int mf = 0;
    return nl_recv(f, s, &v, 1, 0, &mf);
}
long netlink_recvfrom(file_t *f, uint8_t *buf, long n, long flags, uint8_t *sa, uint32_t *lenp) {
    nlsock_t *s = nl_of(f); if (!s) return -9;
    struct iovec v = { buf, (uint64_t)n }; int mf = 0;
    long r = nl_recv(f, s, &v, 1, flags, &mf);
    if (r >= 0) kernel_addr(sa, lenp);
    return r;
}
long netlink_recvmsg(file_t *f, struct msghdr *m, long flags) {
    nlsock_t *s = nl_of(f); if (!s) return -9;
    if (!m) return -14;
    int mf = 0;
    long r = nl_recv(f, s, m->iov, m->iovlen, flags, &mf);
    if (r < 0) return r;
    if (m->name) kernel_addr(m->name, &m->namelen);
    m->ctllen = 0; m->flags = mf;
    return r;
}
int netlink_poll(file_t *f) { nlsock_t *s = nl_of(f); return (s && s->head ? POLLIN : 0) | POLLOUT; }
uint32_t netlink_gen(file_t *f) { nlsock_t *s = nl_of(f); return s ? s->gen : 0; }
long netlink_avail(file_t *f) { nlsock_t *s = nl_of(f); return s && s->head ? s->head->len : 0; }

/* ── interface ioctls (SIOCGIF*) on any socket ─────────────────────────── */
static int if_index_of(const char *name) {
    if (name[0] == 'l' && name[1] == 'o' && !name[2]) return 1;
    if (eth_visible() && name[0] == 'e' && name[1] == 't' && name[2] == 'h' && name[3] == '0' && !name[4]) return 2;
    return 0;
}
static void put_sin(uint8_t *sa, uint32_t ip) { zero(sa, 16); *(uint16_t *)sa = 2; be32(sa + 4, ip); }
/* ifreq: name[16] + a 24-byte union; ifconf: int len, pointer buf.
 * Returns -ENOTTY for requests this does not handle. */
long netlink_ifioctl(unsigned long req, uint8_t *arg) {
    if (!arg) return -14;
    if (req == 0x8912) {                                             /* SIOCGIFCONF */
        int len = *(int *)arg; uint8_t *buf = *(uint8_t **)(arg + 8);
        int n = eth_visible() ? 2 : 1, out = 0;
        for (int i = 1; i <= n; i++) {
            if (!buf) { out += 40; continue; }
            if (out + 40 > len) break;
            uint8_t *r = buf + out; zero(r, 40);
            copy(r, i == 1 ? "lo" : "eth0", i == 1 ? 3 : 5);
            put_sin(r + 16, i == 1 ? 0x7F000001u : g_net_ip);
            out += 40;
        }
        *(int *)arg = out;
        return 0;
    }
    if (req == 0x8910) {                                             /* SIOCGIFNAME: index → name */
        int idx = *(int *)(arg + 16);
        if (idx == 1) { zero(arg, 16); copy(arg, "lo", 3); return 0; }
        if (idx == 2 && eth_visible()) { zero(arg, 16); copy(arg, "eth0", 5); return 0; }
        return -19;
    }
    char name[16]; copy(name, arg, 16); name[15] = 0;
    int idx = if_index_of(name), lo = idx == 1;
    uint8_t *u = arg + 16;
    uint32_t mask = lo ? 0xFF000000u : (g_net_mask ? g_net_mask : 0xFFFFFF00u), ip = lo ? 0x7F000001u : g_net_ip;
    switch (req) {
    case 0x8913: case 0x8915: case 0x8919: case 0x891b: case 0x8921: case 0x8927: case 0x8933: case 0x8942:
        if (!idx) return -19;                                        /* -ENODEV */
        break;
    case 0x8914: case 0x8916: case 0x891a: case 0x891c: case 0x8922: case 0x8924: case 0x8943:   /* SIOCSIF* */
        return cred_cur()->euid ? -1 : -95;
    default: return -25;
    }
    switch (req) {
    case 0x8913: *(uint16_t *)u = lo ? 0x1 | 0x8 | 0x40 : 0x1 | 0x2 | 0x40 | 0x1000; return 0;   /* FLAGS */
    case 0x8915: put_sin(u, ip); return 0;                                                      /* ADDR */
    case 0x8919: put_sin(u, lo ? 0 : (ip & mask) | ~mask); return 0;                            /* BRDADDR */
    case 0x891b: put_sin(u, mask); return 0;                                                    /* NETMASK */
    case 0x8921: *(int *)u = lo ? 65536 : 1500; return 0;                                       /* MTU */
    case 0x8927:                                                                                /* HWADDR */
        zero(u, 16); *(uint16_t *)u = lo ? 772 : 1;
        if (!lo) copy(u + 2, g_net_mac.b, 6);
        return 0;
    case 0x8933: *(int *)u = idx; return 0;                                                     /* INDEX */
    case 0x8942: *(int *)u = 1000; return 0;                                                    /* TXQLEN */
    }
    return -25;
}
