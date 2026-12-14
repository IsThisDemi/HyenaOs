/* sock.c — AF_UNIX (local) sockets.
 *
 * Stream, seqpacket and datagram sockets with Linux semantics:
 *   socketpair; bind/listen/accept/connect on filesystem paths and on the
 *   abstract namespace (sun_path[0] == 0); getsockname/getpeername;
 *   SO_PEERCRED/SO_TYPE/SO_ERROR; shutdown; SIGPIPE/EPIPE; MSG_DONTWAIT,
 *   MSG_PEEK, MSG_NOSIGNAL; and descriptor passing with SCM_RIGHTS (what
 *   Wayland, D-Bus and many daemons rely on).
 *
 * Each socket owns the channel it READS from; a connected peer writes into
 * it.  Descriptors in flight are attached to the stream position of the first
 * byte sent with them and handed out by the recvmsg() that consumes that
 * byte (read() discards them, as Linux does).
 *
 * Bound names live in a kernel registry rather than as inodes on ext2: stat()
 * reports S_IFSOCK for them and unlink() removes them, which is what programs
 * observe. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern int   vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);

#define O_NONBLOCK 04000
#define O_CLOEXEC  02000000
#define SOCK_STREAM 1
#define SOCK_DGRAM  2
#define SOCK_SEQPACKET 5
#define MSG_PEEK     0x2
#define MSG_CTRUNC   0x8
#define MSG_TRUNC    0x20
#define MSG_DONTWAIT 0x40
#define MSG_NOSIGNAL 0x4000
#define MSG_CMSG_CLOEXEC 0x40000000
#define UBUF   (256 * 1024)
#define NINFL  64
#define NMSG   256
#define NBOUND 256

struct iovec  { uint8_t *base; uint64_t len; };
struct msghdr { void *name; uint32_t namelen; struct iovec *iov; uint64_t iovlen; void *ctl; uint64_t ctllen; int flags; };

typedef struct { uint64_t pos; file_t *f; } inflight_t;
typedef struct {
    uint8_t *buf; uint32_t head, tail, count;
    uint64_t wtotal, rtotal;                 /* bytes ever written / read      */
    inflight_t fq[NINFL]; int nfq;           /* SCM_RIGHTS in flight           */
    uint32_t msg[NMSG]; int mhead, nmsg;     /* message lengths (dgram/seqpkt) */
    int eof;                                 /* writer closed or shut down     */
} chan_t;

typedef struct usock {
    int type, listening, connected;
    char name[108]; int namelen;             /* bound address (0 = unnamed)    */
    struct usock *peer;
    chan_t *rx;
    struct usock *backlog[64]; int nback, maxback;
    int shut_rd, shut_wr, peer_gone;
    int pid, peer_pid;                       /* SO_PEERCRED                    */
    uint32_t uid, gid, peer_uid, peer_gid;   /* euid/egid at socket()/listen(), the peer's at connect */
    uint32_t accepts;                        /* connections queued (epoll ET)   */
    char dpeer[108]; int dpeerlen;           /* connected datagram target      */
} usock_t;

/* Bound names.  A path name outlives its socket (like the inode Linux leaves
 * behind) until unlink(); an abstract name disappears with its socket. */
typedef struct { char name[108]; int nlen; usock_t *s; int used; uint32_t uid, gid, mode; } uname_t;   /* owner, mode: the socket file's */
static uname_t g_names[NBOUND];

static void mcopy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void mzero(void *d, uint64_t n) { uint8_t *a = d; while (n--) *a++ = 0; }
static int  mequal(const char *a, const char *b, int n) { for (int i = 0; i < n; i++) if (a[i] != b[i]) return 0; return 1; }

static chan_t *chan_new(void) {
    chan_t *c = kmalloc(sizeof *c);
    if (!c) return 0;
    mzero(c, sizeof *c);
    c->buf = kmalloc(UBUF);
    if (!c->buf) { kfree(c); return 0; }
    return c;
}
static void chan_free(chan_t *c) {
    if (!c) return;
    for (int i = 0; i < c->nfq; i++) file_put(c->fq[i].f);
    kfree(c->buf); kfree(c);
}
static usock_t *usock_new(int type) {
    usock_t *s = kmalloc(sizeof *s);
    if (!s) return 0;
    mzero(s, sizeof *s);
    s->type = type;
    s->rx = chan_new();
    if (!s->rx) { kfree(s); return 0; }
    s->pid = proc_current() ? proc_current()->pid : 0;
    s->uid = cred_cur()->euid; s->gid = cred_cur()->egid;
    return s;
}
static file_t *usock_file(usock_t *s, int flags) {
    file_t *f = file_new(F_UNIX);
    if (!f) return 0;
    f->priv = s; f->mode = 0140777; f->flags = 2 | (flags & O_NONBLOCK);
    return f;
}
static usock_t *sock_of(file_t *f) { return (f && f->kind == F_UNIX) ? f->priv : 0; }
static void sigpipe(int flags) {
    if (flags & MSG_NOSIGNAL) return;
    thread_t *t = thread_current(); if (t) thread_kill(t->tid, 13);
}

