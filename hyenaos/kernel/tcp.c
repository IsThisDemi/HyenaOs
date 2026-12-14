/* tcp.c — TCP for the socket layer.
 *
 * Connections (tcb_t) follow the RFC 793 state machine: active and passive
 * opens (connect, listen/accept), both directions of close, RST.  Sending is
 * reliable: data stays in a send ring until acknowledged, the retransmission
 * timer backs off exponentially (and gives up with ETIMEDOUT), three
 * duplicate ACKs retransmit at once, the peer's window and MSS are honoured
 * and a closed window is probed.  Received data goes to a receive ring whose
 * free space is the advertised window; out-of-order segments are dropped and
 * re-requested with a duplicate ACK.  Windows are scaled (RFC 7323) when both
 * sides offer it in their SYNs: 256 KB of receive buffer instead of 64 KB.  Segments for 127.0.0.0/8 or our own
 * address never reach the NIC: they go through a loopback queue.
 *
 * Everything runs with interrupts masked (one CPU: netd delivers segments,
 * syscalls call the API, the timer drives retransmissions), so the state of
 * a connection never changes under a caller.  Nothing here sleeps: blocking
 * semantics are the socket layer's (kernel/arch/arm64/file.c). */
#include <stdint.h>
#include "../include/net.h"

extern int   net_ip_output(ip4_t dst, uint8_t proto, const uint8_t *payload, uint16_t len);
extern ip4_t net_local_ip(void);
extern volatile uint32_t timer_ticks;
extern void *kmalloc(uint64_t);
extern void  kfree(void *);

enum { T_CLOSED, T_LISTEN, T_SYN_SENT, T_SYN_RCVD, T_ESTAB, T_FIN_WAIT1, T_FIN_WAIT2,
       T_CLOSE_WAIT, T_CLOSING, T_LAST_ACK, T_TIME_WAIT };

#define TCP_MAX    256
#define RXSZ       (256u * 1024u)            /* with window scaling (RFC 7323) */
#define TXSZ       (128u * 1024u)
#define WS_OURS    3                          /* we advertise up to 512 KB */
#define MSS_OURS   1460u
#define RTO_MIN    20u                   /* ticks (10 ms): 200 ms          */
#define RTO_MAX    1000u                 /* 10 s                           */
#define MAX_RETRY  10
#define TIME_WAIT_TICKS 100u             /* 1 s: QEMU's NAT needs no more  */
#define F_FIN 0x01
#define F_SYN 0x02
#define F_RST 0x04
#define F_PSH 0x08
#define F_ACK 0x10

typedef struct tcb {
    int      used, state, err, orphan;            /* orphan: closed by its owner */
    ip4_t    lip, rip; uint16_t lport, rport;
    /* send side: [snd_una, snd_nxt) in flight, then unsent data up to tx_len */
    uint32_t iss, snd_una, snd_nxt, snd_wnd, snd_wl1, snd_wl2;
    uint8_t *tx; uint32_t tx_start, tx_len;        /* ring: tx[tx_start] = byte at snd_una */
    int      fin_queued, fin_sent;                 /* our FIN: wanted / in flight  */
    uint16_t mss;
    uint8_t  ws_on, snd_ws, rcv_ws;                /* window scaling: agreed; peer's and our shift */
    /* receive side */
    uint32_t irs, rcv_nxt;
    uint8_t *rx; uint32_t rx_head, rx_len;         /* ring, rx_len bytes readable  */
    int      rx_fin;                               /* peer sent FIN (EOF after rx) */
    int      shut_rd;
    /* timers */
    uint32_t rto, rto_at, tw_at; int retries, dupacks;
    /* listen */
    int      backlog_max, *acceptq, nacc, parent;
    uint32_t gen;                                  /* events, for epoll ET        */
} tcb_t;

static tcb_t *g_tcb[TCP_MAX];
extern void random_bytes(void *, uint64_t);
static uint16_t g_next_port = 32768;

