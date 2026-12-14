/* inotify.c — file system event notification (inotify(7)).
 *
 * An inotify descriptor holds watches and a queue of events.  A watch names
 * an inode (ext2 inode number, so it follows a file through renames, as on
 * Linux) and a mask of events; the file-system calls report what they do
 * through fsnotify(), which queues an event for every watch on the object
 * itself and on its parent directory (then with the entry's name):
 *
 *   IN_CREATE, IN_DELETE, IN_MOVED_FROM/IN_MOVED_TO (one cookie per rename),
 *   IN_MODIFY, IN_ATTRIB, IN_OPEN, IN_ACCESS, IN_CLOSE_WRITE/IN_CLOSE_NOWRITE,
 *   IN_DELETE_SELF, IN_MOVE_SELF, IN_IGNORED, IN_Q_OVERFLOW, IN_ISDIR;
 *   flags IN_ONESHOT, IN_MASK_ADD, IN_MASK_CREATE, IN_ONLYDIR, IN_DONT_FOLLOW.
 *
 * As on Linux an event identical to the last one queued is merged into it,
 * the queue holds at most max_queued_events (then IN_Q_OVERFLOW), read()
 * returns whole events (EINVAL if the buffer cannot hold the first), and
 * FIONREAD tells how many bytes are waiting.  Limits are in
 * /proc/sys/fs/inotify. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern int   vfs2_lookup_ino(const char *);
extern int   vfs2_lookup_ino_nofollow(const char *);
extern int   vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
extern int   vfs2_ino_info(uint32_t, uint32_t *, uint32_t *);

#define IN_ACCESS        0x00000001
#define IN_MODIFY        0x00000002
#define IN_ATTRIB        0x00000004
#define IN_CLOSE_WRITE   0x00000008
#define IN_CLOSE_NOWRITE 0x00000010
#define IN_OPEN          0x00000020
#define IN_MOVED_FROM    0x00000040
#define IN_MOVED_TO      0x00000080
#define IN_CREATE        0x00000100
#define IN_DELETE        0x00000200
#define IN_DELETE_SELF   0x00000400
#define IN_MOVE_SELF     0x00000800
#define IN_ALL_EVENTS    0x00000FFF
#define IN_Q_OVERFLOW    0x00004000
#define IN_IGNORED       0x00008000
#define IN_ONLYDIR       0x01000000
#define IN_DONT_FOLLOW   0x02000000
#define IN_EXCL_UNLINK   0x04000000
#define IN_MASK_CREATE   0x10000000
#define IN_MASK_ADD      0x20000000
#define IN_ISDIR         0x40000000
#define IN_ONESHOT       0x80000000
#define CHILD_EVENTS     (IN_ACCESS | IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_CLOSE_NOWRITE | IN_OPEN | \
                          IN_MOVED_FROM | IN_MOVED_TO | IN_CREATE | IN_DELETE)

/* Limits (/proc/sys/fs/inotify), Linux's defaults on a machine this size. */
int g_inotify_max_queued = 16384, g_inotify_max_instances = 128, g_inotify_max_watches = 65536;

typedef struct { int wd; uint32_t ino; uint32_t mask; } iwatch_t;
typedef struct inotify {
    iwatch_t *w; int nw, cap, next_wd;
    uint8_t  *q; uint32_t qlen, qcap; int nev;   /* queued events, packed as read() returns them */
    uint32_t last;                                /* offset of the last event (merging)           */
    uint32_t gen; int uid;
    struct inotify *next;
} inotify_t;

static inotify_t *g_inst;            /* every open inotify instance */
volatile int g_inotify_active;       /* any watch at all: cheap test for the hooks */
static uint32_t g_cookie;

