/* shm.c — shared memory objects: memfd, /dev/shm and MAP_SHARED.
 *
 * A memory object is a refcounted, growable array of physical frames
 * allocated on first touch.  Files of kind F_SHM (memfd_create, files under
 * /dev/shm) read and write it; mmap(MAP_SHARED) maps the very same frames
 * into every process that maps it (a VMA_SHM region in proc.c), which is how
 * Wayland clients hand their pixels to the compositor and how shm_open and
 * shared anonymous memory work.  Each open file and each VMA holds one
 * reference; the frames are freed when the last one goes away.
 *
 * /dev/shm is a flat in-memory directory of named objects (tmpfs-like).
 *
 * System V shared memory (shmget/shmat/shmdt/shmctl, used by MIT-SHM between
 * X clients and the X server) uses the same objects: a segment table holds
 * one reference, each attachment (a VMA) another.  As on Linux, a segment
 * marked IPC_RMID stays usable — even attachable — until its last
 * attachment goes, then the table forgets it. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern uint64_t pmm_alloc_page(void);
extern void     pmm_free_page(uint64_t);
extern void dir_add(file_t *f, const char *name, int is_dir);

#define PAGE 4096ull
#define O_CREAT  0100
#define O_EXCL   0200
#define O_TRUNC  01000
#define O_ACCMODE 3

typedef struct mobj { int refs; uint64_t size, npages, cap; uint64_t *pages; int sysv; } mobj_t;

static void mzero(void *d, uint64_t n) { uint64_t *a = d; for (uint64_t i = 0; i < n / 8; i++) a[i] = 0; }
static int  seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }

static inline uint64_t irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

void *mobj_new(uint64_t size) {
    mobj_t *o = kmalloc(sizeof *o);
    if (!o) return 0;
    o->refs = 1; o->size = 0; o->npages = 0; o->cap = 0; o->pages = 0; o->sysv = 0;
    extern long mobj_resize(void *, uint64_t);
    if (size && mobj_resize(o, size)) { kfree(o); return 0; }
    return o;
}
void mobj_get(void *obj) { mobj_t *o = obj; uint64_t d = irqsave(); o->refs++; irqrest(d); }
void mobj_put(void *obj) {
    mobj_t *o = obj;
    if (!o) return;
    uint64_t d = irqsave(); int last = --o->refs == 0; irqrest(d);
    if (!last) return;
    for (uint64_t i = 0; i < o->npages; i++) if (o->pages[i]) pmm_free_page(o->pages[i]);
    if (o->pages) kfree(o->pages);
    kfree(o);
}
uint64_t mobj_size(void *obj) { return obj ? ((mobj_t *)obj)->size : 0; }

/* Length change.  Shrinking keeps frames that may still be mapped (they are
 * reclaimed with the object); growing only extends the page table. */
long mobj_resize(void *obj, uint64_t size) {
    mobj_t *o = obj;
    uint64_t np = (size + PAGE - 1) / PAGE;
    if (np > o->cap) {
        uint64_t nc = o->cap ? o->cap : 16;
        while (nc < np) nc *= 2;
        uint64_t *nt = kmalloc(nc * 8);
        if (!nt) return -12;
        for (uint64_t i = 0; i < nc; i++) nt[i] = i < o->npages ? o->pages[i] : 0;
        if (o->pages) kfree(o->pages);
        o->pages = nt; o->cap = nc;
    }
    if (np > o->npages) o->npages = np;
    if (size < o->size && size % PAGE) {                     /* zero the tail of the last page */
        uint64_t pa = o->pages[size / PAGE];
        if (pa) { uint8_t *p = P2V(pa); for (uint64_t i = size % PAGE; i < PAGE; i++) p[i] = 0; }
    }
    o->size = size;
    return 0;
}
/* Physical frame of page `idx`, allocated (zeroed) on first use. */
uint64_t mobj_page(void *obj, uint64_t idx, int alloc) {
    mobj_t *o = obj;
    if (idx >= o->npages) return 0;
    if (!o->pages[idx] && alloc) {
        uint64_t pa = pmm_alloc_page();
        if (!pa) return 0;
        mzero(P2V(pa), PAGE);
        uint64_t d = irqsave();
        if (!o->pages[idx]) { o->pages[idx] = pa; pa = 0; }
        irqrest(d);
        if (pa) pmm_free_page(pa);                            /* lost a race */
    }
    return o->pages[idx];
}