static inline uint64_t lock(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void unlock(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }
static void mcpy(void *d, const void *s, uint32_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static int seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static int seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }
static int is_local(ip4_t ip) { return (ip >> 24) == 127u || ip == net_local_ip(); }

/* ── loopback: segments to ourselves wait here until tcp_tick ─────────── */
#define LOOPQ 256
typedef struct { ip4_t src, dst; uint16_t len; uint8_t seg[MSS_OURS + 64]; } loopseg_t;
static loopseg_t *g_loop; static int g_loop_h, g_loop_n;

static uint16_t cksum(ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len) {
    uint32_t sum = (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + 6u + len;
    for (uint16_t i = 0; i + 1 < len; i += 2) sum += (uint32_t)(seg[i] << 8 | seg[i + 1]);
    if (len & 1) sum += (uint32_t)seg[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

/* Emits one segment.  `data` may wrap around the send ring (off = index). */
static void emit(ip4_t src, ip4_t dst, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                 uint8_t flags, uint16_t wnd, const uint8_t *ring, uint32_t ringsz, uint32_t off, uint32_t len, int mss_opt) {
    uint8_t seg[MSS_OURS + 64];
    /* mss_opt: 1 = MSS, 2 = MSS + window scale (SYN / SYN-ACK only) */
    uint16_t hl = mss_opt == 2 ? 28 : mss_opt ? 24 : 20, tot = (uint16_t)(hl + len);
    seg[0] = (uint8_t)(sport >> 8); seg[1] = (uint8_t)sport; seg[2] = (uint8_t)(dport >> 8); seg[3] = (uint8_t)dport;
    seg[4] = (uint8_t)(seq >> 24); seg[5] = (uint8_t)(seq >> 16); seg[6] = (uint8_t)(seq >> 8); seg[7] = (uint8_t)seq;
    seg[8] = (uint8_t)(ack >> 24); seg[9] = (uint8_t)(ack >> 16); seg[10] = (uint8_t)(ack >> 8); seg[11] = (uint8_t)ack;
    seg[12] = (uint8_t)((hl / 4) << 4); seg[13] = flags;
    seg[14] = (uint8_t)(wnd >> 8); seg[15] = (uint8_t)wnd;
    seg[16] = seg[17] = seg[18] = seg[19] = 0;
    if (mss_opt) { seg[20] = 2; seg[21] = 4; seg[22] = (uint8_t)(MSS_OURS >> 8); seg[23] = (uint8_t)MSS_OURS; }
    if (mss_opt == 2) { seg[24] = 1; seg[25] = 3; seg[26] = 3; seg[27] = WS_OURS; }   /* NOP, WS */
    for (uint32_t i = 0; i < len; i++) seg[hl + i] = ring[(off + i) % ringsz];
    uint16_t c = cksum(src, dst, seg, tot);
    seg[16] = (uint8_t)(c >> 8); seg[17] = (uint8_t)c;
    if (is_local(dst)) {
        if (!g_loop) g_loop = kmalloc(sizeof(loopseg_t) * LOOPQ);
        if (!g_loop || g_loop_n == LOOPQ) return;                 /* dropped: TCP retransmits */
        loopseg_t *l = &g_loop[(g_loop_h + g_loop_n++) % LOOPQ];
        l->src = src; l->dst = dst; l->len = tot; mcpy(l->seg, seg, tot);
        return;
    }
    net_ip_output(dst, 6, seg, tot);
}
static uint32_t rx_free(tcb_t *t) { return t->rx ? RXSZ - t->rx_len : 0; }
static uint16_t rx_window(tcb_t *t) {                         /* as advertised: scaled */
    uint32_t w = rx_free(t) >> t->rcv_ws;
    return (uint16_t)(w > 65535u ? 65535u : w);
}
static void send_ctl(tcb_t *t, uint32_t seq, uint8_t flags) {
    if (flags & F_SYN) {                                       /* SYN windows are never scaled */
        uint32_t w = rx_free(t); if (w > 65535u) w = 65535u;
        int opt = (!(flags & F_ACK) || t->ws_on) ? 2 : 1;       /* offer WS; answer it if offered */
        emit(t->lip, t->rip, t->lport, t->rport, seq, t->rcv_nxt, flags, (uint16_t)w, 0, 1, 0, 0, opt);
        return;
    }
    emit(t->lip, t->rip, t->lport, t->rport, seq, t->rcv_nxt, flags, rx_window(t), 0, 1, 0, 0, 0);
}
static void send_rst_for(ip4_t src, ip4_t dst, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, int ack_valid) {
    if (ack_valid) emit(dst, src, dport, sport, ack, 0, F_RST, 0, 0, 1, 0, 0, 0);
    else emit(dst, src, dport, sport, 0, seq, F_RST | F_ACK, 0, 0, 1, 0, 0, 0);
}

/* ── connection table ─────────────────────────────────────────────────── */
static tcb_t *T(int id) { return id >= 0 && id < TCP_MAX && g_tcb[id] && g_tcb[id]->used ? g_tcb[id] : 0; }
static int tcb_new(void) {
    for (int i = 0; i < TCP_MAX; i++) {
        if (g_tcb[i] && g_tcb[i]->used) continue;
        tcb_t *t = g_tcb[i] ? g_tcb[i] : kmalloc(sizeof(tcb_t));
        if (!t) return -12;
        uint8_t *z = (uint8_t *)t; for (uint32_t k = 0; k < sizeof *t; k++) z[k] = 0;
        t->used = 1; t->mss = 536; t->rto = RTO_MIN * 5; t->parent = -1;
        g_tcb[i] = t;
        return i;
    }
    return -24;                                               /* -EMFILE */
}
static void tcb_free(int id) {
    tcb_t *t = T(id); if (!t) return;
    if (t->rx) kfree(t->rx);
    if (t->tx) kfree(t->tx);
    if (t->acceptq) {                                         /* never accepted: reset them */
        for (int i = 0; i < t->nacc; i++) { tcb_t *c = T(t->acceptq[i]); if (c) { send_ctl(c, c->snd_nxt, F_RST | F_ACK); tcb_free(t->acceptq[i]); } }
        kfree(t->acceptq);
    }
    t->rx = t->tx = 0; t->acceptq = 0; t->used = 0;
}
static int bufs(tcb_t *t) {
    if (!t->rx) t->rx = kmalloc(RXSZ);
    if (!t->tx) t->tx = kmalloc(TXSZ);
    return t->rx && t->tx;
}
static int port_used(uint16_t p) {
    for (int i = 0; i < TCP_MAX; i++) { tcb_t *t = T(i); if (t && t->lport == p && t->state != T_TIME_WAIT && t->parent < 0) return 1; }
    return 0;
}
static uint16_t eph_port(void) {
    { uint16_t r; random_bytes(&r, sizeof r); g_next_port = (uint16_t)(32768 + r % 28232); }   /* random start */
    for (int k = 0; k < 28232; k++) {
        uint16_t p = g_next_port; g_next_port = (uint16_t)(g_next_port >= 60999 ? 32768 : g_next_port + 1);
        if (!port_used(p)) return p;
    }
    return 0;
}
/* Initial sequence numbers and ephemeral ports come from the CRNG: guessing
 * them is how blind spoofing and injection attacks start (RFC 6528, 6056). */
static uint32_t new_iss(void) { uint32_t v; random_bytes(&v, sizeof v); return v; }
static void event(tcb_t *t) { t->gen++; }
static void set_closed(tcb_t *t, int err) {
    t->state = T_CLOSED; if (err && !t->err) t->err = err;
    event(t);
}
static void finish(int id) {                                  /* fully closed: free if orphaned */
    tcb_t *t = T(id); if (!t) return;
    if (t->orphan) tcb_free(id);
}

/* ── output ───────────────────────────────────────────────────────────── */
/* Sends what the window allows: new data, then our FIN once data is out. */
static void output(tcb_t *t) {
    if (t->state != T_ESTAB && t->state != T_CLOSE_WAIT && t->state != T_FIN_WAIT1 &&
        t->state != T_CLOSING && t->state != T_LAST_ACK) return;
    for (;;) {
        uint32_t inflight = t->snd_nxt - t->snd_una - (t->fin_sent ? 1u : 0u);
        uint32_t unsent = t->tx_len > inflight ? t->tx_len - inflight : 0;
        uint32_t wnd = t->snd_wnd, used = t->snd_nxt - t->snd_una;
        uint32_t room = wnd > used ? wnd - used : 0;
        if (unsent && room && !t->fin_sent) {
            uint32_t n = unsent < room ? unsent : room;
            if (n > t->mss) n = t->mss;
            emit(t->lip, t->rip, t->lport, t->rport, t->snd_nxt, t->rcv_nxt, F_ACK | F_PSH, rx_window(t),
                 t->tx, TXSZ, (t->tx_start + inflight) % TXSZ, n, 0);
            if (t->snd_una == t->snd_nxt) t->rto_at = timer_ticks + t->rto;
            t->snd_nxt += n;
            continue;
        }
        if (unsent && !room && t->snd_una == t->snd_nxt && !t->rto_at)
            t->rto_at = timer_ticks + t->rto;                   /* persist: probe the closed window */
        if (!unsent && t->fin_queued && !t->fin_sent) {
            send_ctl(t, t->snd_nxt, F_FIN | F_ACK);
            if (t->snd_una == t->snd_nxt) t->rto_at = timer_ticks + t->rto;
            t->snd_nxt++; t->fin_sent = 1;
        }
        break;
    }
}

/* ── input ────────────────────────────────────────────────────────────── */
static void rx_store(tcb_t *t, const uint8_t *d, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) t->rx[(t->rx_head + t->rx_len + i) % RXSZ] = d[i];
    t->rx_len += n;
}
static void ack_update(tcb_t *t, uint32_t ack) {
    if (seq_le(ack, t->snd_una) || seq_lt(t->snd_nxt, ack)) return;
    uint32_t n = ack - t->snd_una, data = n;
    if (t->fin_sent && ack == t->snd_nxt) data--;              /* our FIN acknowledged */
    if (data > t->tx_len) data = t->tx_len;
    t->tx_start = (t->tx_start + data) % TXSZ; t->tx_len -= data;   /* acknowledged: gone */
    t->snd_una = ack; t->retries = 0; t->dupacks = 0;
    t->rto = t->rto > RTO_MIN * 5 ? t->rto / 2 : t->rto;
    t->rto_at = t->snd_una != t->snd_nxt ? timer_ticks + t->rto : 0;
    event(t);
}
static void listen_input(int lid, tcb_t *l, ip4_t src, ip4_t dst, uint16_t sport, uint16_t dport,
                         uint32_t seq, uint8_t fl, uint16_t mss, int ws) {
    if (fl & F_RST) return;
    if (fl & F_ACK) { send_rst_for(src, dst, sport, dport, seq, 0, 0); return; }
    if (!(fl & F_SYN)) return;
    if (l->nacc >= l->backlog_max) return;                     /* full: the peer retries */
    int pending = 0;
    for (int i = 0; i < TCP_MAX; i++) { tcb_t *c = T(i); if (c && c->parent == lid && c->state == T_SYN_RCVD) pending++; }
    if (pending + l->nacc >= l->backlog_max) return;
    int id = tcb_new(); if (id < 0) return;
    tcb_t *c = T(id);
    if (!bufs(c)) { tcb_free(id); return; }
    c->lip = dst; c->rip = src; c->lport = dport; c->rport = sport; c->parent = lid; c->orphan = 1;
    c->irs = seq; c->rcv_nxt = seq + 1;
    if (ws >= 0) { c->ws_on = 1; c->snd_ws = (uint8_t)ws; c->rcv_ws = WS_OURS; }
    c->iss = new_iss(); c->snd_una = c->iss; c->snd_nxt = c->iss + 1; c->mss = mss;
    c->state = T_SYN_RCVD;
    send_ctl(c, c->iss, F_SYN | F_ACK);
    c->rto_at = timer_ticks + c->rto;
}
void tcp_input(ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len) {
    if (len < 20) return;
    uint64_t lk = lock();
    uint16_t sport = (uint16_t)(seg[0] << 8 | seg[1]), dport = (uint16_t)(seg[2] << 8 | seg[3]);
    uint32_t seq = (uint32_t)seg[4] << 24 | (uint32_t)seg[5] << 16 | (uint32_t)seg[6] << 8 | seg[7];
    uint32_t ack = (uint32_t)seg[8] << 24 | (uint32_t)seg[9] << 16 | (uint32_t)seg[10] << 8 | seg[11];
    uint16_t hl = (uint16_t)((seg[12] >> 4) * 4); uint8_t fl = seg[13];
    uint16_t wnd = (uint16_t)(seg[14] << 8 | seg[15]);
    if (hl < 20 || hl > len) { unlock(lk); return; }
    uint16_t mss = 536; int ws = -1;
    for (uint16_t o = 20; o + 1 < hl; ) {                       /* options: MSS, window scale */
        uint8_t k = seg[o];
        if (k == 0) break;
        if (k == 1) { o++; continue; }
        uint8_t ol = seg[o + 1]; if (ol < 2) break;
        if (k == 2 && ol == 4 && o + 3 < hl) mss = (uint16_t)(seg[o + 2] << 8 | seg[o + 3]);
        if (k == 3 && ol == 3 && o + 2 < hl) ws = seg[o + 2] > 14 ? 14 : seg[o + 2];
        o = (uint16_t)(o + ol);
    }
    if (mss > MSS_OURS) mss = MSS_OURS;
    const uint8_t *data = seg + hl; uint32_t dlen = len - hl;

    int id = -1, lid = -1;
    for (int i = 0; i < TCP_MAX; i++) {
        tcb_t *t = T(i); if (!t || t->lport != dport) continue;
        if (t->state == T_LISTEN) { if (lid < 0) lid = i; continue; }
        if (t->state != T_CLOSED && t->rport == sport && t->rip == src) { id = i; break; }
    }
    if (id < 0) {
        if (lid >= 0) listen_input(lid, T(lid), src, dst, sport, dport, seq, fl, mss, ws);
        else if (!(fl & F_RST)) send_rst_for(src, dst, sport, dport, seq + dlen + ((fl & F_SYN) ? 1 : 0) + ((fl & F_FIN) ? 1 : 0), ack, (fl & F_ACK) != 0);
        unlock(lk); return;
    }
    tcb_t *t = T(id);
    uint32_t swnd = (t->ws_on && !(fl & F_SYN)) ? (uint32_t)wnd << t->snd_ws : wnd;   /* peer's window, bytes */

    if (t->state == T_SYN_SENT) {
        if ((fl & F_ACK) && (seq_le(ack, t->iss) || seq_lt(t->snd_nxt, ack))) { unlock(lk); return; }
        if (fl & F_RST) { if (fl & F_ACK) { set_closed(t, 111); finish(id); } unlock(lk); return; }   /* ECONNREFUSED */
        if (fl & F_SYN) {
            t->irs = seq; t->rcv_nxt = seq + 1; t->mss = mss;
            if (ws >= 0) { t->ws_on = 1; t->snd_ws = (uint8_t)ws; t->rcv_ws = WS_OURS; }
            if (fl & F_ACK) {
                t->snd_una = ack; t->snd_wnd = wnd; t->snd_wl1 = seq; t->snd_wl2 = ack;
                t->state = T_ESTAB; t->rto_at = 0; t->retries = 0;
                send_ctl(t, t->snd_nxt, F_ACK);
                event(t); output(t);
            } else {                                            /* simultaneous open */
                t->state = T_SYN_RCVD;
                send_ctl(t, t->iss, F_SYN | F_ACK);
            }
        }
        unlock(lk); return;
    }

    /* acceptability: the segment must overlap the receive window */
    uint32_t rwnd = rx_free(t);
    int ok;
    if (dlen == 0) ok = seq == t->rcv_nxt || (rwnd && seq_le(t->rcv_nxt, seq) && seq_lt(seq, t->rcv_nxt + rwnd));
    else ok = rwnd > 0 && seq_lt(seq, t->rcv_nxt + rwnd) && seq_lt(t->rcv_nxt, seq + dlen + 1);
    if (!ok) {
        if (!(fl & F_RST)) send_ctl(t, t->snd_nxt, F_ACK);        /* re-synchronize */
        unlock(lk); return;
    }
    if (fl & F_RST) {
        int was_syn = t->state == T_SYN_RCVD && t->parent >= 0;
        set_closed(t, t->state == T_CLOSE_WAIT || t->state == T_ESTAB || t->state == T_FIN_WAIT1 || t->state == T_FIN_WAIT2 ? 104 : 111);
        if (was_syn || t->orphan) tcb_free(id);
        unlock(lk); return;
    }
    if (fl & F_SYN) {                                          /* SYN in the window: reset */
        send_ctl(t, t->snd_nxt, F_RST); set_closed(t, 104); finish(id);
        unlock(lk); return;
    }
    if (!(fl & F_ACK)) { unlock(lk); return; }

    if (t->state == T_SYN_RCVD) {
        if (seq_lt(t->snd_una, ack) && seq_le(ack, t->snd_nxt)) {
            t->snd_una = ack; t->snd_wnd = swnd; t->snd_wl1 = seq; t->snd_wl2 = ack;
            t->state = T_ESTAB; t->rto_at = 0; t->retries = 0;
            tcb_t *l = T(t->parent);
            if (l && l->state == T_LISTEN && l->nacc < l->backlog_max) { l->acceptq[l->nacc++] = id; event(l); }
            else { send_ctl(t, t->snd_nxt, F_RST); tcb_free(id); unlock(lk); return; }
        } else { send_rst_for(src, dst, sport, dport, seq, ack, 1); unlock(lk); return; }
    }

    /* ACK processing */
    uint32_t prev_una = t->snd_una;
    if (seq_lt(t->snd_una, ack) && seq_le(ack, t->snd_nxt)) ack_update(t, ack);
    else if (ack == t->snd_una && dlen == 0 && t->snd_una != t->snd_nxt && swnd == t->snd_wnd) {
        if (++t->dupacks == 3) {                                /* fast retransmit */
            uint32_t n = t->tx_len < t->mss ? t->tx_len : t->mss;
            if (n) emit(t->lip, t->rip, t->lport, t->rport, t->snd_una, t->rcv_nxt, F_ACK, rx_window(t), t->tx, TXSZ, t->tx_start, n, 0);
        }
    }
    if (seq_lt(t->snd_wl1, seq) || (t->snd_wl1 == seq && seq_le(t->snd_wl2, ack))) {
        if (t->snd_wnd != swnd) event(t);
        t->snd_wnd = swnd; t->snd_wl1 = seq; t->snd_wl2 = ack;
    }
    int fin_acked = t->fin_sent && t->snd_una == t->snd_nxt;
    if (fin_acked) {
        if (t->state == T_FIN_WAIT1) t->state = T_FIN_WAIT2;
        else if (t->state == T_CLOSING) { t->state = T_TIME_WAIT; t->tw_at = timer_ticks + TIME_WAIT_TICKS; }
        else if (t->state == T_LAST_ACK) { set_closed(t, 0); finish(id); unlock(lk); return; }
    }
    (void)prev_una;

    /* data, in order only */
    int need_ack = 0;
    if (dlen && (t->state == T_ESTAB || t->state == T_FIN_WAIT1 || t->state == T_FIN_WAIT2)) {
        if (seq == t->rcv_nxt) {
            uint32_t room = RXSZ - t->rx_len, n = dlen < room ? dlen : room;
            if (!t->shut_rd) rx_store(t, data, n);
            t->rcv_nxt += n; event(t);
            if (n < dlen) fl &= (uint8_t)~F_FIN;               /* FIN beyond what we took */
        } else if (seq_lt(seq, t->rcv_nxt) && seq_lt(t->rcv_nxt, seq + dlen)) {   /* partly old */
            uint32_t skip = t->rcv_nxt - seq, room = RXSZ - t->rx_len, n = dlen - skip < room ? dlen - skip : room;
            if (!t->shut_rd) rx_store(t, data + skip, n);
            t->rcv_nxt += n; event(t);
        } else fl &= (uint8_t)~F_FIN;                          /* out of order: dropped */
        need_ack = 1;
    }
    if ((fl & F_FIN) && seq + dlen == t->rcv_nxt) {
        t->rcv_nxt++; t->rx_fin = 1; need_ack = 1; event(t);
        if (t->state == T_ESTAB || t->state == T_SYN_RCVD) t->state = T_CLOSE_WAIT;
        else if (t->state == T_FIN_WAIT1) t->state = T_CLOSING;          /* our FIN not acked yet */
        else if (t->state == T_FIN_WAIT2) { t->state = T_TIME_WAIT; t->tw_at = timer_ticks + TIME_WAIT_TICKS; }
    }
    if (need_ack) send_ctl(t, t->snd_nxt, F_ACK);
    output(t);
    unlock(lk);
}

/* Delivers queued loopback segments now (they may queue answers: loop). */
static volatile int g_draining;
static int loop_drain(int max) {
    int n = 0;
    uint64_t lk = lock();
    if (g_draining) { unlock(lk); return 0; }
    g_draining = 1;
    while (g_loop_n && n < max) {
        loopseg_t l = g_loop[g_loop_h]; g_loop_h = (g_loop_h + 1) % LOOPQ; g_loop_n--; n++;
        unlock(lk);
        tcp_input(l.src, l.dst, l.seg, l.len);
        lk = lock();
    }
    g_draining = 0;
    unlock(lk);
    return n;
}
/* After an API call: local peers see its segments at once. */
static void loop_kick(void) {
    extern void task_wake_events(void);
    if (g_loop_n && loop_drain(4096)) task_wake_events();
}

/* ── timers (every tick, from netd) ───────────────────────────────────── */
/* Returns how many things happened (sockets whose state may have changed). */
int tcp_tick(void) {
    int events = 0;
    uint64_t lk = lock();
    unlock(lk);
    events += loop_drain(4096);                                 /* loopback deliveries */
    lk = lock();
    uint32_t now = timer_ticks;
    for (int id = 0; id < TCP_MAX; id++) {
        tcb_t *t = T(id); if (!t) continue;
        if (t->state == T_TIME_WAIT && (int32_t)(now - t->tw_at) >= 0) { set_closed(t, 0); finish(id); events++; continue; }
        if (!t->rto_at || (int32_t)(now - t->rto_at) < 0) continue;
        events++;
        if (++t->retries > MAX_RETRY) {                          /* the peer is gone */
            if (t->state != T_SYN_SENT) send_ctl(t, t->snd_nxt, F_RST);
            set_closed(t, 110); finish(id); continue;            /* ETIMEDOUT */
        }
        t->rto = t->rto * 2 > RTO_MAX ? RTO_MAX : t->rto * 2;
        t->rto_at = now + t->rto;
        if (t->state == T_SYN_SENT) send_ctl(t, t->iss, F_SYN);
        else if (t->state == T_SYN_RCVD) send_ctl(t, t->iss, F_SYN | F_ACK);
        else {                                                   /* resend the oldest segment */
            uint32_t data = t->snd_nxt - t->snd_una - (t->fin_sent ? 1u : 0u);
            if (data > t->tx_len) data = t->tx_len;
            uint32_t n = data < t->mss ? data : t->mss;
            if (!data && !t->fin_sent && t->tx_len && t->snd_wnd == 0) n = 1;   /* window probe */
            if (n) emit(t->lip, t->rip, t->lport, t->rport, t->snd_una, t->rcv_nxt, F_ACK | F_PSH, rx_window(t), t->tx, TXSZ, t->tx_start, n, 0);
            else if (t->fin_sent) send_ctl(t, t->snd_nxt - 1, F_FIN | F_ACK);
            if (!n && !t->fin_sent) t->rto_at = 0;
            else if (n == 1 && t->snd_wnd == 0 && t->snd_una == t->snd_nxt) t->retries = 0;   /* probing forever is fine */
            output(t);
        }
    }
    unlock(lk);
    return events;
}

/* ── socket API ───────────────────────────────────────────────────────── */
int tcp_socket(void) { uint64_t lk = lock(); int id = tcb_new(); unlock(lk); return id; }
int tcp_bind(int id, ip4_t ip, uint16_t port) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r = 0;
    if (!t || t->state != T_CLOSED || t->lport) r = -22;
    else if (port && port_used(port)) r = -98;                    /* EADDRINUSE */
    else { t->lport = port ? port : eph_port(); t->lip = ip; if (!t->lport) r = -98; }
    unlock(lk); return r;
}
int tcp_listen(int id, int backlog) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r = 0;
    if (!t || (t->state != T_CLOSED && t->state != T_LISTEN)) r = -22;
    else {
        if (backlog < 1) backlog = 1;
        if (backlog > 128) backlog = 128;
        if (!t->lport) t->lport = eph_port();
        if (!t->acceptq) t->acceptq = kmalloc(sizeof(int) * 128);
        if (!t->acceptq) r = -12;
        else { t->backlog_max = backlog; t->state = T_LISTEN; }
    }
    unlock(lk); return r;
}
/* A connection taken from the accept queue, or -EAGAIN. */
int tcp_accept(int id) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r = -11;
    if (!t || t->state != T_LISTEN) r = -22;
    else if (t->nacc) {
        r = t->acceptq[0];
        for (int i = 1; i < t->nacc; i++) t->acceptq[i - 1] = t->acceptq[i];
        t->nacc--;
        tcb_t *c = T(r); if (c) { c->orphan = 0; c->parent = -1; }
        event(t);
    }
    unlock(lk); loop_kick(); return r;
}
/* Starts an active open; the socket layer waits for the outcome. */
int tcp_connect(int id, ip4_t ip, uint16_t port) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r = -115;            /* EINPROGRESS */
    if (!t) r = -9;
    else if (t->state == T_SYN_SENT) r = -114;                       /* EALREADY */
    else if (t->state != T_CLOSED) r = t->state == T_LISTEN ? -22 : -106;   /* EISCONN */
    else if (!bufs(t)) r = -12;
    else {
        if (!t->lport) t->lport = eph_port();
        t->rip = ip; t->rport = port;
        t->lip = is_local(ip) ? ip : net_local_ip();
        t->iss = new_iss(); t->snd_una = t->iss; t->snd_nxt = t->iss + 1;
        t->tx_len = 0; t->tx_start = 0; t->rx_len = 0; t->rx_head = 0; t->err = 0; t->retries = 0; t->rto = RTO_MIN * 5;
        t->state = T_SYN_SENT;
        send_ctl(t, t->iss, F_SYN);
        t->rto_at = timer_ticks + t->rto;
    }
    unlock(lk); loop_kick(); return r;
}
/* Queues up to `n` bytes: the count queued, -EAGAIN when the ring is full. */
int tcp_send(int id, const uint8_t *buf, uint32_t n) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r;
    if (!t) r = -9;
    else if (t->state == T_SYN_SENT || t->state == T_SYN_RCVD) r = -11;
    else if (t->state != T_ESTAB && t->state != T_CLOSE_WAIT) r = t->err ? -t->err : -32;   /* EPIPE */
    else if (t->fin_queued) r = -32;
    else {
        uint32_t room = TXSZ - t->tx_len, k = n < room ? n : room;
        if (!k) r = -11;
        else {
            for (uint32_t i = 0; i < k; i++) t->tx[(t->tx_start + t->tx_len + i) % TXSZ] = buf[i];
            t->tx_len += k; output(t); r = (int)k;
        }
    }
    unlock(lk); loop_kick(); return r;
}
/* Reads up to `n` bytes: count, 0 at end of stream, -EAGAIN when none yet. */
int tcp_recv(int id, uint8_t *buf, uint32_t n, int peek) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r;
    if (!t) r = -9;
    else if (t->rx_len) {
        uint32_t k = n < t->rx_len ? n : t->rx_len;
        uint32_t before = rx_free(t);
        for (uint32_t i = 0; i < k; i++) buf[i] = t->rx[(t->rx_head + i) % RXSZ];
        if (!peek) {
            t->rx_head = (t->rx_head + k) % RXSZ; t->rx_len -= k; event(t);
            /* tell a sender stuck on a small window that there is room again */
            if (before < 4u * t->mss && rx_free(t) >= 4u * t->mss && (t->state == T_ESTAB || t->state == T_FIN_WAIT1 || t->state == T_FIN_WAIT2))
                send_ctl(t, t->snd_nxt, F_ACK);
        }
        r = (int)k;
    }
    else if (t->rx_fin || t->shut_rd) r = 0;
    else if (t->state == T_CLOSED) r = t->err == 104 ? -104 : (t->err ? -t->err : 0);
    else if (t->state == T_LISTEN) r = -107;                          /* ENOTCONN */
    else r = -11;
    unlock(lk); loop_kick(); return r;
}
int tcp_shutdown(int id, int how) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r = 0;
    if (!t) r = -9;
    else if (t->state == T_CLOSED || t->state == T_LISTEN || t->state == T_SYN_SENT) r = -107;
    else {
        if (how != 1) { t->shut_rd = 1; t->rx_len = 0; event(t); }
        if (how != 0 && !t->fin_queued) {
            t->fin_queued = 1;
            if (t->state == T_ESTAB || t->state == T_SYN_RCVD) t->state = T_FIN_WAIT1;
            else if (t->state == T_CLOSE_WAIT) t->state = T_LAST_ACK;
            output(t);
        }
    }
    unlock(lk); loop_kick(); return r;
}
/* The descriptor is gone: finish the connection in the background. */
void tcp_close(int id) {
    uint64_t lk = lock(); tcb_t *t = T(id);
    if (t) {
        t->orphan = 1;
        if (t->state == T_CLOSED || t->state == T_LISTEN || t->state == T_SYN_SENT) { if (t->state == T_SYN_SENT) send_ctl(t, t->snd_nxt, F_RST); tcb_free(id); }
        else if (t->rx_len && !t->rx_fin) {                       /* unread data: abort, as Linux */
            send_ctl(t, t->snd_nxt, F_RST | F_ACK); tcb_free(id);
        } else if (!t->fin_queued) {
            t->fin_queued = 1;
            if (t->state == T_ESTAB || t->state == T_SYN_RCVD) t->state = T_FIN_WAIT1;
            else if (t->state == T_CLOSE_WAIT) t->state = T_LAST_ACK;
            output(t);
        }
    }
    unlock(lk); loop_kick();
}