static void mcopy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static int  slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static uint64_t irq_save(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static void irq_restore(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

static void recount(void) {
    int n = 0; for (inotify_t *i = g_inst; i; i = i->next) n += i->nw;
    g_inotify_active = n > 0;
}

/* Appends one event (struct inotify_event + name padded to 16 bytes). */
static void queue(inotify_t *in, int wd, uint32_t mask, uint32_t cookie, const char *name) {
    int nl = name ? slen(name) : 0;
    uint32_t len = nl ? (uint32_t)((nl + 1 + 15) & ~15) : 0;
    uint32_t sz = 16 + len;
    if (in->nev && in->last + 16 <= in->qlen) {          /* same as the last one: merged */
        const int32_t *e = (const int32_t *)(in->q + in->last);
        if (e[0] == wd && (uint32_t)e[1] == mask && (uint32_t)e[2] == cookie && (uint32_t)e[3] == len &&
            (!len || !__builtin_memcmp(in->q + in->last + 16, name, (unsigned long)nl + 1))) return;
    }
    if (in->nev >= g_inotify_max_queued) {               /* full: one overflow event */
        const int32_t *e = (const int32_t *)(in->q + in->last);
        if (e[0] == -1 && (uint32_t)e[1] == IN_Q_OVERFLOW) return;
        wd = -1; mask = IN_Q_OVERFLOW; cookie = 0; len = 0; sz = 16; nl = 0;
    }
    if (in->qlen + sz > in->qcap) {
        uint32_t nc = in->qcap ? in->qcap * 2 : 4096;
        while (nc < in->qlen + sz) nc *= 2;
        uint8_t *nq = kmalloc(nc);
        if (!nq) return;
        if (in->q) { mcopy(nq, in->q, in->qlen); kfree(in->q); }
        in->q = nq; in->qcap = nc;
    }
    int32_t *e = (int32_t *)(in->q + in->qlen);
    e[0] = wd; e[1] = (int32_t)mask; e[2] = (int32_t)cookie; e[3] = (int32_t)len;
    uint8_t *nm = in->q + in->qlen + 16;
    for (uint32_t i = 0; i < len; i++) nm[i] = (int)i < nl ? (uint8_t)name[i] : 0;
    in->last = in->qlen; in->qlen += sz; in->nev++; in->gen++;
}
static void drop_watch(inotify_t *in, int k) {
    queue(in, in->w[k].wd, IN_IGNORED, 0, 0);
    in->w[k] = in->w[--in->nw];
}

/* The hook.  `path`: the object an operation touched (absolute); `ino`: its
 * inode when known (else it is looked up; a deleted object must pass it);
 * `mask`: one event; `cookie`: for renames; `gone`: the object no longer
 * exists (last link removed) → DELETE_SELF for watches on it. */
void fsnotify(const char *path, uint32_t ino, uint32_t mask, uint32_t cookie, int isdir, int gone) {
    if (!g_inotify_active || !path || path[0] != '/') return;
    char parent[256]; const char *name = 0;
    int n = slen(path); if (n >= 256) return;
    while (n > 1 && path[n - 1] == '/') n--;
    int s = n; while (s > 0 && path[s - 1] != '/') s--;
    if (s <= 1) { parent[0] = '/'; parent[1] = 0; } else { mcopy(parent, path, (uint64_t)s - 1); parent[s - 1] = 0; }
    char nm[256]; int k = 0; for (int i = s; i < n && k < 255; i++) nm[k++] = path[i]; nm[k] = 0;
    name = nm;
    uint32_t pino = (uint32_t)vfs2_lookup_ino(parent);
    if (!ino && !gone) ino = (uint32_t)vfs2_lookup_ino_nofollow(path);
    uint64_t d = irq_save();
    for (inotify_t *in = g_inst; in; in = in->next) {
        for (int i = 0; i < in->nw; i++) {
            iwatch_t *w = &in->w[i];
            int fired = 0;
            if (pino && w->ino == pino && path[1] && (w->mask & mask & CHILD_EVENTS)) {   /* an entry of a watched dir */
                queue(in, w->wd, mask | (isdir ? IN_ISDIR : 0), mask & (IN_MOVED_FROM | IN_MOVED_TO) ? cookie : 0, name);
                fired = 1;
            }
            if (ino && w->ino == ino && w->ino != pino) {                                 /* the watched object itself */
                uint32_t self = mask == IN_MOVED_FROM ? IN_MOVE_SELF : (mask == IN_MOVED_TO || mask == IN_CREATE) ? 0 :
                                mask == IN_DELETE ? (gone ? IN_DELETE_SELF : IN_ATTRIB) : mask;   /* a link less: ATTRIB */
                if (self && (w->mask & self)) {
                    queue(in, w->wd, self | (isdir && !(self & (IN_DELETE_SELF | IN_MOVE_SELF)) ? IN_ISDIR : 0), 0, 0);
                    fired = 1;
                }
                if (gone) { drop_watch(in, i); i--; continue; }                         /* IN_IGNORED */
            }
            if (fired && (w->mask & IN_ONESHOT)) { drop_watch(in, i); i--; }
        }
    }
    recount();
    irq_restore(d);
    task_wake_events();
}
uint32_t fsnotify_cookie(void) { return ++g_cookie ? g_cookie : ++g_cookie; }

/* ── the descriptor ────────────────────────────────────────────────────── */
long inotify_init1(long flags) {
    if (flags & ~(04000 | 02000000)) return -22;
    int count = 0; int uid = (int)proc_current()->cred.uid;
    for (inotify_t *i = g_inst; i; i = i->next) if (i->uid == uid) count++;
    if (count >= g_inotify_max_instances) return -24;     /* -EMFILE */
    inotify_t *in = kmalloc(sizeof *in);
    file_t *f = file_new(F_INOTIFY);
    if (!in || !f) { if (in) kfree(in); if (f) file_put(f); return -12; }
    for (uint64_t i = 0; i < sizeof *in; i++) ((uint8_t *)in)[i] = 0;
    in->next_wd = 1; in->uid = uid;
    uint64_t d = irq_save(); in->next = g_inst; g_inst = in; irq_restore(d);
    f->priv = in; f->flags = (int)(flags & 04000); f->mode = 0600;
    int fd = fd_install(proc_current(), f, 0, (flags & 02000000) != 0);
    if (fd < 0) file_put(f);
    return fd;
}
static inotify_t *ifd(long fd) { file_t *f = fd_get((int)fd); return f && f->kind == F_INOTIFY ? f->priv : 0; }

long inotify_add_watch(long fd, const char *abs, uint32_t mask) {
    inotify_t *in = ifd(fd); if (!in) return fd_get((int)fd) ? -22 : -9;
    if (!(mask & IN_ALL_EVENTS)) return -22;
    if ((mask & IN_MASK_ADD) && (mask & IN_MASK_CREATE)) return -22;
    uint16_t m; if (!vfs2_stat_full(abs, &m, 0, 0, 0)) {
        if (!(abs[0] == '/' && abs[1] == 'p' && abs[2] == 'r' && abs[3] == 'o' && abs[4] == 'c')) return -2;
        m = 0040555;
    }
    extern long cred_path_search(const char *);
    long se = cred_path_search(abs); if (se) return se;
    if ((mask & IN_ONLYDIR) && (m & 0170000) != 0040000) return -20;
    uint32_t ino = (uint32_t)((mask & IN_DONT_FOLLOW) ? vfs2_lookup_ino_nofollow(abs) : vfs2_lookup_ino(abs));
    uint64_t d = irq_save();
    for (int i = 0; i < in->nw; i++)
        if (ino && in->w[i].ino == ino) {
            if (mask & IN_MASK_CREATE) { irq_restore(d); return -17; }
            in->w[i].mask = (mask & IN_MASK_ADD) ? in->w[i].mask | mask : mask;
            int wd = in->w[i].wd; irq_restore(d); return wd;
        }
    int total = 0; for (inotify_t *i = g_inst; i; i = i->next) if (i->uid == in->uid) total += i->nw;
    if (total >= g_inotify_max_watches) { irq_restore(d); return -28; }   /* -ENOSPC */
    if (in->nw == in->cap) {
        int nc = in->cap ? in->cap * 2 : 16;
        iwatch_t *nw = kmalloc(sizeof(iwatch_t) * (uint64_t)nc);
        if (!nw) { irq_restore(d); return -12; }
        if (in->w) { mcopy(nw, in->w, sizeof(iwatch_t) * (uint64_t)in->nw); kfree(in->w); }
        in->w = nw; in->cap = nc;
    }
    int wd = in->next_wd++;
    in->w[in->nw].wd = wd; in->w[in->nw].ino = ino; in->w[in->nw].mask = mask & ~(IN_MASK_ADD | IN_MASK_CREATE);
    in->nw++;
    recount();
    irq_restore(d);
    return wd;
}
long inotify_rm_watch(long fd, long wd) {
    inotify_t *in = ifd(fd); if (!in) return fd_get((int)fd) ? -22 : -9;
    uint64_t d = irq_save();
    for (int i = 0; i < in->nw; i++)
        if (in->w[i].wd == wd) { drop_watch(in, i); recount(); irq_restore(d); task_wake_events(); return 0; }
    irq_restore(d);
    return -22;
}
long inotify_read(file_t *f, uint8_t *buf, long n) {
    inotify_t *in = f->priv;
    for (;;) {
        if (in->qlen) break;
        if (f->flags & 04000) return -11;
        if (signal_pending()) return -4;
        task_wait_event(100);
    }
    uint64_t d = irq_save();
    uint32_t take = 0; int events = 0;
    while (take < in->qlen) {
        uint32_t sz = 16 + (uint32_t)((const int32_t *)(in->q + take))[3];
        if (take + sz > (uint64_t)n) break;
        take += sz; events++;
    }
    if (!take) { irq_restore(d); return -22; }            /* the buffer cannot hold the first event */
    uint8_t *tmp = kmalloc(take);
    if (!tmp) { irq_restore(d); return -12; }
    mcopy(tmp, in->q, take);
    for (uint32_t i = take; i < in->qlen; i++) in->q[i - take] = in->q[i];
    in->qlen -= take; in->nev -= events;
    in->last = 0;
    if (in->nev) { uint32_t o = 0; while (o < in->qlen) { uint32_t sz = 16 + (uint32_t)((const int32_t *)(in->q + o))[3]; if (o + sz >= in->qlen) break; o += sz; } in->last = o; }
    irq_restore(d);
    mcopy(buf, tmp, take);                                 /* may fault: outside the critical section */
    kfree(tmp);
    return take;
}
int inotify_poll(file_t *f) { inotify_t *in = f->priv; return in && in->qlen ? POLLIN : 0; }
uint32_t inotify_gen(file_t *f) { inotify_t *in = f->priv; return in ? in->gen : 0; }
long inotify_ioctl(file_t *f, unsigned long req, void *arg) {
    inotify_t *in = f->priv;
    if ((req & 0xFFFF) == 0x541B) { if (!arg) return -14; *(int *)arg = (int)in->qlen; return 0; }   /* FIONREAD */
    return -25;
}
void inotify_release(file_t *f) {
    inotify_t *in = f->priv; if (!in) return;
    uint64_t d = irq_save();
    for (inotify_t **pp = &g_inst; *pp; pp = &(*pp)->next) if (*pp == in) { *pp = in->next; break; }
    recount();
    irq_restore(d);
    if (in->w) kfree(in->w);
    if (in->q) kfree(in->q);
    kfree(in);
    f->priv = 0;
}