/* ── names ─────────────────────────────────────────────────────────────── */
/* Parses a sockaddr_un into (name, namelen).  Path names are made absolute
 * against the cwd and stored NUL-terminated; abstract names keep their
 * leading NUL and exact length. */
static long parse_addr(const uint8_t *sa, long len, char *name, int *nlen) {
    if (!sa || len < 2 || len > 110) return -22;
    if (*(const uint16_t *)sa != 1) return -97;              /* -EAFNOSUPPORT */
    int pl = (int)len - 2;
    if (pl <= 0) return -22;
    const char *p = (const char *)sa + 2;
    if (p[0] == 0) { mcopy(name, p, (uint64_t)pl); *nlen = pl; return 0; }
    char tmp[110]; int k = 0;
    while (k < pl && p[k] && k < 107) { tmp[k] = p[k]; k++; }
    tmp[k] = 0;
    char abs[256];
    if (!path_resolve(proc_current()->cwd, tmp, abs, sizeof abs)) return -36;
    int n = 0; while (abs[n] && n < 107) { name[n] = abs[n]; n++; }
    name[n] = 0; *nlen = n + 1;
    return 0;
}
static uname_t *name_entry(const char *name, int nlen) {
    for (int i = 0; i < NBOUND; i++)
        if (g_names[i].used && g_names[i].nlen == nlen && mequal(g_names[i].name, name, nlen)) return &g_names[i];
    return 0;
}
static usock_t *lookup(const char *name, int nlen) { uname_t *e = name_entry(name, nlen); return e ? e->s : 0; }
static void unregister(usock_t *s) {
    for (int i = 0; i < NBOUND; i++) {
        if (!g_names[i].used || g_names[i].s != s) continue;
        g_names[i].s = 0;
        if (!g_names[i].name[0]) g_names[i].used = 0;          /* abstract: gone */
    }
}
static void put_addr(const usock_t *s, uint8_t *sa, uint32_t *lenp) {
    if (!sa || !lenp) return;
    uint8_t tmp[110]; mzero(tmp, sizeof tmp);
    *(uint16_t *)tmp = 1;
    int len = 2;
    if (s && s->namelen) { mcopy(tmp + 2, s->name, (uint64_t)s->namelen); len += s->namelen; }
    uint32_t cap = *lenp;
    mcopy(sa, tmp, cap < (uint32_t)len ? cap : (uint32_t)len);
    *lenp = (uint32_t)len;
}
int unix_path_bound(const char *path) {
    int n = 0; while (path[n]) n++;
    return name_entry(path, n + 1) != 0;
}
/* stat() of a bound socket's path: its owner and permission bits. */
int unix_path_owner(const char *path, uint32_t *uid, uint32_t *gid, uint32_t *mode) {
    int n = 0; while (path[n]) n++;
    uname_t *e = name_entry(path, n + 1);
    if (!e) return 0;
    *uid = e->uid; *gid = e->gid; *mode = e->mode;
    return 1;
}
/* chmod / chown of a bound socket's path (its file lives in this table, not
 * on disk): the owner or root may change the mode, only root the owner. */
int unix_path_chmod(const char *path, uint32_t mode, uint32_t caller_euid) {
    int n = 0; while (path[n]) n++;
    uname_t *e = name_entry(path, n + 1);
    if (!e) return -2;
    if (caller_euid && caller_euid != e->uid) return -1;          /* -EPERM */
    e->mode = mode & 07777;
    return 0;
}
int unix_path_chown(const char *path, long uid, long gid, uint32_t caller_euid) {
    int n = 0; while (path[n]) n++;
    uname_t *e = name_entry(path, n + 1);
    if (!e) return -2;
    if (caller_euid) return -1;
    if (uid != -1) e->uid = (uint32_t)uid;
    if (gid != -1) e->gid = (uint32_t)gid;
    return 0;
}
/* rename() of a bound socket's path: the name moves (Qt binds in a private
 * temporary directory, then renames the socket to its public name). */
