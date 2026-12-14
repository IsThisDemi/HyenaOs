/* pty.c — pseudo-terminals: /dev/ptmx and /dev/pts/N.
 *
 * A pty is a tty (tty.c: line discipline, termios, job control) whose
 * "terminal" is a program instead of a window: the master side (F_PTM,
 * opened through /dev/ptmx) receives what the slave writes and feeds the
 * slave's input.  Terminal emulators (foot, xterm, tmux), ssh, script and
 * expect all rely on it.
 *
 * Linux semantics kept here: unlockpt (TIOCSPTLCK), ptsname (TIOCGPTN),
 * TIOCGPTPEER; closing the master hangs the slave up (SIGHUP, EOF); once
 * every slave descriptor is closed, master reads return EIO. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
struct tty *tty_create(void (*out)(void *, const char *, int), void *ctx, int cols, int rows);
void tty_free(struct tty *t);
void tty_hangup(struct tty *t);
int  tty_pts(struct tty *t);
struct tty *tty_lookup(int n);
void tty_input_byte(struct tty *t, char c);
long tty_ioctl(struct tty *t, unsigned long req, void *arg);
void tty_set_fg(struct tty *t, int pgid);
void *tty_get_pty(struct tty *t);
void  tty_set_pty(struct tty *t, void *p);

#define PBUF   65536
#define O_NONBLOCK 04000
#define O_NOCTTY   0400

typedef struct pty {
    struct tty *tty;
    uint8_t *buf; uint32_t head, tail, count;   /* slave output, read by the master */
    int master_open, slave_refs, locked, slave_seen;
    int in_master_write;                        /* echo while the master writes */
    uint32_t gen;                               /* output and hangups (epoll ET) */
} pty_t;

static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static void pts_path(int n, char *out) {
    char t[16]; int k = 0; do { t[k++] = (char)('0' + n % 10); n /= 10; } while (n);
    scopy(out, "/dev/pts/", 16); int o = 9; while (k) out[o++] = t[--k]; out[o] = 0;
}

/* Slave output → master ring.  Slave writers wait for room; echo produced
 * while the master itself writes is dropped when the ring is full (the
 * master is busy writing, not reading: waiting would deadlock). */
static void ptm_out(void *ctx, const char *s, int n) {
    pty_t *p = ctx;
    for (int i = 0; i < n; ) {
        if (!p->master_open) return;
        if (p->count == PBUF) {
            if (p->in_master_write || signal_pending()) return;
            task_wait_event(10);
            continue;
        }
        while (i < n && p->count < PBUF) { p->buf[p->head] = (uint8_t)s[i++]; p->head = (p->head + 1) % PBUF; p->count++; }
        p->gen++;
        task_wake_events();
    }
}

static void pty_maybe_free(pty_t *p) {
    if (p->master_open || p->slave_refs > 0) return;
    tty_free(p->tty);
    kfree(p->buf); kfree(p);
}

