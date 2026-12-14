/* evfd.c — event file descriptors: epoll, eventfd, timerfd, signalfd.
 *
 * These are the building blocks of every modern event loop (libuv/Node,
 * Python asyncio, GLib, Wayland, systemd-style daemons).  All of them sit on
 * file_poll(): a file is "ready" when its poll mask says so, and waiters sleep
 * in task_wait_event(), woken whenever any producer (pipe, socket, tty,
 * signal, timer tick) makes progress.
 *
 * epoll is level-triggered; EPOLLET reports only newly-raised bits (correct
 * for programs that drain until EAGAIN, as edge-triggered users must), and
 * EPOLLONESHOT disarms an entry after one report.  Interest entries do not
 * hold a reference: an entry whose descriptor was closed (or now names a
 * different file) is dropped, which is what Linux does on the last close. */
#include <stdint.h>
#include "arm64.h"   /* uintptr helpers, kernel layout */
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern volatile uint64_t g_ticks;
extern volatile uint64_t g_wall_time;

#define O_NONBLOCK  04000
#define O_CLOEXEC   02000000

static void mcopy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static void mzero(void *d, uint64_t n) { uint8_t *a = d; while (n--) *a++ = 0; }

static long install(file_t *f, int cloexec) {
    int fd = fd_install(proc_current(), f, 0, cloexec);
    if (fd < 0) file_put(f);
    return fd;
}

/* ── clocks ────────────────────────────────────────────────────────────── */
static uint64_t mono_ns(void) {
    uint64_t c, fq; __asm__ volatile("mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(c), "=r"(fq));
    return (c / fq) * 1000000000ull + (c % fq) * 1000000000ull / fq;
}
/* Same composition as clock_gettime(CLOCK_REALTIME) in syscall.c. */
extern uint64_t clock_realtime_ns(void);
static uint64_t real_ns(void) { return clock_realtime_ns(); }
static uint64_t ts_ns(const int64_t *ts) { return (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1]; }
static void ns_ts(uint64_t ns, int64_t *ts) { ts[0] = (int64_t)(ns / 1000000000ull); ts[1] = (int64_t)(ns % 1000000000ull); }

/* ── eventfd ───────────────────────────────────────────────────────────── */
typedef struct { uint64_t count; int semaphore; uint32_t gen; } eventfd_t;
#define EFD_MAX 0xFFFFFFFFFFFFFFFEull

static long eventfd_create(unsigned initval, long flags) {
    if (flags & ~(1L | O_NONBLOCK | O_CLOEXEC)) return -22;
    file_t *f = file_new(F_EVENTFD);
    eventfd_t *e = kmalloc(sizeof *e);
    if (!f || !e) { if (f) file_put(f); if (e) kfree(e); return -12; }
    e->count = initval; e->semaphore = (flags & 1) != 0;
    f->priv = e; f->flags = 2 | (int)(flags & O_NONBLOCK); f->mode = 0600;
    return install(f, (flags & O_CLOEXEC) != 0);
}
static long eventfd_read(file_t *f, uint8_t *buf, long n) {
    eventfd_t *e = f->priv;
    if (n < 8) return -22;
    while (!e->count) {
        if (f->flags & O_NONBLOCK) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    uint64_t v = e->semaphore ? 1 : e->count;
    e->count -= v; e->gen++;
    mcopy(buf, &v, 8);
    task_wake_events();
    return 8;
}
static long eventfd_write(file_t *f, const uint8_t *buf, long n) {
    eventfd_t *e = f->priv;
    if (n < 8) return -22;
    uint64_t v; mcopy(&v, buf, 8);
    if (v == ~0ull) return -22;
    while (e->count > EFD_MAX - v) {
        if (f->flags & O_NONBLOCK) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    e->count += v; e->gen++;
    task_wake_events();
    return 8;
}

/* ── timerfd ───────────────────────────────────────────────────────────── */
typedef struct { int clock; uint64_t next, interval, expirations; uint32_t gen; } timerfd_t;   /* monotonic ns */

static void timer_update(timerfd_t *t) {
    if (!t->next) return;
    uint64_t now = mono_ns();
    if (now < t->next) return;
    if (t->interval) {
        uint64_t k = (now - t->next) / t->interval + 1;
        t->expirations += k; t->next += k * t->interval;
    } else { t->expirations++; t->next = 0; }
    t->gen++;
}
static long timerfd_create(long clock, long flags) {
    if (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9) return -22;   /* REALTIME MONOTONIC BOOTTIME *_ALARM */
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -22;
    file_t *f = file_new(F_TIMERFD);
    timerfd_t *t = kmalloc(sizeof *t);
    if (!f || !t) { if (f) file_put(f); if (t) kfree(t); return -12; }
    mzero(t, sizeof *t); t->clock = (int)clock;
    f->priv = t; f->flags = (int)(flags & O_NONBLOCK); f->mode = 0600;
    return install(f, (flags & O_CLOEXEC) != 0);
}
/* struct itimerspec { timespec it_interval, it_value; } */
static long timerfd_gettime(long fd, int64_t *cur) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind != F_TIMERFD) return -22;
    timerfd_t *t = f->priv; timer_update(t);
    uint64_t now = mono_ns(), left = t->next > now ? t->next - now : (t->next ? 1 : 0);
    ns_ts(t->interval, cur); ns_ts(left, cur + 2);
    return 0;
}
static long timerfd_settime(long fd, long flags, const int64_t *nv, int64_t *old) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind != F_TIMERFD) return -22;
    if (!nv) return -14;
    if (nv[1] < 0 || nv[1] >= 1000000000 || nv[3] < 0 || nv[3] >= 1000000000) return -22;
    if (old) timerfd_gettime(fd, old);
    timerfd_t *t = f->priv;
    uint64_t value = ts_ns(nv + 2), now = mono_ns();
    t->interval = ts_ns(nv); t->expirations = 0;
    if (!value) t->next = 0;                                  /* disarm */
    else if (flags & 1) {                                     /* TFD_TIMER_ABSTIME */
        if (t->clock == 0 || t->clock == 8) {                 /* realtime → monotonic */
            uint64_t rn = real_ns();
            t->next = value > rn ? now + (value - rn) : now;
        } else t->next = value;
        if (!t->next) t->next = 1;
    } else t->next = now + value;
    task_wake_events();
    return 0;
}
static long timerfd_read(file_t *f, uint8_t *buf, long n) {
    timerfd_t *t = f->priv;
    if (n < 8) return -22;
    for (;;) {
        timer_update(t);
        if (t->expirations) break;
        if (f->flags & O_NONBLOCK) return -11;
        if (signal_pending()) return -4;
        uint64_t now = mono_ns(), wait = 100;
        if (t->next && t->next > now) { uint64_t tk = (t->next - now) / 10000000ull + 1; if (tk < wait) wait = tk; }
        task_wait_event(wait);
    }
    mcopy(buf, &t->expirations, 8);
    t->expirations = 0;
    return 8;
}