int unix_path_rename(const char *from, const char *to) {
    int n = 0; while (from[n]) n++;
    uname_t *e = name_entry(from, n + 1);
    if (!e) return -2;
    int m = 0; while (to[m]) m++;
    if (m + 1 > (int)sizeof e->name) return -36;              /* -ENAMETOOLONG */
    uname_t *old = name_entry(to, m + 1);
    if (old && old != e) { old->used = 0; old->s = 0; }       /* replaced, as rename does */
    mcopy(e->name, to, (uint64_t)m + 1); e->nlen = m + 1;
    if (e->s) { mcopy(e->s->name, to, (uint64_t)m + 1); e->s->namelen = m + 1; }
    return 0;
}
int unix_unbind_path(const char *path) {
    int n = 0; while (path[n]) n++;
    uname_t *e = name_entry(path, n + 1);
    if (!e) return 0;
    e->used = 0; e->s = 0;
    return 1;
}

/* ── creation ──────────────────────────────────────────────────────────── */
long unix_socket(long type) {
    int t = (int)(type & 0xF);
    if (t != SOCK_STREAM && t != SOCK_DGRAM && t != SOCK_SEQPACKET) return -94;   /* -ESOCKTNOSUPPORT */
    usock_t *s = usock_new(t);
    if (!s) return -12;
    file_t *f = usock_file(s, (int)type);
    if (!f) { chan_free(s->rx); kfree(s); return -12; }
    int fd = fd_install(proc_current(), f, 0, (type & O_CLOEXEC) != 0);
    if (fd < 0) file_put(f);
    return fd;
}
long unix_socketpair(long type, int *sv) {
    int t = (int)(type & 0xF);
    if (t != SOCK_STREAM && t != SOCK_DGRAM && t != SOCK_SEQPACKET) return -94;
    if (!sv) return -14;
    usock_t *a = usock_new(t), *b = usock_new(t);
    if (!a || !b) { if (a) { chan_free(a->rx); kfree(a); } if (b) { chan_free(b->rx); kfree(b); } return -12; }
    a->peer = b; b->peer = a; a->connected = b->connected = 1;
    a->peer_pid = b->peer_pid = a->pid;
    a->peer_uid = b->peer_uid = a->uid; a->peer_gid = b->peer_gid = a->gid;
    file_t *fa = usock_file(a, (int)type), *fb = usock_file(b, (int)type);
    if (!fa || !fb) { if (fa) file_put(fa); if (fb) file_put(fb); return -12; }
    int cl = (type & O_CLOEXEC) != 0;
    int x = fd_install(proc_current(), fa, 0, cl);
    if (x < 0) { file_put(fa); file_put(fb); return x; }
    int y = fd_install(proc_current(), fb, 0, cl);
    if (y < 0) { proc_current()->fds->f[x] = 0; file_put(fa); file_put(fb); return y; }
    sv[0] = x; sv[1] = y;
    return 0;
}