/* ── master ────────────────────────────────────────────────────────────── */
file_t *pty_open_master(int flags, long *err) {
    pty_t *p = kmalloc(sizeof *p);
    if (!p) { *err = -12; return 0; }
    for (uint64_t i = 0; i < sizeof *p; i++) ((uint8_t *)p)[i] = 0;
    p->buf = kmalloc(PBUF);
    p->tty = p->buf ? tty_create(ptm_out, p, 80, 24) : 0;
    if (!p->tty || tty_pts(p->tty) < 0) {
        if (p->tty) tty_free(p->tty);
        if (p->buf) kfree(p->buf);
        kfree(p); *err = -28; return 0;                   /* -ENOSPC: no pts left */
    }
    p->master_open = 1; p->locked = 1;
    tty_set_pty(p->tty, p);
    file_t *f = file_new(F_PTM);
    if (!f) { p->master_open = 0; pty_maybe_free(p); *err = -12; return 0; }
    f->priv = p; f->flags = flags; f->mode = 020666;
    scopy(f->path, "/dev/ptmx", sizeof f->path);
    return f;
}
long ptm_read(file_t *f, uint8_t *buf, long n) {
    pty_t *p = f->priv;
    while (!p->count) {
        if (p->slave_seen && p->slave_refs == 0) return -5;  /* -EIO: slave side hung up */
        if (f->flags & O_NONBLOCK) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    long k = 0;
    while (k < n && p->count) { buf[k++] = p->buf[p->tail]; p->tail = (p->tail + 1) % PBUF; p->count--; }
    task_wake_events();
    return k;
}
long ptm_write(file_t *f, const uint8_t *buf, long n) {
    pty_t *p = f->priv;
    p->in_master_write = 1;
    for (long i = 0; i < n; i++) tty_input_byte(p->tty, (char)buf[i]);
    p->in_master_write = 0;
    return n;
}
int ptm_poll(file_t *f) {
    pty_t *p = f->priv;
    int r = POLLOUT;
    if (p->count) r |= POLLIN;
    if (p->slave_seen && p->slave_refs == 0) r |= POLLIN | POLLHUP;
    return r;
}
void ptm_release(file_t *f) {
    pty_t *p = f->priv;
    if (!p) return;
    p->master_open = 0;
    tty_hangup(p->tty);
    pty_maybe_free(p);
}
#define TIOCGPTN    0x80045430u
#define TIOCSPTLCK  0x40045431u
#define TIOCGPTPEER 0x5441u
long pty_open_slave_fd(pty_t *p, int flags);
long ptm_ioctl(file_t *f, unsigned long req, void *arg) {
    pty_t *p = f->priv;
    switch (req & 0xFFFFFFFFu) {
    case TIOCGPTN:   if (!arg) return -14; *(int *)arg = tty_pts(p->tty); return 0;
    case TIOCSPTLCK: if (!arg) return -14; p->locked = *(int *)arg != 0; return 0;
    case TIOCGPTPEER: return pty_open_slave_fd(p, (int)(uintptr_t)arg);
    case 0x541B: if (!arg) return -14; *(int *)arg = (int)p->count; return 0;   /* FIONREAD */
    }
    return tty_ioctl(p->tty, req, arg);                 /* termios, window size, … */
}

/* ── slave ─────────────────────────────────────────────────────────────── */
static pty_t *pty_of_tty(struct tty *t) { return tty_get_pty(t); }
/* Opens /dev/pts/N (any tty: terminal windows have numbers too). */
file_t *pts_open(int n, int flags, long *err) {
    struct tty *t = tty_lookup(n);
    if (!t) { *err = -2; return 0; }
    pty_t *p = pty_of_tty(t);
    if (p && p->locked) { *err = -5; return 0; }          /* not yet unlockpt()-ed */
    file_t *f = file_new(F_TTY);
    if (!f) { *err = -12; return 0; }
    f->tty = t; f->flags = flags; f->mode = 020620; f->priv = p;
    pts_path(n, f->path);
    if (p) { p->slave_refs++; p->slave_seen = 1; }
    proc_t *me = proc_current();                         /* a session leader acquires it */
    if (me && !me->tty && me->sid == me->pid && !(flags & O_NOCTTY)) { me->tty = t; tty_set_fg(t, me->pgid); }
    return f;
}
long pty_open_slave_fd(pty_t *p, int flags) {
    long err = 0;
    int locked = p->locked; p->locked = 0;
    file_t *f = pts_open(tty_pts(p->tty), flags | 2, &err);
    p->locked = locked;
    if (!f) return err;
    int fd = fd_install(proc_current(), f, 0, (flags & 02000000) != 0);
    if (fd < 0) file_put(f);
    return fd;
}
/* Last reference to a slave file object went away. */
void pts_release(file_t *f) {
    pty_t *p = f->priv;
    if (!p) return;
    f->priv = 0;
    if (--p->slave_refs == 0) { p->gen++; task_wake_events(); }        /* master sees EIO/HUP */
    pty_maybe_free(p);
}

/* Event counter of the master side, for edge-triggered epoll. */
uint32_t pty_gen(file_t *f) { pty_t *p = f->priv; return p ? p->gen : 0; }