/* ── F_SHM file operations ─────────────────────────────────────────────── */
static long xfer(mobj_t *o, uint64_t off, uint8_t *buf, long n, int write) {
    long done = 0;
    while (done < n) {
        uint64_t pos = off + (uint64_t)done, pg = pos / PAGE, in = pos % PAGE;
        uint64_t k = PAGE - in; if (k > (uint64_t)(n - done)) k = (uint64_t)(n - done);
        uint64_t pa = mobj_page(o, pg, write);
        if (!pa && write) return done ? done : -12;
        uint8_t *p = pa ? (uint8_t *)P2V(pa) + in : 0;
        for (uint64_t i = 0; i < k; i++) {
            if (write) p[i] = buf[done + (long)i];
            else buf[done + (long)i] = p ? p[i] : 0;
        }
        done += (long)k;
    }
    return done;
}
long shm_read(file_t *f, uint8_t *buf, long n) {
    mobj_t *o = f->priv;
    if (f->off >= o->size) return 0;
    if ((uint64_t)n > o->size - f->off) n = (long)(o->size - f->off);
    long r = xfer(o, f->off, buf, n, 0);
    if (r > 0) f->off += (uint64_t)r;
    return r;
}
long shm_write(file_t *f, const uint8_t *buf, long n) {
    mobj_t *o = f->priv;
    if ((f->flags & O_ACCMODE) == 0) return -9;
    if (f->flags & 02000) f->off = o->size;                  /* O_APPEND */
    uint64_t end = f->off + (uint64_t)n;
    if (end > o->size && mobj_resize(o, end)) return -28;
    long r = xfer(o, f->off, (uint8_t *)buf, n, 1);
    if (r > 0) f->off += (uint64_t)r;
    return r;
}
void shm_release(file_t *f) { mobj_put(f->priv); f->priv = 0; }

static file_t *shm_file(mobj_t *o, int flags) {
    file_t *f = file_new(F_SHM);
    if (!f) return 0;
    f->priv = o; f->flags = flags; f->mode = 0100600;
    return f;
}
/* memfd_create(name, flags) */
long shm_memfd(const char *name, long flags) {
    (void)name;
    mobj_t *o = mobj_new(0);
    if (!o) return -12;
    file_t *f = shm_file(o, 2);
    if (!f) { mobj_put(o); return -12; }
    f->mode = 0100777;
    int fd = fd_install(proc_current(), f, 0, (flags & 1) != 0);    /* MFD_CLOEXEC */
    if (fd < 0) file_put(f);
    return fd;
}

/* ── /dev/shm ──────────────────────────────────────────────────────────── */
#define NSHM 128
static struct { char name[64]; mobj_t *o; uint16_t mode; } g_shm[NSHM];

static int shm_slot(const char *name) {
    for (int i = 0; i < NSHM; i++) if (g_shm[i].o && seq(g_shm[i].name, name)) return i;
    return -1;
}
/* Opens /dev/shm or /dev/shm/<name>; `name` is what follows "/dev/shm/". */
file_t *shm_open_path(const char *name, int flags, int mode, long *err) {
    if (!name[0]) {                                           /* the directory */
        if ((flags & O_ACCMODE) != 0) { *err = -21; return 0; }
        file_t *f = file_new(F_DIR);
        if (!f) { *err = -12; return 0; }
        f->mode = 041777; scopy(f->path, "/dev/shm", sizeof f->path);
        dir_add(f, ".", 1); dir_add(f, "..", 1);
        for (int i = 0; i < NSHM; i++) if (g_shm[i].o) dir_add(f, g_shm[i].name, 0);
        return f;
    }
    for (const char *p = name; *p; p++) if (*p == '/') { *err = -2; return 0; }
    int i = shm_slot(name);
    if (i >= 0 && (flags & O_CREAT) && (flags & O_EXCL)) { *err = -17; return 0; }
    if (i < 0) {
        if (!(flags & O_CREAT)) { *err = -2; return 0; }
        for (int k = 0; k < NSHM; k++) if (!g_shm[k].o) { i = k; break; }
        if (i < 0) { *err = -28; return 0; }
        g_shm[i].o = mobj_new(0);
        if (!g_shm[i].o) { *err = -12; return 0; }
        scopy(g_shm[i].name, name, sizeof g_shm[i].name);
        g_shm[i].mode = (uint16_t)(0100000 | (mode & 0777));
    }
    mobj_t *o = g_shm[i].o;
    if ((flags & O_TRUNC) && (flags & O_ACCMODE)) mobj_resize(o, 0);
    mobj_get(o);
    file_t *f = shm_file(o, flags);
    if (!f) { mobj_put(o); *err = -12; return 0; }
    f->mode = g_shm[i].mode;
    scopy(f->path, "/dev/shm/", sizeof f->path); scopy(f->path + 9, name, (int)sizeof f->path - 9);
    return f;
}
int shm_unlink_path(const char *name) {
    int i = shm_slot(name);
    if (i < 0) return -2;
    mobj_put(g_shm[i].o);                                     /* open files keep it alive */
    g_shm[i].o = 0;
    return 0;
}