/* ── signalfd ──────────────────────────────────────────────────────────── */
typedef struct { uint64_t mask; } signalfd_t;
static long signalfd(long fd, const uint64_t *mask, long size, long flags) {
    if (size != 8 || !mask) return -22;
    if (flags & ~(O_NONBLOCK | O_CLOEXEC)) return -22;
    uint64_t m = *mask & ~(SIGBIT(9) | SIGBIT(19));
    if (fd != -1) {                                           /* update an existing one */
        file_t *f = fd_get((int)fd);
        if (!f || f->kind != F_SIGNALFD) return -22;
        ((signalfd_t *)f->priv)->mask = m;
        return fd;
    }
    file_t *f = file_new(F_SIGNALFD);
    signalfd_t *s = kmalloc(sizeof *s);
    if (!f || !s) { if (f) file_put(f); if (s) kfree(s); return -12; }
    s->mask = m;
    f->priv = s; f->flags = (int)(flags & O_NONBLOCK); f->mode = 0600;
    return install(f, (flags & O_CLOEXEC) != 0);
}
static uint64_t sig_ready(signalfd_t *s) {
    thread_t *t = thread_current(); proc_t *p = proc_current();
    return ((t ? t->sig_pending : 0) | (p ? p->sig_pending : 0)) & s->mask;
}
/* struct signalfd_siginfo is 128 bytes; ssi_signo is the first field. */
static long signalfd_read(file_t *f, uint8_t *buf, long n) {
    signalfd_t *s = f->priv;
    if (n < 128) return -22;
    long done = 0;
    while (done + 128 <= n) {
        uint64_t r = sig_ready(s);
        if (!r) {
            if (done) break;
            if (f->flags & O_NONBLOCK) return -11;
            if (signal_pending()) return -4;
            task_wait_event(100);
            continue;
        }
        int sig = 1; while (!(r & SIGBIT(sig))) sig++;
        thread_t *t = thread_current(); proc_t *p = proc_current();
        if (t->sig_pending & SIGBIT(sig)) t->sig_pending &= ~SIGBIT(sig);
        else p->sig_pending &= ~SIGBIT(sig);
        uint8_t *si = buf + done;
        mzero(si, 128);
        *(uint32_t *)si = (uint32_t)sig;                      /* ssi_signo */
        *(int32_t *)(si + 8) = 0;                             /* ssi_code: SI_USER */
        done += 128;
    }
    return done;
}