/* poll bits (Linux values) */
#define P_IN 0x001
#define P_OUT 0x004
#define P_ERR 0x008
#define P_HUP 0x010
#define P_RDHUP 0x2000
int tcp_poll(int id) {
    uint64_t lk = lock(); tcb_t *t = T(id); int r = 0;
    if (!t) r = P_ERR | P_HUP;
    else if (t->state == T_LISTEN) r = t->nacc ? P_IN : 0;
    else {
        if (t->rx_len || t->rx_fin || t->shut_rd) r |= P_IN;
        if (t->rx_fin) r |= P_RDHUP;
        if ((t->state == T_ESTAB || t->state == T_CLOSE_WAIT) && !t->fin_queued && t->tx_len < TXSZ) r |= P_OUT;
        if (t->state == T_CLOSED) { r |= P_HUP | P_IN; if (t->err) r |= P_ERR; if (!t->err || t->err == 104) r |= P_OUT; }
    }
    unlock(lk); return r;
}
/* SO_ERROR: the pending error, cleared by reading it. */
int tcp_sockerr(int id) { uint64_t lk = lock(); tcb_t *t = T(id); int e = t ? t->err : 9; if (t && t->state == T_CLOSED) t->err = 0; unlock(lk); return e; }
int tcp_state(int id) { tcb_t *t = T(id); return t ? t->state : T_CLOSED; }
int tcp_connecting(int id) { tcb_t *t = T(id); return t && (t->state == T_SYN_SENT || t->state == T_SYN_RCVD); }
int tcp_connected(int id) { tcb_t *t = T(id); return t && t->state >= T_ESTAB && t->state != T_CLOSED; }
int tcp_rx_avail(int id) { tcb_t *t = T(id); return t ? (int)t->rx_len : 0; }
uint32_t tcp_gen(int id) { tcb_t *t = T(id); return t ? t->gen : 0; }
void tcp_names(int id, ip4_t *lip, uint16_t *lport, ip4_t *rip, uint16_t *rport) {
    tcb_t *t = T(id);
    if (lip) *lip = t ? (t->lip ? t->lip : net_local_ip()) : 0;
    if (lport) *lport = t ? t->lport : 0;
    if (rip) *rip = t ? t->rip : 0;
    if (rport) *rport = t ? t->rport : 0;
}