/* ── System V shared memory ────────────────────────────────────────────── */
#define IPC_PRIVATE 0
#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define IPC_INFO    3
#define SHM_LOCK    11
#define SHM_UNLOCK  12
#define SHM_STAT    13
#define SHM_INFO    14
#define SHM_STAT_ANY 15
#define SHM_RDONLY  010000
#define SHM_RND     020000
#define SHM_EXEC    0100000
#define SHM_DEST    01000                     /* mode bit reported for removed segments */
#define SHMLBA      (4 * PAGE)
#define NSEG        256
#define SHM_MAXSZ   (1ull << 30)

typedef struct {
    int used, rmid; uint16_t seq;
    int32_t key;
    mobj_t *o; uint64_t size;
    uint32_t uid, gid, cuid, cgid, mode;
    int cpid, lpid;
    uint64_t atime, dtime, ctime;
} sysv_t;
static sysv_t g_seg[NSEG];
extern uint64_t clock_realtime_s(void);
extern int cred_may(const cred_t *c, uint32_t mode, uint32_t fuid, uint32_t fgid, int want);

static int seg_id(int i) { return (int)g_seg[i].seq * NSEG + i; }
static sysv_t *seg_of(long id) {
    if (id < 0) return 0;
    sysv_t *g = &g_seg[id % NSEG];
    return g->used && g->seq == (uint16_t)(id / NSEG) ? g : 0;
}
/* Removed segments whose last attachment is gone: only the table's
 * reference is left on the object. */
static void seg_reap(void) {
    for (int i = 0; i < NSEG; i++) {
        sysv_t *g = &g_seg[i];
        if (g->used && g->rmid && g->o->refs == 1) { mobj_put(g->o); g->used = 0; }
    }
}
static int seg_nattch(sysv_t *g) { return g->o->refs - 1; }
static int seg_owner(sysv_t *g) { const cred_t *c = cred_cur(); return c->euid == 0 || c->euid == g->uid || c->euid == g->cuid; }