/* ── epoll ─────────────────────────────────────────────────────────────── */
#define EPOLLIN      0x001
#define EPOLLOUT     0x004
#define EPOLLERR     0x008
#define EPOLLHUP     0x010
#define EPOLLRDHUP   0x2000
#define EPOLLEXCLUSIVE (1u << 28)
#define EPOLLWAKEUP  (1u << 29)
#define EPOLLONESHOT (1u << 30)
#define EPOLLET      (1u << 31)

typedef struct { int fd; file_t *f; uint32_t events; uint64_t data; uint32_t last, gen; int armed; } epitem_t;
typedef struct { epitem_t *it; int n, cap; } epoll_t;
/* struct epoll_event on AArch64: { uint32_t events; uint64_t data; } — 16 bytes, not packed. */
typedef struct { uint32_t events; uint32_t pad; uint64_t data; } epev_t;

static long epoll_create(long flags) {
    if (flags & ~O_CLOEXEC) return -22;
    file_t *f = file_new(F_EPOLL);
    epoll_t *e = kmalloc(sizeof *e);
    if (!f || !e) { if (f) file_put(f); if (e) kfree(e); return -12; }
    mzero(e, sizeof *e);
    f->priv = e; f->flags = 2; f->mode = 0600;
    return install(f, (flags & O_CLOEXEC) != 0);
}
static epitem_t *ep_find(epoll_t *e, int fd, file_t *f) {
    for (int i = 0; i < e->n; i++) if (e->it[i].fd == fd && e->it[i].f == f) return &e->it[i];
    return 0;
}
static void ep_drop(epoll_t *e, int i) { e->it[i] = e->it[--e->n]; }

static long epoll_ctl(long epfd, long op, long fd, const epev_t *ev) {
    file_t *ef = fd_get((int)epfd), *f = fd_get((int)fd);
    if (!ef || !f) return -9;
    if (ef->kind != F_EPOLL || ef == f) return -22;
    if (f->kind == F_REG || f->kind == F_DIR || f->kind == F_TEXT) return -1;   /* -EPERM, as Linux */
    epoll_t *e = ef->priv;
    epitem_t *it = ep_find(e, (int)fd, f);
    switch (op) {
    case 1:                                                   /* EPOLL_CTL_ADD */
        if (it) return -17;
        if (!ev) return -14;
        if (e->n == e->cap) {
            int nc = e->cap ? e->cap * 2 : 16;
            epitem_t *ni = kmalloc(sizeof(epitem_t) * (uint64_t)nc);
            if (!ni) return -12;
            for (int i = 0; i < e->n; i++) ni[i] = e->it[i];
            if (e->it) kfree(e->it);
            e->it = ni; e->cap = nc;
        }
        it = &e->it[e->n++];
        it->fd = (int)fd; it->f = f; it->events = ev->events; it->data = ev->data; it->last = 0; it->armed = 1; it->gen = file_event_gen(f);
        task_wake_events();
        return 0;
    case 2:                                                   /* EPOLL_CTL_DEL */
        if (!it) return -2;
        ep_drop(e, (int)(it - e->it));
        return 0;
    case 3:                                                   /* EPOLL_CTL_MOD */
        if (!it) return -2;
        if (!ev) return -14;
        it->events = ev->events; it->data = ev->data; it->last = 0; it->armed = 1; it->gen = file_event_gen(it->f);
        task_wake_events();
        return 0;
    }
    return -22;
}

uint32_t evfd_gen(file_t *f) {
    if (f->kind == F_EVENTFD) return ((eventfd_t *)f->priv)->gen;
    if (f->kind == F_TIMERFD) { timerfd_t *t = f->priv; timer_update(t); return t->gen; }
    return 0;
}
/* One pass over the interest list; fills up to `max` events. */
static int ep_scan(epoll_t *e, epev_t *out, int max, int consume) {
    int k = 0;
    for (int i = 0; i < e->n && k < max; i++) {
        epitem_t *it = &e->it[i];
        if (fd_get(it->fd) != it->f) { ep_drop(e, i); i--; continue; }   /* closed */
        if (!it->armed) continue;
        uint32_t r = (uint32_t)file_poll(it->f) & (it->events | EPOLLERR | EPOLLHUP);
        uint32_t rep = r;
        if (it->events & EPOLLET) {                            /* new bits, or a new event */
            uint32_t g = file_event_gen(it->f);
            rep = (r & ~it->last) | (g != it->gen ? r : 0);
            if (consume) it->gen = g;
        }
        if (consume) it->last = r;
        if (!rep) continue;
        if (out) { out[k].events = rep; out[k].pad = 0; out[k].data = it->data; }
        k++;
        if (consume && (it->events & EPOLLONESHOT)) it->armed = 0;
    }
    return k;
}

