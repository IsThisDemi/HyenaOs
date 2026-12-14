/* flock.c — POSIX record locks (fcntl F_GETLK/F_SETLK/F_SETLKW) and
 * open-file-description locks (F_OFD_*), as SQLite and friends use them.
 *
 * A lock covers a byte range of a file (its vnode) and belongs either to a
 * process (POSIX locks: released when that process closes ANY descriptor of
 * the file, or exits) or to an open file description (OFD locks: released
 * when the description is closed).  Read locks share, a write lock excludes;
 * locks of the same owner merge and split as a range map, like Linux. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

#define F_RDLCK 0
#define F_WRLCK 1
#define F_UNLCK 2
#define END_OF_FILE (~0ull)
#define NPL 1024

typedef struct { void *key; int pid; void *ofd; int type; uint64_t start, end; } plock_t;   /* [start, end) */
static plock_t g_pl[NPL];
static int g_npl;

extern void task_wait_event(uint64_t);
extern void task_wake_events(void);
extern int  signal_pending(void);

static inline uint64_t irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

static int same_owner(const plock_t *l, int pid, void *ofd) { return ofd ? l->ofd == ofd : (!l->ofd && l->pid == pid); }
static const plock_t *conflict(void *key, int pid, void *ofd, int type, uint64_t s, uint64_t e) {
    for (int i = 0; i < g_npl; i++) {
        const plock_t *l = &g_pl[i];
        if (l->key != key || same_owner(l, pid, ofd)) continue;
        if (l->end <= s || e <= l->start) continue;
        if (l->type == F_WRLCK || type == F_WRLCK) return l;
    }
    return 0;
}
static void del(int i) { g_pl[i] = g_pl[--g_npl]; }
/* Sets [s, e) of the owner's locks to `type` (F_UNLCK removes). */
static int set_range(void *key, int pid, void *ofd, int type, uint64_t s, uint64_t e) {
    for (int i = 0; i < g_npl; i++) {
        plock_t *l = &g_pl[i];
        if (l->key != key || !same_owner(l, pid, ofd) || l->end <= s || e <= l->start) continue;
        if (l->start < s && l->end > e) {                  /* split around the new range */
            if (g_npl == NPL) return -37;                  /* -ENOLCK */
            plock_t tail = *l; tail.start = e; l->end = s;
            g_pl[g_npl++] = tail;
        } else if (l->start < s) l->end = s;
        else if (l->end > e) l->start = e;
        else { del(i); i--; }
    }
    if (type == F_UNLCK) return 0;
    if (g_npl == NPL) return -37;
    g_pl[g_npl++] = (plock_t){ key, pid, ofd, type, s, e };
    return 0;
}

/* struct flock (aarch64): short type, whence; off_t start, len; pid_t pid. */
typedef struct { int16_t type, whence; int32_t pad; int64_t start, len; int32_t pid, pad2; } kflock_t;

long fcntl_lock(file_t *f, int cmd, kflock_t *fl) {
    int ofd_cmd = cmd >= 36 && cmd <= 38;
    int get = cmd == 5 || cmd == 36, wait = cmd == 7 || cmd == 38;
    if (!fl) return -14;
    if (fl->type != F_RDLCK && fl->type != F_WRLCK && fl->type != F_UNLCK) return -22;
    if (ofd_cmd && fl->pid != 0) return -22;
    if (!get && fl->type == F_RDLCK && (f->flags & 3) == 1) return -9;    /* needs read access */
    if (!get && fl->type == F_WRLCK && (f->flags & 3) == 0) return -9;    /* needs write access */
    void *key = f->kind == F_REG && f->vn ? (void *)f->vn : (void *)f;
    int64_t base = fl->whence == 0 ? 0 : fl->whence == 1 ? (int64_t)f->off : fl->whence == 2 ? (int64_t)file_size(f) : -1;
    if (base < 0) return -22;
    int64_t s = base + fl->start, e;
    if (fl->len > 0) e = s + fl->len;
    else if (fl->len < 0) { e = s; s += fl->len; }
    else e = -1;                                            /* to end of file, and beyond */
    if (s < 0) return -22;
    uint64_t us = (uint64_t)s, ue = e < 0 ? END_OF_FILE : (uint64_t)e;
    proc_t *p = proc_current();
    int pid = p ? p->pid : 0;
    void *ofd = ofd_cmd ? (void *)f : 0;
    for (;;) {
        uint64_t d = irqsave();
        const plock_t *c = fl->type == F_UNLCK ? 0 : conflict(key, pid, ofd, fl->type, us, ue);
        if (get) {
            if (c) {
                fl->type = (int16_t)c->type; fl->whence = 0; fl->start = (int64_t)c->start;
                fl->len = c->end == END_OF_FILE ? 0 : (int64_t)(c->end - c->start);
                fl->pid = c->ofd ? -1 : c->pid;
            } else fl->type = F_UNLCK;
            irqrest(d);
            return 0;
        }
        if (!c) {
            long r = set_range(key, pid, ofd, fl->type, us, ue);
            irqrest(d);
            task_wake_events();                             /* waiters re-check */
            return r;
        }
        irqrest(d);
        if (!wait) return -11;                              /* -EAGAIN */
        if (signal_pending()) return -4;
        task_wait_event(10);
    }
}

/* A process closed a descriptor of `f`: its POSIX locks on the file go. */
void plock_on_close(int pid, file_t *f) {
    void *key = f->kind == F_REG && f->vn ? (void *)f->vn : (void *)f;
    uint64_t d = irqsave(); int n = g_npl;
    for (int i = 0; i < g_npl; i++) if (g_pl[i].key == key && !g_pl[i].ofd && g_pl[i].pid == pid) { del(i); i--; }
    irqrest(d);
    if (n != g_npl) task_wake_events();
}
/* An open file description was freed: its OFD locks go. */
void plock_on_free(file_t *f) {
    uint64_t d = irqsave(); int n = g_npl;
    for (int i = 0; i < g_npl; i++) if (g_pl[i].ofd == f) { del(i); i--; }
    irqrest(d);
    if (n != g_npl) task_wake_events();
}
/* The process exited. */
void plock_release_pid(int pid) {
    uint64_t d = irqsave(); int n = g_npl;
    for (int i = 0; i < g_npl; i++) if (!g_pl[i].ofd && g_pl[i].pid == pid) { del(i); i--; }
    irqrest(d);
    if (n != g_npl) task_wake_events();
}