/* ── the old blocking interface (kernel shell, legacy callers) ─────────── */
extern void net_poll(void);
static void wait_tick(void) { __asm__ volatile("wfi"); }
int net_tcp_open(ip4_t ip, uint16_t port) {
    int id = tcp_socket(); if (id < 0) return -1;
    if (tcp_connect(id, ip, port) != -115) { tcp_close(id); return -1; }
    uint32_t end = timer_ticks + 1000;
    while (tcp_connecting(id) && (int32_t)(timer_ticks - end) < 0) wait_tick();
    if (!tcp_connected(id)) { tcp_close(id); return -1; }
    return id;
}
int net_tcp_write(int id, const uint8_t *d, uint32_t len) {
    while (len) {
        int k = tcp_send(id, d, len);
        if (k == -11) { wait_tick(); continue; }
        if (k < 0) return 0;
        d += k; len -= (uint32_t)k;
    }
    return 1;
}
int net_tcp_read(int id, uint8_t *b, uint32_t max, uint32_t timeout) {
    uint32_t end = timer_ticks + timeout;
    for (;;) {
        int k = tcp_recv(id, b, max, 0);
        if (k > 0) return k;
        if (k == 0 || (k < 0 && k != -11)) return -1;
        if ((int32_t)(timer_ticks - end) >= 0) return 0;
        wait_tick();
    }
}
void net_tcp_shut(int id) { tcp_close(id); }
int  net_tcp_status(int id) {                                  /* old constants */
    int s = tcp_state(id);
    return s == T_ESTAB ? 2 : s == T_SYN_SENT ? 1 : s == T_CLOSE_WAIT ? 4 : s == T_CLOSED ? 0 : 3;
}
int  net_tcp_rx_avail(int id) { return tcp_rx_avail(id); }
static int g_def = -1;
int  net_tcp_connect(ip4_t ip, uint16_t port) { g_def = net_tcp_open(ip, port); return g_def >= 0; }
int  net_tcp_send(const uint8_t *d, uint32_t l) { return net_tcp_write(g_def, d, l); }
int  net_tcp_recv(uint8_t *b, uint32_t m, uint32_t t) { return net_tcp_read(g_def, b, m, t); }
void net_tcp_close(void) { net_tcp_shut(g_def); g_def = -1; }
int  net_tcp_state(void) { return net_tcp_status(g_def); }