static long epoll_pwait(long epfd, epev_t *out, long max, long timeout_ms, const uint64_t *mask) {
    file_t *ef = fd_get((int)epfd); if (!ef) return -9;
    if (ef->kind != F_EPOLL || max <= 0) return -22;
    if (!out) return -14;
    epoll_t *e = ef->priv;
    thread_t *t = thread_current();
    uint64_t old = t->sigmask;
    if (mask) t->sigmask = *mask & ~(SIGBIT(9) | SIGBIT(19));
    uint64_t deadline = timeout_ms < 0 ? ~0ull : g_ticks + (uint64_t)(timeout_ms + 9) / 10;
    long rc;
    for (;;) {
        int k = ep_scan(e, out, (int)max, 1);
        if (k) { rc = k; break; }
        if (timeout_ms == 0 || g_ticks >= deadline) { rc = 0; break; }
        if (signal_pending()) { rc = -4; break; }
        uint64_t left = deadline - g_ticks;
        task_wait_event(left < 100 ? left : 100);
    }
    if (mask) {   /* a handler interrupted us: restore the mask after it runs */
        if (rc == -4) { t->saved_mask = old; t->has_saved_mask = 1; } else t->sigmask = old;
    }
    return rc;
}

/* ── file operations ───────────────────────────────────────────────────── */
long evfd_read(file_t *f, uint8_t *buf, long n) {
    switch (f->kind) {
    case F_EVENTFD:  return eventfd_read(f, buf, n);
    case F_TIMERFD:  return timerfd_read(f, buf, n);
    case F_SIGNALFD: return signalfd_read(f, buf, n);
    }
    return -22;
}
long evfd_write(file_t *f, const uint8_t *buf, long n) {
    if (f->kind == F_EVENTFD) return eventfd_write(f, buf, n);
    return -22;
}
int evfd_poll(file_t *f) {
    switch (f->kind) {
    case F_EVENTFD: {
        eventfd_t *e = f->priv;
        return (e->count ? POLLIN : 0) | (e->count < EFD_MAX ? POLLOUT : 0);
    }
    case F_TIMERFD: { timerfd_t *t = f->priv; timer_update(t); return t->expirations ? POLLIN : 0; }
    case F_SIGNALFD: return sig_ready(f->priv) ? POLLIN : 0;
    case F_EPOLL: return ep_scan(f->priv, 0, 1, 0) ? POLLIN : 0;
    }
    return 0;
}
void evfd_release(file_t *f) {
    if (f->kind == F_EPOLL) { epoll_t *e = f->priv; if (e && e->it) kfree(e->it); }
    if (f->priv) kfree(f->priv);
    f->priv = 0;
}

/* System calls handled here; returns -38 (ENOSYS) for anything else. */
long evfd_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    (void)a5;
    switch (nr) {
    case 19:  return eventfd_create((unsigned)a0, a1);                          /* eventfd2 */
    case 20:  return epoll_create(a0);                                         /* epoll_create1 */
    case 21:  return epoll_ctl(a0, a1, a2, (const epev_t *)a3);
    case 22:  return epoll_pwait(a0, (epev_t *)a1, a2, a3, a4 ? (const uint64_t *)a4 : 0);
    case 441: {                                                                /* epoll_pwait2 */
        long ms = -1;
        if (a3) { const int64_t *ts = (const int64_t *)a3; ms = ts[0] * 1000 + ts[1] / 1000000; }
        return epoll_pwait(a0, (epev_t *)a1, a2, ms, a4 ? (const uint64_t *)a4 : 0);
    }
    case 74:  return signalfd(a0, (const uint64_t *)a1, a2, a3);              /* signalfd4 */
    case 85:  return timerfd_create(a0, a1);
    case 86:  return timerfd_settime(a0, a1, (const int64_t *)a2, (int64_t *)a3);
    case 87:  return timerfd_gettime(a0, (int64_t *)a1);
    }
    return -38;
}