long sysv_shmget(long key, uint64_t size, long flags) {
    seg_reap();
    const cred_t *c = cred_cur();
    if ((int32_t)key != IPC_PRIVATE) {
        for (int i = 0; i < NSEG; i++) {
            sysv_t *g = &g_seg[i];
            if (!g->used || g->rmid || g->key != (int32_t)key) continue;
            if ((flags & IPC_CREAT) && (flags & IPC_EXCL)) return -17;          /* -EEXIST */
            if (size > g->size) return -22;
            int want = ((flags & 0444) ? 4 : 0) | ((flags & 0222) ? 2 : 0);
            if (want && !cred_may(c, g->mode, g->uid, g->gid, want)) return -13;
            return seg_id(i);
        }
        if (!(flags & IPC_CREAT)) return -2;                                   /* -ENOENT */
    }
    if (!size || size > SHM_MAXSZ) return -22;
    int i = 0; while (i < NSEG && g_seg[i].used) i++;
    if (i == NSEG) return -28;                                                 /* -ENOSPC */
    mobj_t *o = mobj_new(size);
    if (!o) return -12;
    o->sysv = 1;
    sysv_t *g = &g_seg[i];
    uint16_t seq = (uint16_t)(g->seq + 1);
    mzero(g, sizeof *g);
    g->used = 1; g->seq = seq; g->key = (int32_t)key; g->o = o; g->size = size;
    g->uid = g->cuid = c->euid; g->gid = g->cgid = c->egid; g->mode = (uint32_t)(flags & 0777);
    g->cpid = proc_current() ? proc_current()->pid : 0;
    g->ctime = clock_realtime_s();
    return seg_id(i);
}
long sysv_shmat(long id, uint64_t addr, long flags) {
    extern void *user_mmap_shm_prot(uint64_t, uint64_t, int, void *, uint64_t, int);
    sysv_t *g = seg_of(id);
    if (!g) return -22;
    int ro = (flags & SHM_RDONLY) != 0;
    if (!cred_may(cred_cur(), g->mode, g->uid, g->gid, ro ? 4 : 6)) return -13;
    if (addr && (flags & SHM_RND)) addr &= ~(SHMLBA - 1);
    if (addr & (PAGE - 1)) return -22;
    int prot = (ro ? 1 : 3) | ((flags & SHM_EXEC) ? 4 : 0);
    void *p = user_mmap_shm_prot(addr, g->size, addr ? 0x10 /*MAP_FIXED*/ : 0, g->o, 0, prot);
    if (!p) return -12;
    g->lpid = proc_current() ? proc_current()->pid : 0;
    g->atime = clock_realtime_s();
    return (long)(uintptr_t)p;
}
long sysv_shmdt(uint64_t addr) {
    extern void *user_shm_object_at(uint64_t, uint64_t *);
    extern void user_munmap(void *, uint64_t);
    uint64_t len = 0;
    mobj_t *o = user_shm_object_at(addr, &len);
    if (!o || !o->sysv) return -22;
    for (int i = 0; i < NSEG; i++)
        if (g_seg[i].used && g_seg[i].o == o) { g_seg[i].dtime = clock_realtime_s(); g_seg[i].lpid = proc_current() ? proc_current()->pid : 0; }
    user_munmap((void *)(uintptr_t)addr, len);
    seg_reap();
    return 0;
}
static void put_ds(sysv_t *g, uint8_t *b) {
    mzero(b, 112);
    *(int32_t *)(b + 0) = g->key;
    *(uint32_t *)(b + 4) = g->uid; *(uint32_t *)(b + 8) = g->gid;
    *(uint32_t *)(b + 12) = g->cuid; *(uint32_t *)(b + 16) = g->cgid;
    *(uint32_t *)(b + 20) = g->mode | (g->rmid ? SHM_DEST : 0);
    *(uint16_t *)(b + 24) = g->seq;
    *(uint64_t *)(b + 48) = g->size;
    *(int64_t *)(b + 56) = (int64_t)g->atime; *(int64_t *)(b + 64) = (int64_t)g->dtime; *(int64_t *)(b + 72) = (int64_t)g->ctime;
    *(int32_t *)(b + 80) = g->cpid; *(int32_t *)(b + 84) = g->lpid;
    *(uint64_t *)(b + 88) = (uint64_t)seg_nattch(g);
}
long sysv_shmctl(long id, long cmd, uint8_t *buf) {
    seg_reap();
    cmd &= 0xFF;                                         /* IPC_64 */
    int maxi = -1; for (int i = 0; i < NSEG; i++) if (g_seg[i].used) maxi = i;
    switch (cmd) {
    case IPC_INFO: case SHM_INFO:
        if (!buf) return -14;
        mzero(buf, 72);
        if (cmd == IPC_INFO) {                           /* shminfo64: max, min, mni, seg, all */
            uint64_t *v = (uint64_t *)buf; v[0] = SHM_MAXSZ; v[1] = 1; v[2] = NSEG; v[3] = NSEG; v[4] = SHM_MAXSZ / PAGE * 4;
        } else {                                         /* shm_info: used_ids, shm_tot, shm_rss, … */
            int n = 0; uint64_t pages = 0;
            for (int i = 0; i < NSEG; i++) if (g_seg[i].used) { n++; pages += (g_seg[i].size + PAGE - 1) / PAGE; }
            *(int32_t *)buf = n; *(uint64_t *)(buf + 8) = pages; *(uint64_t *)(buf + 16) = pages;
        }
        return maxi < 0 ? 0 : maxi;
    case SHM_STAT: case SHM_STAT_ANY: {
        if (id < 0 || id >= NSEG || !g_seg[id].used) return -22;
        sysv_t *g = &g_seg[id];
        if (cmd == SHM_STAT && !cred_may(cred_cur(), g->mode, g->uid, g->gid, 4)) return -13;
        if (!buf) return -14;
        put_ds(g, buf);
        return seg_id((int)id);
    }
    }
    sysv_t *g = seg_of(id);
    if (!g) return -22;
    switch (cmd) {
    case IPC_STAT:
        if (!cred_may(cred_cur(), g->mode, g->uid, g->gid, 4)) return -13;
        if (!buf) return -14;
        put_ds(g, buf);
        return 0;
    case IPC_SET:
        if (!seg_owner(g)) return -1;
        if (!buf) return -14;
        g->uid = *(uint32_t *)(buf + 4); g->gid = *(uint32_t *)(buf + 8);
        g->mode = (g->mode & ~0777u) | (*(uint32_t *)(buf + 20) & 0777);
        g->ctime = clock_realtime_s();
        return 0;
    case IPC_RMID:
        if (!seg_owner(g)) return -1;
        g->rmid = 1; g->key = IPC_PRIVATE; g->ctime = clock_realtime_s();
        seg_reap();
        return 0;
    case SHM_LOCK: case SHM_UNLOCK:
        return 0;
    }
    return -22;
}