/* ── bind / listen / connect / accept ─────────────────────────────────── */
long unix_bind(file_t *f, const uint8_t *sa, long len) {
    usock_t *s = sock_of(f); if (!s) return -88;
    if (s->namelen) return -22;
    char name[108]; int nlen;
    long e = parse_addr(sa, len, name, &nlen); if (e) return e;
    if (name_entry(name, nlen)) return -98;                  /* -EADDRINUSE */
    if (name[0]) {                                           /* a real file there? */
        uint16_t m; if (vfs2_stat_full(name, &m, 0, 0, 0)) return -98;
    }
    int slot = -1;
    for (int i = 0; i < NBOUND; i++) if (!g_names[i].used) { slot = i; break; }
    if (slot < 0) return -105;                               /* -ENOBUFS */
    mcopy(s->name, name, (uint64_t)nlen); s->namelen = nlen;
    mcopy(g_names[slot].name, name, (uint64_t)nlen); g_names[slot].nlen = nlen;
    g_names[slot].s = s; g_names[slot].used = 1;
    g_names[slot].uid = cred_cur()->euid; g_names[slot].gid = cred_cur()->egid;   /* as Linux: the binder owns it */
    g_names[slot].mode = 0777 & ~(proc_current() ? proc_current()->umask : 022);
    return 0;
}
long unix_listen(file_t *f, long backlog) {
    usock_t *s = sock_of(f); if (!s) return -88;
    if (s->type == SOCK_DGRAM) return -95;                   /* -EOPNOTSUPP */
    if (s->connected) return -22;
    s->listening = 1;
    s->pid = proc_current() ? proc_current()->pid : s->pid;  /* the listener's credentials, as on Linux */
    s->uid = cred_cur()->euid; s->gid = cred_cur()->egid;
    s->maxback = backlog <= 0 ? 1 : backlog > 64 ? 64 : (int)backlog;
    return 0;
}
long unix_connect(file_t *f, const uint8_t *sa, long len) {
    usock_t *s = sock_of(f); if (!s) return -88;
    char name[108]; int nlen;
    long e = parse_addr(sa, len, name, &nlen); if (e) return e;
    if (s->type == SOCK_DGRAM) {
        usock_t *t = lookup(name, nlen);
        if (!t || t->type != SOCK_DGRAM) return t ? -91 : -111;
        mcopy(s->dpeer, name, (uint64_t)nlen); s->dpeerlen = nlen;
        return 0;
    }
    if (s->connected) return -106;                           /* -EISCONN */
    if (s->listening) return -22;
    for (;;) {
        uname_t *ne = name_entry(name, nlen);
        if (!ne) return name[0] ? -2 : -111;                 /* ENOENT / ECONNREFUSED */
        if (name[0] && !cred_may(cred_cur(), ne->mode, ne->uid, ne->gid, 2)) return -13;   /* connecting needs write */
        usock_t *l = ne->s;
        if (!l || !l->listening) return -111;                /* stale name or not listening */
        if (l->type != s->type) return -91;                  /* -EPROTOTYPE */
        if (l->nback < l->maxback) {
            usock_t *srv = usock_new(s->type);
            if (!srv) return -12;
            mcopy(srv->name, l->name, (uint64_t)l->namelen); srv->namelen = l->namelen;
            srv->connected = 1; srv->peer = s; srv->pid = l->pid; srv->peer_pid = proc_current() ? proc_current()->pid : s->pid;
            srv->uid = l->uid; srv->gid = l->gid; srv->peer_uid = cred_cur()->euid; srv->peer_gid = cred_cur()->egid;
            s->peer = srv; s->connected = 1; s->peer_pid = l->pid; s->peer_uid = l->uid; s->peer_gid = l->gid;
            l->backlog[l->nback++] = srv; l->accepts++;
            task_wake_events();
            return 0;
        }
        if (f->flags & O_NONBLOCK) return -11;
        if (signal_pending()) return -4;
        task_wait_event(10);
    }
}
long unix_accept(file_t *f, uint8_t *sa, uint32_t *lenp, long flags) {
    usock_t *s = sock_of(f); if (!s) return -88;
    if (!s->listening) return -22;
    while (!s->nback) {
        if (f->flags & O_NONBLOCK) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    usock_t *c = s->backlog[0];
    for (int i = 1; i < s->nback; i++) s->backlog[i - 1] = s->backlog[i];
    s->nback--;
    file_t *nf = usock_file(c, (int)flags);
    if (!nf) { s->backlog[s->nback++] = c; return -12; }
    int fd = fd_install(proc_current(), nf, 0, (flags & O_CLOEXEC) != 0);
    if (fd < 0) { file_put(nf); return fd; }
    if (sa && lenp) put_addr(c->peer, sa, lenp);
    task_wake_events();                                      /* backlog has room */
    return fd;
}
long unix_getname(file_t *f, uint8_t *sa, uint32_t *lenp, int peer) {
    usock_t *s = sock_of(f); if (!s) return -88;
    if (!lenp) return -14;
    if (peer) {
        if (!s->connected) return -107;                      /* -ENOTCONN */
        put_addr(s->peer, sa, lenp);
    } else put_addr(s, sa, lenp);
    return 0;
}

/* ── data ──────────────────────────────────────────────────────────────── */
static uint32_t chan_space(chan_t *c) { return UBUF - c->count; }
static void chan_put(chan_t *c, const uint8_t *p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { c->buf[c->head] = p[i]; c->head = (c->head + 1) % UBUF; }
    c->count += n; c->wtotal += n;
}
static void chan_get(chan_t *c, uint8_t *p, uint32_t n, int peek) {
    uint32_t t = c->tail;
    for (uint32_t i = 0; i < n; i++) { if (p) p[i] = c->buf[t]; t = (t + 1) % UBUF; }
    if (!peek) { c->tail = t; c->count -= n; c->rtotal += n; }
}
static uint64_t iov_total(const struct iovec *iov, uint64_t n) {
    uint64_t t = 0; for (uint64_t i = 0; i < n; i++) t += iov[i].len; return t;
}
/* Linearizes iovecs (seqpacket/datagram messages are atomic). */
static uint8_t *iov_gather(const struct iovec *iov, uint64_t n, uint64_t total) {
    uint8_t *b = kmalloc(total ? total : 1);
    if (!b) return 0;
    uint64_t o = 0;
    for (uint64_t i = 0; i < n; i++) { mcopy(b + o, iov[i].base, iov[i].len); o += iov[i].len; }
    return b;
}

/* Sends iovecs (+ descriptors) to `s`'s peer, or to `to` for datagrams.
 * Syscalls are preemptible and the receiving socket can be closed (and freed,
 * unix_release) by its process at any moment: the user's data is first copied
 * into the kernel (that may fault), then the peer is looked up again and
 * written to with interrupts off, so that no release runs in between. */
static inline uint64_t sock_irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void sock_irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }
#define SEND_CHUNK (64 * 1024)
static long usend(file_t *f, usock_t *s, const struct iovec *iov, uint64_t niov,
                  file_t **fds, int nfds, int flags, const char *to, int tolen) {
    int nonblock = (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT);
    if (s->shut_wr) { sigpipe(flags); return -32; }
    uint64_t total = iov_total(iov, niov);
    if (s->type == SOCK_DGRAM || s->type == SOCK_SEQPACKET) {
        if (total > UBUF / 2) return -90;                    /* -EMSGSIZE */
        uint8_t *b = iov_gather(iov, niov, total);
        if (!b) return -12;
        for (;;) {
            uint64_t d = sock_irqsave();
            usock_t *dst; long err = 0;
            if (s->type == SOCK_DGRAM) {
                const char *nm = to ? to : s->dpeer; int nl = to ? tolen : s->dpeerlen;
                dst = s->peer ? s->peer : (nl ? lookup(nm, nl) : 0);
                if (!dst) err = (to || s->dpeerlen) ? -111 : -107;
            } else {
                dst = s->connected ? s->peer : 0;
                if (!s->connected) err = -107;
                else if (!dst) err = -32;
            }
            if (err) { sock_irqrest(d); kfree(b); if (err == -32) sigpipe(flags); return err; }
            chan_t *c = dst->rx;
            if (chan_space(c) >= total && c->nmsg < NMSG && c->nfq + nfds <= NINFL) {
                for (int i = 0; i < nfds; i++) { c->fq[c->nfq].pos = c->wtotal; c->fq[c->nfq].f = file_get(fds[i]); c->nfq++; }
                chan_put(c, b, (uint32_t)total);
                c->msg[(c->mhead + c->nmsg) % NMSG] = (uint32_t)total; c->nmsg++;
                sock_irqrest(d);
                kfree(b);
                task_wake_events();
                return (long)total;
            }
            sock_irqrest(d);
            if (nonblock) { kfree(b); return -11; }
            if (signal_pending()) { kfree(b); return -4; }
            task_wait_event(10);
        }
    }
    /* stream */
    if (!s->connected) return -107;
    uint64_t done = 0; int fds_sent = 0;
    uint8_t *kb = 0;
    if (total && !(kb = kmalloc(total < SEND_CHUNK ? total : SEND_CHUNK))) return -12;
    for (uint64_t v = 0; v < niov || (!fds_sent && nfds && total == 0); v++) {
        uint64_t len = v < niov ? iov[v].len : 0, off = 0;
        while (off < len || (!fds_sent && nfds && total == 0)) {
            uint64_t d = sock_irqsave();
            usock_t *p = s->peer;
            if (!p) { sock_irqrest(d); kfree(kb); if (done) return (long)done; sigpipe(flags); return -32; }
            uint32_t space = chan_space(p->rx);
            int fds_fit = fds_sent || p->rx->nfq + nfds <= NINFL;
            sock_irqrest(d);
            if (!space || !fds_fit) {
                if (done) { kfree(kb); return (long)done; }
                if (nonblock) { kfree(kb); return -11; }
                if (signal_pending()) { kfree(kb); return -4; }
                task_wait_event(10);
                continue;
            }
            uint64_t k = len - off;
            if (k > space) k = space;
            if (k > SEND_CHUNK) k = SEND_CHUNK;
            if (k) mcopy(kb, iov[v].base + off, k);          /* may fault: interrupts on */
            d = sock_irqsave();
            p = s->peer;                                     /* still there, still room? */
            if (!p || chan_space(p->rx) < k || (!fds_sent && p->rx->nfq + nfds > NINFL)) { sock_irqrest(d); continue; }
            chan_t *c = p->rx;
            if (!fds_sent) {
                for (int i = 0; i < nfds; i++) { c->fq[c->nfq].pos = c->wtotal; c->fq[c->nfq].f = file_get(fds[i]); c->nfq++; }
                fds_sent = 1;
            }
            if (k) chan_put(c, kb, (uint32_t)k);
            sock_irqrest(d);
            off += k; done += k;
            task_wake_events();
            if (total == 0) break;
        }
        if (total == 0) break;
    }
    kfree(kb);
    return (long)done;
}

/* Receives into iovecs; descriptors attached to consumed bytes go to *fds_out
 * (or are closed when fds_out is NULL, as with read()). */
static long urecv(file_t *f, usock_t *s, const struct iovec *iov, uint64_t niov,
                  file_t **fds_out, int *nfds_out, int maxfds, int flags, int *mflags) {
    int nonblock = (f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT), peek = (flags & MSG_PEEK) != 0;
    chan_t *c = s->rx;
    if (nfds_out) *nfds_out = 0;
    if (s->listening) return -107;
    for (;;) {
        if (c->count) break;
        if (s->shut_rd || c->eof || s->peer_gone) return 0;
        if (s->type != SOCK_DGRAM && !s->connected) return -107;
        if (nonblock) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    uint64_t want = iov_total(iov, niov), take;
    uint32_t msglen = 0;
    if (s->type == SOCK_STREAM) {
        take = want < c->count ? want : c->count;
        /* Like Linux, a read never merges data sent with different
         * descriptor batches: stop at the next attachment point. */
        uint64_t start0 = c->rtotal, stop = ~0ull;
        for (int i = 0; i < c->nfq; i++) {
            uint64_t pos = c->fq[i].pos;
            if (pos > start0 && pos < stop) stop = pos;
        }
        if (stop != ~0ull && start0 + take > stop) take = stop - start0;
    }
    else { msglen = c->msg[c->mhead]; take = want < msglen ? want : msglen; }
    uint64_t start = c->rtotal;
    /* copy out (peek copies without consuming) */
    uint32_t t = c->tail; uint64_t left = take;
    for (uint64_t v = 0; v < niov && left; v++) {
        uint64_t k = iov[v].len < left ? iov[v].len : left;
        for (uint64_t i = 0; i < k; i++) { iov[v].base[i] = c->buf[t]; t = (t + 1) % UBUF; }
        left -= k;
    }
    if (peek) return (long)take;
    uint64_t consumed = s->type == SOCK_STREAM ? take : msglen;
    chan_get(c, 0, (uint32_t)consumed, 0);
    if (s->type != SOCK_STREAM) {
        c->mhead = (c->mhead + 1) % NMSG; c->nmsg--;
        if (take < msglen && mflags) *mflags |= MSG_TRUNC;
    }
    /* descriptors attached to the bytes just consumed */
    int o = 0;
    for (int i = 0; i < c->nfq; i++) {
        if (c->fq[i].pos < start + consumed || (consumed == 0 && c->fq[i].pos == start)) {
            if (fds_out && *nfds_out < maxfds) fds_out[(*nfds_out)++] = c->fq[i].f;
            else { if (fds_out && mflags) *mflags |= MSG_CTRUNC; file_put(c->fq[i].f); }
        } else c->fq[o++] = c->fq[i];
    }
    c->nfq = o;
    task_wake_events();                                      /* room for writers */
    return (long)take;
}

long unix_read(file_t *f, uint8_t *buf, long n) {
    usock_t *s = sock_of(f); if (!s) return -9;
    struct iovec v = { buf, (uint64_t)n };
    return urecv(f, s, &v, 1, 0, 0, 0, 0, 0);
}
long unix_write(file_t *f, const uint8_t *buf, long n) {
    usock_t *s = sock_of(f); if (!s) return -9;
    struct iovec v = { (uint8_t *)buf, (uint64_t)n };
    return usend(f, s, &v, 1, 0, 0, 0, 0, 0);
}
long unix_sendto(file_t *f, const uint8_t *buf, long n, long flags, const uint8_t *sa, long salen) {
    usock_t *s = sock_of(f); if (!s) return -9;
    struct iovec v = { (uint8_t *)buf, (uint64_t)n };
    char name[108]; int nlen = 0;
    if (sa && salen) { long e = parse_addr(sa, salen, name, &nlen); if (e) return e; }
    return usend(f, s, &v, 1, 0, 0, (int)flags, nlen ? name : 0, nlen);
}
long unix_recvfrom(file_t *f, uint8_t *buf, long n, long flags, uint8_t *sa, uint32_t *lenp) {
    usock_t *s = sock_of(f); if (!s) return -9;
    struct iovec v = { buf, (uint64_t)n };
    long r = urecv(f, s, &v, 1, 0, 0, 0, (int)flags, 0);
    if (r >= 0 && sa && lenp) put_addr(s->peer, sa, lenp);
    return r;
}

/* cmsghdr: { uint64_t len; int32_t level, type; data… }, 8-byte aligned. */
#define CMSG_ALIGN(n) (((n) + 7) & ~7ull)
long unix_sendmsg(file_t *f, const struct msghdr *m, long flags) {
    usock_t *s = sock_of(f); if (!s) return -9;
    if (!m) return -14;
    file_t *fds[NINFL]; int nfds = 0;
    const uint8_t *cp = m->ctl; uint64_t left = m->ctl ? m->ctllen : 0;
    while (left >= 16) {
        uint64_t len = *(const uint64_t *)cp;
        int level = *(const int32_t *)(cp + 8), type = *(const int32_t *)(cp + 12);
        if (len < 16 || len > left) return -22;
        if (level == 1 && type == 1) {                       /* SOL_SOCKET, SCM_RIGHTS */
            int n = (int)((len - 16) / 4);
            for (int i = 0; i < n; i++) {
                file_t *x = fd_get(((const int32_t *)(cp + 16))[i]);
                if (!x) return -9;
                if (nfds == NINFL) return -109;              /* -ETOOMANYREFS */
                fds[nfds++] = x;
            }
        }                                                    /* SCM_CREDENTIALS: implied */
        uint64_t step = CMSG_ALIGN(len);
        if (step >= left) break;
        cp += step; left -= step;
    }
    char name[108]; int nlen = 0;
    if (m->name && m->namelen) { long e = parse_addr(m->name, m->namelen, name, &nlen); if (e) return e; }
    return usend(f, s, m->iov, m->iovlen, fds, nfds, (int)flags, nlen ? name : 0, nlen);
}
long unix_recvmsg(file_t *f, struct msghdr *m, long flags) {
    usock_t *s = sock_of(f); if (!s) return -9;
    if (!m) return -14;
    file_t *fds[NINFL]; int nfds = 0, mflags = 0;
    long r = urecv(f, s, m->iov, m->iovlen, fds, &nfds, NINFL, (int)flags, &mflags);
    if (r < 0) return r;
    uint64_t used = 0;
    if (nfds) {
        uint64_t need = 16 + (uint64_t)nfds * 4;
        int fit = nfds;
        if (!m->ctl || m->ctllen < need) {
            fit = m->ctl && m->ctllen > 16 ? (int)((m->ctllen - 16) / 4) : 0;
            mflags |= MSG_CTRUNC;
        }
        int32_t *out = m->ctl ? (int32_t *)((uint8_t *)m->ctl + 16) : 0;
        for (int i = 0; i < nfds; i++) {
            int fd = -1;
            if (i < fit) fd = fd_install(proc_current(), fds[i], 0, (flags & MSG_CMSG_CLOEXEC) != 0);
            if (fd < 0) { file_put(fds[i]); if (i < fit) { fit = i; mflags |= MSG_CTRUNC; } continue; }
            out[i] = fd;
        }
        if (fit) {
            uint8_t *cm = m->ctl;
            *(uint64_t *)cm = 16 + (uint64_t)fit * 4;
            *(int32_t *)(cm + 8) = 1; *(int32_t *)(cm + 12) = 1;
            used = CMSG_ALIGN(16 + (uint64_t)fit * 4);
            if (used > m->ctllen) used = m->ctllen;
        }
    }
    m->ctllen = used;
    m->flags = mflags;
    if (m->name) { uint32_t l = m->namelen; put_addr(s->peer, m->name, &l); m->namelen = l; }
    return r;
}

long unix_getsockopt(file_t *f, long level, long opt, uint8_t *val, uint32_t *lenp) {
    usock_t *s = sock_of(f); if (!s) return -88;
    if (!val || !lenp) return -14;
    int32_t v[3] = { 0, 0, 0 }; uint32_t n = 4;
    if (level != 1) { *lenp = 0; return 0; }
    switch (opt) {
    case 17:                                                 /* SO_PEERCRED */
        if (!s->connected) return -107;
        v[0] = s->peer_pid; n = 12;
        v[1] = (int32_t)ns_uid_view(proc_current(), s->peer_uid); v[2] = (int32_t)ns_gid_view(proc_current(), s->peer_gid);
        break;
    case 3:  v[0] = s->type; break;                          /* SO_TYPE */
    case 4:  v[0] = 0; break;                                /* SO_ERROR */
    case 7: case 8: v[0] = UBUF; break;                      /* SO_SNDBUF, SO_RCVBUF */
    case 30: v[0] = s->listening; break;                     /* SO_ACCEPTCONN */
    case 39: v[0] = 1; break;                                /* SO_DOMAIN: AF_UNIX */
    case 38: v[0] = 0; break;                                /* SO_PROTOCOL */
    default: v[0] = 0; break;
    }
    if (*lenp < n) n = *lenp;
    mcopy(val, v, n); *lenp = n;
    return 0;
}
long unix_shutdown(file_t *f, long how) {
    usock_t *s = sock_of(f); if (!s) return -88;
    if (how < 0 || how > 2) return -22;
    if (!s->connected) return -107;
    if (how != 1) s->shut_rd = 1;
    if (how != 0) { s->shut_wr = 1; if (s->peer) s->peer->rx->eof = 1; }
    task_wake_events();
    return 0;
}

long unix_avail(file_t *f) {
    usock_t *s = sock_of(f); if (!s) return 0;
    if (s->type != SOCK_STREAM && s->rx->nmsg) return s->rx->msg[s->rx->mhead];
    return s->rx->count;
}

int unix_poll(file_t *f) {
    usock_t *s = sock_of(f); if (!s) return POLLNVAL;
    if (s->listening) return s->nback ? POLLIN : 0;
    int r = 0;
    if (s->rx->count) r |= POLLIN;
    if (s->type == SOCK_DGRAM) {
        if (!s->peer && !s->dpeerlen) return r | POLLOUT;
        usock_t *d = s->peer ? s->peer : lookup(s->dpeer, s->dpeerlen);
        if (d && chan_space(d->rx) > UBUF / 4) r |= POLLOUT;
        return r;
    }
    if (!s->connected) return r | POLLOUT | POLLHUP;
    if (s->shut_rd || s->rx->eof) r |= POLLIN | POLLRDHUP;
    if (!s->peer || s->peer_gone) r |= POLLIN | POLLHUP | POLLRDHUP;
    else if (!s->shut_wr && chan_space(s->peer->rx)) r |= POLLOUT;
    if (s->shut_rd && s->shut_wr) r |= POLLHUP;
    return r;
}

/* Event counter for edge-triggered epoll: data in, room out, EOF, connections. */
uint32_t unix_gen(file_t *f) {
    usock_t *s = f->priv;
    if (!s) return 0;
    uint64_t g = s->accepts + (uint64_t)s->peer_gone + (uint64_t)s->shut_rd * 2;
    if (s->rx) g += s->rx->wtotal + (uint64_t)s->rx->eof * 3 + (uint64_t)s->rx->nmsg;
    if (s->peer && s->peer->rx) g += s->peer->rx->rtotal;
    return (uint32_t)g;
}
static void disconnect_peer(usock_t *p) {
    p->peer = 0; p->peer_gone = 1;
    if (p->rx) p->rx->eof = 1;
}
void unix_release(file_t *f) {
    usock_t *s = f->priv;
    if (!s) return;
    f->priv = 0;
    unregister(s);
    for (int i = 0; i < s->nback; i++) {                     /* never accepted */
        usock_t *c = s->backlog[i];
        if (c->peer) disconnect_peer(c->peer);
        chan_free(c->rx); kfree(c);
    }
    if (s->peer) disconnect_peer(s->peer);
    chan_free(s->rx);
    kfree(s);
    task_wake_events();
}
