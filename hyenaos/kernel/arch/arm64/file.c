/* file.c — the unified file layer of the ARM64 kernel.
 *
 * Every open object is a reference-counted file_t; descriptor tables (one per
 * process) point to them, so dup()/fork() share offsets exactly like Linux.
 * Kinds: regular files and directories (VFS: ext2/FAT32), pipes, the
 * controlling tty, the kernel console, /dev/{null,zero,urandom}, TCP/UDP
 * sockets on the native TCP/IP stack, and /dev/wm (display server).
 *
 * Regular files are read into memory at open and written back on the last
 * close when modified (a shared page cache is docs/PLAN.md 1.6). */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern void  task_sleep_ticks(uint64_t);
extern volatile uint64_t g_ticks;
extern int  vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
extern int  vfs2_read(const char *, uint8_t *, uint32_t *, uint32_t, uint32_t);
extern int  vfs2_write(const char *, const uint8_t *, uint32_t, uint32_t, uint32_t);
typedef void (*vfs2_dirent_cb)(const char *, int, uint32_t, uint16_t, uint16_t, uint16_t);
extern int  vfs2_readdir(const char *, vfs2_dirent_cb, uint32_t, uint32_t);
extern void vga_putchar(char);
extern long tty_read(struct tty *, uint8_t *, long, int);
extern long tty_write(struct tty *, const uint8_t *, long);

/* net */
extern int  net_tcp_open(uint32_t ip, uint16_t port);
extern int  net_tcp_write(int c, const uint8_t *d, uint32_t len);
extern int  net_tcp_read(int c, uint8_t *b, uint32_t maxlen, uint32_t timeout_ticks);
extern void net_tcp_shut(int c);
extern int  net_tcp_status(int c);
extern int  net_udp_sendto(uint32_t dst, uint16_t dport, const uint8_t *d, uint32_t len);
extern int  net_udp_recv(uint8_t *buf, uint32_t maxlen, uint32_t *src, uint16_t *sport, uint32_t timeout_ticks);
extern uint32_t g_net_dns;
#define TCP_SYN_SENT 1
#define TCP_ESTABLISHED 2
/* display server */
extern int      wm_client_read_events(int id, uint8_t *out, int max);
extern void     wm_client_destroy(int id);
extern uint64_t wm_client_phys(int id);
extern void     proc_unmap_phys(uint64_t);

#define O_ACCMODE   3
#define O_WRONLY    1
#define O_RDWR      2
#define O_CREAT     0100
#define O_EXCL      0200
#define O_TRUNC     01000
#define O_APPEND    02000
#define O_NONBLOCK  04000
#define O_DIRECTORY 040000          /* arm64 value */

extern void *memcpy(void *, const void *, unsigned long);
extern void *memset(void *, int, unsigned long);
static void bzero(void *p, uint64_t n) { memset(p, 0, n); }
static int  slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static int  seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }

/* ── Paths ─────────────────────────────────────────────────────────────── */
/* Absolute, normalized path ("." and ".." resolved, no duplicate slashes). */
int path_resolve_raw(const char *cwd, const char *in, char *out, int outsz);
/* An absolute, normalized path for `in` relative to `cwd`.  Inside a chroot
 * the caller's root is prepended and ".." stops at it. */
int path_resolve(const char *cwd, const char *in, char *out, int outsz) {
    proc_t *p = proc_current();
    if (!p || !p->root[0]) return path_resolve_raw(cwd, in, out, outsz);
    int rl = 0; while (p->root[rl]) rl++;
    const char *vc = "/";                               /* cwd as seen inside the root */
    int inside = 1; for (int i = 0; i < rl; i++) if (cwd[i] != p->root[i]) { inside = 0; break; }
    if (inside && (cwd[rl] == '/' || !cwd[rl])) vc = cwd[rl] ? cwd + rl : "/";
    char v[256];
    if (!path_resolve_raw(vc, in, v, sizeof v)) return 0;
    int vl = 0; while (v[vl]) vl++;
    if (rl + vl + 1 > outsz) return 0;
    int o = 0;
    for (int i = 0; i < rl; i++) out[o++] = p->root[i];
    if (v[1]) for (int i = 0; v[i] && o < outsz - 1; i++) out[o++] = v[i];
    out[o] = 0;
    return 1;
}
int is_directory(const char *abs) {
    extern int procfs_stat(const char *, uint16_t *);
    uint16_t m = 0;
    if ((abs[0] == '/' && abs[1] == 'p' && abs[2] == 'r' && abs[3] == 'o' && abs[4] == 'c' && (abs[5] == '/' || !abs[5])) ||
        (abs[0] == '/' && abs[1] == 's' && abs[2] == 'y' && abs[3] == 's' && (abs[4] == '/' || !abs[4])))
        return procfs_stat(abs, &m) && (m & 0170000) == 0040000;
    return vfs2_stat_full(abs, &m, 0, 0, 0) && (m & 0170000) == 0040000;
}
int path_resolve_raw(const char *cwd, const char *in, char *out, int outsz) {
    char tmp[512]; int n = 0;
    if (in[0] != '/') { for (int i = 0; cwd[i] && n < 500; i++) tmp[n++] = cwd[i]; if (n < 500) tmp[n++] = '/'; }
    for (int i = 0; in[i] && n < 510; i++) tmp[n++] = in[i];
    tmp[n] = 0;
    int o = 0; out[o++] = '/';
    const char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *c = p; int cl = 0;
        while (c[cl] && c[cl] != '/') cl++;
        if (cl == 1 && c[0] == '.') { p += cl; continue; }
        if (cl == 2 && c[0] == '.' && c[1] == '.') {
            if (o > 1) { o--; while (o > 1 && out[o - 1] != '/') o--; }
            p += cl; continue;
        }
        if (o > 1) { if (o >= outsz - 1) return 0; out[o++] = '/'; }
        for (int i = 0; i < cl; i++) { if (o >= outsz - 1) return 0; out[o++] = c[i]; }
        p += cl;
    }
    if (o > 1 && out[o - 1] == '/') o--;
    out[o] = 0;
    return 1;
}

/* ── File objects ──────────────────────────────────────────────────────── */
file_t *file_new(int kind) {
    file_t *f = kmalloc(sizeof(file_t));
    if (!f) return 0;
    bzero(f, sizeof *f);
    f->refs = 1; f->kind = kind; f->conn = -1; f->wm = -1;
    return f;
}
file_t *file_get(file_t *f) { if (f) f->refs++; return f; }

/* ── vnodes: the page cache of regular files ─────────────────────────────
 * One vnode per file (per ext2 inode, so hard links and symlinked names
 * share it), used by every open of it: a write is visible to every reader at
 * once, and is written back to the disk on the last close or on fsync/sync.
 * Contents live in 4 KB frames loaded on first use with read-ahead (a miss
 * reads up to RA_PAGES pages, in as few disk requests as the layout allows).
 * After the last close a clean vnode stays cached, least recently used first
 * out, so programs and libraries start from memory; the cache gives memory
 * back when the system runs low (pmm_reclaim).  ext2 tells us when an inode
 * is freed or rewritten behind our back (ext2_hook_*).  Files on FAT32 have
 * no inode numbers: they are read whole at open and not kept after close. */
static vnode_t *g_vnodes;
static uint64_t g_vn_resident, g_vn_clock;           /* frames held; LRU clock */
static inline uint64_t vn_irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void vn_irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }
extern void *pmm_alloc_frames(uint32_t n);
extern void  pmm_free_frames(void *va, uint32_t n);
extern uint64_t pmm_free_count(void);
typedef void (*fill_cb_t)(void *ctx, uint32_t off, uint8_t *dst, uint32_t n);
extern int   vfs2_lookup_ino(const char *);
extern int   vfs2_ino_info(uint32_t, uint32_t *, uint32_t *);
extern int   vfs2_ino_read_pages(uint32_t, uint32_t, uint32_t, uint8_t **, uint32_t);
extern int   vfs2_ino_write(uint32_t, uint32_t, fill_cb_t, void *);
extern int   vfs2_read(const char *, uint8_t *, uint32_t *, uint32_t, uint32_t);
#define VPAGE 4096ull
#define VMAX  0xFFFFFFFFull                           /* ext2 sizes are 32-bit here */
#define RA_PAGES 32                                   /* read-ahead: 128 KB */
#define VN_CACHED_MAX 4096                            /* closed files kept at most */

static vnode_t *vnode_find_ino(uint32_t ino) {
    for (vnode_t *v = g_vnodes; v; v = v->next) if (!v->deleted && v->ino == ino) return v;
    return 0;
}
static vnode_t *vnode_find_path(const char *path) {
    for (vnode_t *v = g_vnodes; v; v = v->next) if (!v->deleted && !v->ino && seq(v->path, path)) return v;
    return 0;
}
static vnode_t *vnode_lookup(const char *path) {
    int ino = vfs2_lookup_ino(path);
    return ino > 0 ? vnode_find_ino((uint32_t)ino) : vnode_find_path(path);
}
static void vnode_drop_pages(vnode_t *v, uint64_t from) {
    if (v->mapped) {                                   /* processes map these frames: zero, keep */
        for (uint64_t i = from; i < v->npages; i++) if (v->pages[i]) bzero(v->pages[i], VPAGE);
        return;
    }
    for (uint64_t i = from; i < v->npages; i++)
        if (v->pages[i]) { pmm_free_frames(v->pages[i], 1); v->pages[i] = 0; g_vn_resident--; }
}
static void vnode_unreserve(vnode_t *v);
static void vnode_destroy(vnode_t *v) {               /* refs == 0 */
    vnode_unreserve(v);
    uint64_t d = vn_irqsave();
    for (vnode_t **pp = &g_vnodes; *pp; pp = &(*pp)->next) if (*pp == v) { *pp = v->next; break; }
    vn_irqrest(d);
    vnode_drop_pages(v, 0);
    if (v->pages) kfree(v->pages);
    kfree(v);
}
/* Frees closed files' pages, least recently used first, until at most
 * `keep_pages` frames and `keep_files` closed files remain cached. */
static void vnode_shrink(uint64_t keep_pages, int keep_files) {
    for (;;) {
        vnode_t *old = 0; int closed = 0;
        for (vnode_t *v = g_vnodes; v; v = v->next)
            if (!v->refs) { closed++; if (!old || v->lru < old->lru) old = v; }
        if (!old || (g_vn_resident <= keep_pages && closed <= keep_files)) return;
        vnode_destroy(old);
    }
}
/* pmm: an allocation failed; give back up to `want` frames. */
uint64_t pmm_reclaim(uint64_t want) {
    uint64_t before = g_vn_resident;
    vnode_shrink(g_vn_resident > want ? g_vn_resident - want : 0, VN_CACHED_MAX);
    return before - g_vn_resident;
}
static uint64_t vn_cache_cap(void) {                  /* a quarter of free memory */
    static uint64_t cap;
    if (!cap) { cap = pmm_free_count() / 4; if (cap < 4096) cap = 4096; }
    return cap;
}
static int vn_grow(vnode_t *v, uint64_t n) {          /* page table covers [0, n) */
    if (n <= v->npages) return 1;
    uint64_t nn = v->npages ? v->npages : 16;
    while (nn < n) nn *= 2;
    uint8_t **np = kmalloc(nn * sizeof *np);
    if (!np) return 0;
    uint64_t d = vn_irqsave();
    for (uint64_t k = 0; k < nn; k++) np[k] = k < v->npages ? v->pages[k] : 0;
    uint8_t **old = v->pages;
    v->pages = np; v->npages = nn;
    vn_irqrest(d);
    if (old) kfree(old);
    return 1;
}
static uint8_t *vn_frame(void) {
    uint8_t *pg = pmm_alloc_frames(1);
    if (!pg && pmm_reclaim(RA_PAGES)) pg = pmm_alloc_frames(1);
    if (pg) bzero(pg, VPAGE);
    return pg;
}
/* Installs `pg` as page i unless another task got there first. */
static uint8_t *vn_install(vnode_t *v, uint64_t i, uint8_t *pg) {
    uint64_t d = vn_irqsave();
    uint8_t *cur = v->pages[i];
    if (!cur) { v->pages[i] = pg; g_vn_resident++; }
    vn_irqrest(d);
    if (cur) { pmm_free_frames(pg, 1); return cur; }
    return pg;
}
/* Page `i`: loaded from disk (or zero) on first use; NULL only when `alloc`
 * is 0 and the page is a hole beyond what the disk holds. */
static uint8_t *vn_page(vnode_t *v, uint64_t i, int alloc) {
    if (i < v->npages && v->pages[i]) return v->pages[i];
    uint64_t off = i * VPAGE;
    if (!alloc && off >= v->backed) return 0;          /* a hole: reads as zeros */
    if (off >= v->backed || !v->ino) {
        if (!vn_grow(v, i + 1)) return 0;
        uint8_t *pg = vn_frame();
        return pg ? vn_install(v, i, pg) : 0;
    }
    /* A miss on the disk copy: read it and the pages after it. */
    uint64_t n = 1;
    while (n < RA_PAGES && (i + n) * VPAGE < v->backed && !(i + n < v->npages && v->pages[i + n])) n++;
    if (!vn_grow(v, i + n)) return 0;
    uint8_t *tmp[RA_PAGES];
    for (uint64_t k = 0; k < n; k++)
        if (!(tmp[k] = vn_frame())) { while (k--) pmm_free_frames(tmp[k], 1); return 0; }
    uint64_t len = v->backed - off; if (len > n * VPAGE) len = n * VPAGE;
    vfs2_ino_read_pages(v->ino, (uint32_t)off, (uint32_t)len, tmp, (uint32_t)VPAGE);
    uint8_t *first = vn_install(v, i, tmp[0]);
    for (uint64_t k = 1; k < n; k++) vn_install(v, i + k, tmp[k]);
    return first;
}
static void vnode_load_all(vnode_t *v) {               /* before the disk copy changes */
    for (uint64_t i = 0; i * VPAGE < v->backed; i++) vn_page(v, i, 1);
    v->backed = 0;
}
long vnode_read(vnode_t *v, uint64_t off, uint8_t *buf, uint64_t n) {
    if (off >= v->size) return 0;
    if (n > v->size - off) n = v->size - off;
    uint64_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, in = pos % VPAGE, k = VPAGE - in;
        if (k > n - done) k = n - done;
        uint8_t *pg = vn_page(v, pos / VPAGE, 0);
        if (pg) memcpy(buf + done, pg + in, k);
        else bzero(buf + done, k);
        done += k;
    }
    return (long)n;
}
/* ── space reservation ──────────────────────────────────────────────────
 * Writes land in the page cache and reach the disk later, so the blocks a
 * file grows into are reserved when it grows: a full disk fails the write()
 * (ENOSPC) instead of losing the data at write-back.  Write-back rewrites the
 * whole file (its old blocks are freed first), so a file needs, beyond what
 * it holds, its data blocks plus indirect tables for its new size.  Only root
 * may use ext2's reserved blocks. */
static uint64_t g_resv_total;
static void vlog(const char *s) { extern void klog_putc(uint32_t); while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static uint32_t blocks_for(uint64_t size) {
    extern uint32_t ext2_blksize(void);
    uint32_t bs = ext2_blksize(), ppb = bs / 4;
    uint32_t d = (uint32_t)((size + bs - 1) / bs), n = d;
    if (d > 12) n += 1;                                 /* single indirect table */
    if (d > 12 + ppb) n += 1 + (d - 12 - ppb + ppb - 1) / ppb;   /* double: top + middles */
    return n;
}
static long vnode_reserve(vnode_t *v, uint64_t new_size) {
    if (!v->ino) return 0;                              /* FAT32: written whole, by name */
    uint32_t need = blocks_for(new_size);
    uint32_t want = need > v->disk_blocks ? need - v->disk_blocks : 0;
    if (want > v->resv) {
        extern uint32_t ext2_free_blocks(void), ext2_reserved_blocks(void);
        uint64_t free = ext2_free_blocks(), keep = cred_cur()->euid ? ext2_reserved_blocks() : 0;
        uint64_t avail = free > keep + g_resv_total ? free - keep - g_resv_total : 0;
        if (want - v->resv > avail) return -28;         /* -ENOSPC */
    }
    g_resv_total = g_resv_total - v->resv + want;
    v->resv = want;
    return 0;
}
static void vnode_unreserve(vnode_t *v) { g_resv_total -= v->resv; v->resv = 0; }

static long vnode_write(vnode_t *v, uint64_t off, const uint8_t *buf, uint64_t n) {
    if (off + n > VMAX) return -27;                    /* -EFBIG */
    if (off + n > v->size) { long e = vnode_reserve(v, off + n); if (e) return e; }
    uint64_t done = 0;
    while (done < n) {
        uint64_t pos = off + done, in = pos % VPAGE, k = VPAGE - in;
        if (k > n - done) k = n - done;
        uint8_t *pg = vn_page(v, pos / VPAGE, 1);
        if (!pg) return done ? (long)done : -28;       /* -ENOSPC: out of memory */
        memcpy(pg + in, buf + done, k);
        done += k;
    }
    if (off + n > v->size) v->size = off + n;
    extern uint64_t clock_realtime_s(void);
    v->dirty = 1; v->mtime = (uint32_t)clock_realtime_s(); v->mtime_fixed = 0;
    return (long)n;
}
static long vnode_truncate(vnode_t *v, uint64_t len) {
    if (len > VMAX) return -27;
    { long e = vnode_reserve(v, len); if (e) return e; }
    if (len < v->size) {
        if (len % VPAGE) {                             /* clear the tail of the last page */
            uint8_t *pg = vn_page(v, len / VPAGE, 1);
            if (pg) bzero(pg + len % VPAGE, VPAGE - len % VPAGE);
        }
        vnode_drop_pages(v, (len + VPAGE - 1) / VPAGE);
        if (v->backed > len) v->backed = len;
    }
    v->size = len; v->dirty = 1;
    return 0;
}
static void vn_fill(void *ctx, uint32_t off, uint8_t *dst, uint32_t n) { vnode_read(ctx, off, dst, n); }
static void vnode_writeback(vnode_t *v) {
    if (!v->dirty || v->deleted) return;
    vnode_load_all(v);                                 /* the write replaces the disk blocks */
    if (v->ino) {
        extern uint32_t vfs2_ino_nblocks(uint32_t);
        int ok = vfs2_ino_write(v->ino, (uint32_t)v->size, vn_fill, v) == 1;
        v->disk_blocks = vfs2_ino_nblocks(v->ino);
        if (!ok) {                                     /* keep the pages dirty: retried later */
            if (!v->wb_err) { vlog("[vfs] write-back failed (disk full): "); vlog(v->path); vlog("\n"); }
            v->wb_err = -28;
            return;
        }
        v->wb_err = 0;
        vnode_unreserve(v);
        extern int vfs2_ino_set_times(uint32_t, uint32_t, uint32_t);
        if (v->mtime_fixed) vfs2_ino_set_times(v->ino, ~0u, v->mtime);   /* utimens while open */
    }
    else {                                             /* FAT32: whole-file write */
        uint8_t *b = kmalloc(v->size ? v->size : 1);
        if (b) { vnode_read(v, 0, b, v->size); vfs2_write(v->path, b, (uint32_t)v->size, 0, 0); kfree(b); }
    }
    v->dirty = 0;
}
/* The vnode of `path` (a regular file of `size` bytes), created on first use. */
vnode_t *vnode_get(const char *path, uint64_t size) {
    int ino = vfs2_lookup_ino(path);
    vnode_t *v = ino > 0 ? vnode_find_ino((uint32_t)ino) : vnode_find_path(path);
    if (v) { v->refs++; return v; }
    v = kmalloc(sizeof *v);
    if (!v) return 0;
    bzero(v, sizeof *v);
    scpy(v->path, path, sizeof v->path); v->refs = 1;
    v->ino = ino > 0 ? (uint32_t)ino : 0;
    v->size = v->backed = size;                       /* pages load on first use */
    if (v->ino) { extern uint32_t vfs2_ino_nblocks(uint32_t); v->disk_blocks = vfs2_ino_nblocks(v->ino); }
    if (!v->ino && size) {                            /* FAT32: read it all now */
        uint8_t *b = kmalloc(size); uint32_t got = (uint32_t)size;
        if (b && vfs2_read(path, b, &got, 0, 0) == 1) {
            v->backed = 0;
            for (uint64_t off = 0; off < got; off += VPAGE) {
                uint8_t *pg = vn_page(v, off / VPAGE, 1);
                if (pg) memcpy(pg, b + off, got - off < VPAGE ? got - off : VPAGE);
            }
        }
        if (b) kfree(b);
    }
    uint64_t d = vn_irqsave(); v->next = g_vnodes; g_vnodes = v; vn_irqrest(d);
    return v;
}
void vnode_put(vnode_t *v) {
    if (!v) return;
    if (v->refs > 1) { v->refs--; return; }
    vnode_writeback(v);                                /* still referenced: not evictable */
    v->refs = 0;
    if (v->deleted || !v->ino) { vnode_destroy(v); return; }
    v->lru = ++g_vn_clock;                             /* stays cached */
    vnode_shrink(vn_cache_cap(), VN_CACHED_MAX);
}
uint64_t file_size(file_t *f) {
    if (f->kind == F_REG && f->vn) return f->vn->size;
    if (f->kind == F_SHM) return mobj_size(f->priv);
    return f->size;
}
long vnode_sync_path(const char *path) { vnode_t *v = vnode_lookup(path); if (v) { vnode_writeback(v); return v->wb_err; } return 0; }
void vnode_sync_all(void) { for (vnode_t *v = g_vnodes; v; v = v->next) vnode_writeback(v); }
/* ── mmap of files (proc.c VMA_FILE): processes map page-cache frames ─── */
void vnode_map_get(void *p) { vnode_t *v = p; v->refs++; v->mapped++; }
void vnode_map_put(void *p) { vnode_t *v = p; v->mapped--; vnode_put(v); }
void vnode_sync_obj(void *p) { vnode_t *v = p; v->dirty = 1; vnode_writeback(v); }   /* msync */
void vnode_mark_dirty(void *p) { vnode_t *v = p; vnode_load_all(v); v->dirty = 1; }   /* MAP_SHARED + PROT_WRITE */
/* Physical address of page `idx` (loaded on demand), 0 past the end of file. */
uint64_t vnode_page_pa(void *p, uint64_t idx) {
    vnode_t *v = p;
    if (idx * VPAGE >= ((v->size + VPAGE - 1) & ~(VPAGE - 1))) return 0;
    uint8_t *pg = vn_page(v, idx, 1);
    return pg ? (uint64_t)V2P(pg) : 0;
}

/* The pending modification time of an open, written file (0 = none). */
uint32_t vnode_mtime(const char *path) { vnode_t *v = vnode_lookup(path); return v && v->refs && (v->dirty || v->mtime_fixed) ? v->mtime : 0; }
void vnode_set_mtime(const char *path, uint32_t m) { vnode_t *v = vnode_lookup(path); if (v && v->refs) { v->mtime = m; v->mtime_fixed = 1; } }
int vnode_size(const char *path, uint64_t *size) {
    vnode_t *v = vnode_lookup(path);
    if (!v || !v->refs) return 0;                      /* closed: the disk is exact */
    *size = v->size; return 1;
}
/* Before a name goes away (unlink, or rename over it): open descriptors keep
 * the contents, so load them while the disk blocks still exist.  Whether the
 * inode really goes (its last link) is ext2's to say: ext2_hook_freed. */
void vnode_prepare_unlink(const char *path) { vnode_t *v = vnode_lookup(path); if (v && v->refs) vnode_load_all(v); }
void vnode_renamed(const char *from, const char *to) {
    (void)from;
    vnode_t *v = vnode_lookup(to);                     /* same inode, new name */
    if (v) scpy(v->path, to, sizeof v->path);
}
/* Called by ext2 with the filesystem lock held: no disk I/O from here. */
void ext2_hook_freed(uint32_t ino) {
    vnode_t *v = vnode_find_ino(ino);
    if (!v) return;
    v->deleted = 1; v->dirty = 0;
    vnode_unreserve(v);                                /* its blocks are not needed any more */
    if (!v->refs) vnode_destroy(v);
    else v->backed = 0;                                /* only what is loaded remains */
}
void ext2_hook_rewritten(uint32_t ino, uint32_t size) {   /* written by name, not by us */
    vnode_t *v = vnode_find_ino(ino);
    if (!v) return;
    if (!v->refs) { vnode_destroy(v); return; }
    if (v->dirty || v->mapped) return;                 /* ours wins at write-back; mapped frames stay */
    vnode_drop_pages(v, 0);
    v->size = v->backed = size;
}

void file_put(file_t *f) {
    if (!f || --f->refs > 0) return;
    if (g_inotify_active && (f->kind == F_REG || f->kind == F_DIR) && f->path[0])     /* the last close */
        fsnotify(f->path, f->vn ? f->vn->ino : 0, (f->flags & O_ACCMODE) ? FSN_CLOSE_WRITE : FSN_CLOSE_NOWRITE, 0, f->kind == F_DIR, 0);
    extern void plock_on_free(file_t *);
    plock_on_free(f);                                    /* OFD locks die with the description */
    switch (f->kind) {
    case F_REG:
        if (f->vn) vnode_put(f->vn);
        else if (f->dirty && f->path[0]) vfs2_write(f->path, f->data ? f->data : (const uint8_t *)"", (uint32_t)f->size, 0, 0);
        else if (f->data) kfree(f->data);
        f->vn = 0;
        break;
    case F_PIPE_R: case F_PIPE_W:
        if (f->kind == F_PIPE_R) f->pipe->readers--; else f->pipe->writers--;
        f->pipe->gen++;
        task_wake_events();                              /* EOF / EPIPE for the other end */
        if (!f->pipe->readers && !f->pipe->writers) { kfree(f->pipe->buf); kfree(f->pipe); }
        break;
    case F_TCP: { extern void tcp_close(int); if (f->conn >= 0) tcp_close(f->conn); break; }
    case F_UDP: { extern void net_udp_free(int); net_udp_free(f->conn); break; }
    case F_EPOLL: case F_EVENTFD: case F_TIMERFD: case F_SIGNALFD: evfd_release(f); break;
    case F_INOTIFY: { extern void inotify_release(file_t *); inotify_release(f); break; }
    case F_UNIX: unix_release(f); break;
    case F_NETLINK: { extern void netlink_release(file_t *); netlink_release(f); break; }
    case F_SHM: shm_release(f); break;
    case F_PTM: ptm_release(f); break;
    case F_CLIP: clip_release(f); break;
    case F_TTY: pts_release(f); break;
    case F_WM:
        if (f->wm >= 0) { proc_unmap_phys(wm_client_phys(f->wm)); wm_client_destroy(f->wm); }
        break;
    }
    if (f->data) kfree(f->data);
    kfree(f);
}

/* ── Descriptor tables ─────────────────────────────────────────────────── */
/* Grows the table so that descriptor `fd` fits (doubling, from 64). */
static int fdtab_grow(fdtab_t *t, int need) {
    if (need < t->cap) return 0;
    int nc = t->cap ? t->cap : 64;
    while (nc <= need) nc *= 2;
    file_t **nf = kmalloc((uint64_t)nc * sizeof *nf);
    uint8_t *ncl = kmalloc((uint64_t)nc);
    if (!nf || !ncl) { if (nf) kfree(nf); if (ncl) kfree(ncl); return -12; }
    bzero(nf, (uint64_t)nc * sizeof *nf); bzero(ncl, (uint64_t)nc);
    for (int i = 0; i < t->cap; i++) { nf[i] = t->f[i]; ncl[i] = t->cloexec[i]; }
    if (t->f) kfree(t->f);
    if (t->cloexec) kfree(t->cloexec);
    t->f = nf; t->cloexec = ncl; t->cap = nc;
    return 0;
}
static int nofile_limit(void) {
    proc_t *p = proc_current();
    uint64_t l = p ? p->rlim[7][0] : NOFILE_SOFT;
    return l > NR_OPEN ? NR_OPEN : (int)l;
}
/* Room for descriptor number `fd` (dup2, F_DUPFD): within RLIMIT_NOFILE. */
int fdtab_reserve(fdtab_t *t, int fd) {
    if (fd < 0 || fd >= nofile_limit()) return -24;      /* -EMFILE (dup2 turns it into EBADF) */
    return fdtab_grow(t, fd);
}
fdtab_t *fdtab_new(void) {
    fdtab_t *t = kmalloc(sizeof(fdtab_t));
    if (!t) return 0;
    bzero(t, sizeof *t);
    if (fdtab_grow(t, 63)) { kfree(t); return 0; }
    return t;
}
fdtab_t *fdtab_dup(fdtab_t *src) {
    fdtab_t *t = fdtab_new();
    if (!t || !src) return t;
    if (fdtab_grow(t, src->cap - 1)) { fdtab_free(t); return 0; }
    for (int i = 0; i < src->cap; i++) { t->f[i] = file_get(src->f[i]); t->cloexec[i] = src->cloexec[i]; }
    return t;
}
void fdtab_free(fdtab_t *t) {
    if (!t) return;
    for (int i = 0; i < t->cap; i++) if (t->f[i]) file_put(t->f[i]);
    if (t->f) kfree(t->f);
    if (t->cloexec) kfree(t->cloexec);
    kfree(t);
}
void fdtab_cloexec(fdtab_t *t) {
    extern void plock_on_close(int, file_t *);
    proc_t *p = proc_current();
    for (int i = 0; i < t->cap; i++) if (t->f[i] && t->cloexec[i]) {
        if (p) plock_on_close(p->pid, t->f[i]);
        file_put(t->f[i]); t->f[i] = 0; t->cloexec[i] = 0;
    }
}
int fd_install(proc_t *p, file_t *f, int min, int cloexec) {
    if (!p || !p->fds) return -9;
    fdtab_t *t = p->fds;
    int lim = nofile_limit();
    for (int i = min < 0 ? 0 : min; i < lim; i++) {
        if (i >= t->cap && fdtab_grow(t, i)) return -24;
        if (!t->f[i]) { t->f[i] = f; t->cloexec[i] = (uint8_t)(cloexec != 0); return i; }
    }
    return -24;                                         /* -EMFILE */
}
file_t *fd_get(int fd) {
    proc_t *p = proc_current();
    if (!p || !p->fds || fd < 0 || fd >= p->fds->cap) return 0;
    return p->fds->f[fd];
}

/* "/dev/pts/N" for a file that refers to a tty (ttyname, /proc/<pid>/fd). */
void tty_file_path(file_t *f) {
    int n = tty_pts(f->tty);
    if (n < 0) { scpy(f->path, "/dev/console", sizeof f->path); return; }
    char t[8]; int k = 0; do { t[k++] = (char)('0' + n % 10); n /= 10; } while (n);
    scpy(f->path, "/dev/pts/", sizeof f->path);
    int o = 9; while (k) f->path[o++] = t[--k];
    f->path[o] = 0;
}

/* ── Opening ───────────────────────────────────────────────────────────── */
/* The directory listing being filled by dir_cb: per thread, since syscalls are
 * preemptible and two tasks may list directories at once (a single global
 * made one task write into the other's buffer). */
static file_t *g_dir_target_k; static uint64_t g_dir_ino_k;   /* kernel tasks (no thread) */
static file_t **dir_target_slot(void) { thread_t *t = thread_current(); return t ? (file_t **)&t->dir_target : &g_dir_target_k; }
static uint64_t *dir_ino_slot(void) { thread_t *t = thread_current(); return t ? &t->dir_ino : &g_dir_ino_k; }
#define g_dir_target (*dir_target_slot())
#define g_dir_ino (*dir_ino_slot())
static void dir_cb(const char *name, int is_dir, uint32_t size, uint16_t mode, uint16_t uid, uint16_t gid) {
    (void)size; (void)uid; (void)gid;
    file_t *f = g_dir_target;
    int nl = slen(name);
    uint64_t rec = (19 + nl + 1 + 7) & ~7ull;
    if (f->size + rec > f->cap) {
        uint64_t nc = f->cap ? f->cap * 2 : 4096;
        while (nc && nc < f->size + rec) nc *= 2;
        if (!nc || f->size + rec > (1ull << 30)) return;           /* a corrupt size: never loop or overflow */
        uint8_t *nd = kmalloc(nc);
        if (!nd) return;
        for (uint64_t i = 0; i < f->size; i++) nd[i] = f->data[i];
        if (f->data) kfree(f->data);
        f->data = nd; f->cap = nc;
    }
    uint8_t *e = f->data + f->size;
    for (uint64_t i = 0; i < rec; i++) e[i] = 0;
    *(uint64_t *)(e + 0) = ++g_dir_ino;                 /* d_ino    */
    *(uint64_t *)(e + 8) = f->size + rec;               /* d_off    */
    *(uint16_t *)(e + 16) = (uint16_t)rec;              /* d_reclen */
    uint8_t type = is_dir ? 4 : ((mode & 0xF000) == 0xA000 ? 10 : 8);   /* DT_DIR / DT_LNK / DT_REG */
    e[18] = type;
    for (int i = 0; i < nl; i++) e[19 + i] = (uint8_t)name[i];
    f->size += rec;
}

/* Appends a symbolic-link entry (procfs: exe, cwd, fd/N). */
void dir_add_lnk(file_t *f, const char *name) {
    g_dir_target = f; g_dir_ino = f->size / 24 + 3;
    dir_cb(name, 0, 0, 0120777, 0, 0);
}

/* Appends one entry to a directory file (also used by procfs). */
void dir_add(file_t *f, const char *name, int is_dir) {
    g_dir_target = f; g_dir_ino = f->size / 24 + 3;
    dir_cb(name, is_dir, 0, (uint16_t)(is_dir ? 040755 : 0100644), 0, 0);
}

static file_t *open_text(const char *text) {
    file_t *f = file_new(F_TEXT);
    if (!f) return 0;
    int n = slen(text);
    f->data = kmalloc((uint64_t)n + 1);
    if (!f->data) { file_put(f); return 0; }
    for (int i = 0; i < n; i++) f->data[i] = (uint8_t)text[i];
    f->size = (uint64_t)n; f->mode = 0100444;
    return f;
}

file_t *file_open_path(const char *path, int flags, int mode, long *err) {
    *err = 0;
    proc_t *p = proc_current();
    /* devices */
    if (seq(path, "/dev/null"))    { file_t *f = file_new(F_NULL); if (f) f->mode = 020666; return f; }
    if (seq(path, "/dev/zero"))    { file_t *f = file_new(F_ZERO); if (f) f->mode = 020666; return f; }
    if (seq(path, "/dev/urandom") || seq(path, "/dev/random")) { file_t *f = file_new(F_RANDOM); if (f) f->mode = 020444; return f; }
    if (seq(path, "/dev/tty") || seq(path, "/dev/console") || seq(path, "/dev/tty0")) {
        if (!p || !p->tty) { *err = -6; return 0; }      /* -ENXIO */
        file_t *f = file_new(F_TTY); if (f) { f->tty = p->tty; f->mode = 020620; tty_file_path(f); }
        return f;
    }
    if (seq(path, "/dev/kmsg")) { file_t *f = file_new(F_CONSOLE); if (f) { f->mode = 020644; f->flags = 2; } return f; }  /* kernel log */
    if (seq(path, "/dev/ptmx")) return pty_open_master(flags, err);
    if (seq(path, "/dev/clipboard")) return clip_open(flags, err);
    if (seq(path, "/dev/pts")) {                           /* every live tty */
        if ((flags & O_ACCMODE) != 0) { *err = -21; return 0; }
        file_t *f = file_new(F_DIR);
        if (!f) { *err = -12; return 0; }
        f->mode = 040755; scpy(f->path, "/dev/pts", sizeof f->path);
        dir_add(f, ".", 1); dir_add(f, "..", 1);
        extern struct tty *tty_lookup(int);
        for (int i = 0; i < 64; i++) if (tty_lookup(i)) {
            char nm[8]; int k = 0, v = i; char t[8]; int tk = 0;
            do { t[tk++] = (char)('0' + v % 10); v /= 10; } while (v);
            while (tk) nm[k++] = t[--tk];
            nm[k] = 0; dir_add(f, nm, 0);
        }
        return f;
    }
    if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
        path[5] == 'p' && path[6] == 't' && path[7] == 's' && path[8] == '/') {
        int n = 0; const char *q = path + 9;
        if (!*q) { *err = -2; return 0; }
        while (*q >= '0' && *q <= '9') n = n * 10 + (*q++ - '0');
        if (*q) { *err = -2; return 0; }
        return pts_open(n, flags, err);
    }
    if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
        path[5] == 's' && path[6] == 'h' && path[7] == 'm' && (path[8] == '/' || !path[8]))
        return shm_open_path(path[8] ? path + 9 : "", flags, mode, err);         /* tmpfs */
    if (seq(path, "/dev/wm")) { file_t *f = file_new(F_WM); if (f) f->mode = 020600; return f; }
    /* disks and their partitions: /dev/vda1, /dev/nvme0n1p2 … (root only) */
    int bd = -1, part = -1;
    if (path[0] == '/' && path[1] == 'd' && path[2] == 'e' && path[3] == 'v' && path[4] == '/' &&
        ({ extern int blk_lookup(const char *, int *, int *); blk_lookup(path + 5, &bd, &part); })) {
        extern int disk_extent(int, int, uint64_t *, uint64_t *);
        int d = bd;
        uint64_t first, sectors;
        if (!disk_extent(d, part, &first, &sectors)) { *err = -2; return 0; }
        if (p && p->cred.euid != 0) { *err = -13; return 0; }
        file_t *f = file_new(F_BLKDEV);
        if (!f) { *err = -12; return 0; }
        f->mode = 060660; f->conn = d; f->wm = part; f->size = sectors * 512; f->flags = flags;
        scpy(f->path, path, sizeof f->path);
        return f;
    }
    if (seq(path, "/etc/resolv.conf")) {
        char line[64]; int n = 0;
        const char *pfx = "nameserver ";
        while (pfx[n]) { line[n] = pfx[n]; n++; }
        for (int i = 0; i < 4; i++) {
            unsigned v = (g_net_dns >> ((3 - i) * 8)) & 0xff;
            if (v >= 100) line[n++] = (char)('0' + v / 100);
            if (v >= 10)  line[n++] = (char)('0' + (v / 10) % 10);
            line[n++] = (char)('0' + v % 10);
            line[n++] = (i < 3) ? '.' : '\n';
        }
        line[n] = 0;
        return open_text(line);
    }
    if (seq(path, "/etc/hostname")) return open_text("hyena\n");
    if (seq(path, "/proc/sys/kernel/hyena_strace")) {           /* syscall tracing switch */
        extern int g_strace_pid;
        char t[16]; int k = 0, v = g_strace_pid; char d[12]; int n = 0;
        do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (n) t[k++] = d[--n];
        t[k++] = '\n'; t[k] = 0;
        file_t *f = open_text(t);
        if (f) { scpy(f->path, path, sizeof f->path); f->flags = flags; }
        return f;
    }
    if ((path[0] == '/' && path[1] == 'p' && path[2] == 'r' && path[3] == 'o' && path[4] == 'c' && (path[5] == '/' || !path[5])) ||
        (path[0] == '/' && path[1] == 's' && path[2] == 'y' && path[3] == 's' && (path[4] == '/' || !path[4]))) {
        extern file_t *procfs_open(const char *, long *);
        return procfs_open(path, err);               /* /proc and /sys */
    }

    uint16_t fmode = 0, uid = 0, gid = 0; uint32_t size = 0;
    int exists = vfs2_stat_full(path, &fmode, &uid, &gid, &size);
    if (!exists && seq(path, "/")) { exists = 1; fmode = 040755; }
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) { *err = -17; return 0; }   /* -EEXIST */
    if (exists) {                                        /* permissions of the caller */
        long pe = cred_may_open(path, fmode, uid, gid, flags);
        if (pe) { *err = pe; return 0; }
    }
    if (!exists) {
        if (!(flags & O_CREAT)) { long se = cred_path_search(path); *err = se ? se : -2; return 0; }   /* ENOENT, or why the path cannot be searched */
        extern long parent_dir_err(const char *);
        long pe = parent_dir_err(path); if (pe) { *err = pe; return 0; }        /* ENOENT/ENOTDIR */
        pe = cred_may_create(path); if (pe) { *err = pe; return 0; }
        const cred_t *c = cred_cur();
        if (vfs2_write(path, (const uint8_t *)"", 0, c->euid, c->egid) != 1) { *err = -13; return 0; }
        proc_t *cp = proc_current();
        uint16_t perm = (uint16_t)(mode & 07777 & ~(cp ? cp->umask : 022));
        extern int vfs2_chmod(const char *, uint16_t);
        extern int vfs2_chown(const char *, uint16_t, uint16_t);
        vfs2_chmod(path, perm);                          /* honour open()'s mode */
        if (c->euid) vfs2_chown(path, (uint16_t)c->euid, (uint16_t)c->egid);   /* owned by its creator */
        fmode = (uint16_t)(0100000 | perm); size = 0;
        if (g_inotify_active) fsnotify(path, 0, FSN_CREATE, 0, 0, 0);
    }
    if ((fmode & 0xF000) == 0x4000) {                    /* directory */
        if ((flags & O_ACCMODE) != 0) { *err = -21; return 0; }                     /* -EISDIR */
        file_t *f = file_new(F_DIR);
        if (!f) { *err = -12; return 0; }
        scpy(f->path, path, sizeof f->path); f->mode = fmode;
        g_dir_target = f; g_dir_ino = 1;
        vfs2_readdir(path, dir_cb, 0, 0);
        return f;
    }
    if (flags & O_DIRECTORY) { *err = -20; return 0; }                              /* -ENOTDIR */
    file_t *f = file_new(F_REG);
    if (!f) { *err = -12; return 0; }
    scpy(f->path, path, sizeof f->path);
    f->flags = flags; f->mode = fmode;
    vnode_t *v = vnode_get(path, size);                   /* shared with other opens */
    if (!v) { file_put(f); *err = -12; return 0; }
    f->vn = v;
    if ((flags & O_TRUNC) && (flags & O_ACCMODE)) vnode_truncate(v, 0);
    if (flags & O_APPEND) f->off = v->size;
    return f;
}

static int pending_signal(void) { return signal_pending(); }
/* ── TCP sockets: blocking semantics over kernel/tcp.c ─────────────────── */
extern int tcp_send(int, const uint8_t *, uint32_t), tcp_recv(int, uint8_t *, uint32_t, int);
#define MSG_PEEK_ 0x2
#define MSG_DONTWAIT_ 0x40
#define MSG_WAITALL_ 0x100
#define MSG_NOSIGNAL_ 0x4000
long tcp_file_recv(file_t *f, uint8_t *buf, long n, long flags) {
    if (f->conn < 0) return -107;                        /* ENOTCONN */
    long got = 0;
    for (;;) {
        int k = tcp_recv(f->conn, buf + got, (uint32_t)(n - got), (flags & MSG_PEEK_) != 0);
        if (k > 0) {
            got += k;
            if (!(flags & MSG_WAITALL_) || got == n || (flags & MSG_PEEK_)) return got;
            continue;
        }
        if (k == 0 || (k < 0 && k != -11)) return got ? got : k;   /* EOF or error */
        if (got && !(flags & MSG_WAITALL_)) return got;
        if ((f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT_)) return got ? got : -11;
        if (pending_signal()) return got ? got : -4;
        task_wait_event(10);
    }
}
long tcp_file_send(file_t *f, const uint8_t *buf, long n, long flags) {
    if (f->conn < 0) return -107;
    long done = 0;
    while (done < n) {
        int k = tcp_send(f->conn, buf + done, (uint32_t)(n - done));
        if (k > 0) { done += k; continue; }
        if (k != -11) {
            if (done) return done;
            if (k == -32 && !(flags & MSG_NOSIGNAL_)) { thread_t *t = thread_current(); if (t) thread_kill(t->tid, 13); }   /* SIGPIPE */
            return k;
        }
        if ((f->flags & O_NONBLOCK) || (flags & MSG_DONTWAIT_)) return done ? done : -11;
        if (pending_signal()) return done ? done : -4;
        task_wait_event(10);
    }
    return done;
}

/* ── Pipes ─────────────────────────────────────────────────────────────── */
#define PIPE_SZ 65536
int pipe_create(file_t **r, file_t **w) {
    pipe_t *pp = kmalloc(sizeof(pipe_t));
    if (!pp) return -12;
    bzero(pp, sizeof *pp);
    pp->buf = kmalloc(PIPE_SZ);
    *r = file_new(F_PIPE_R); *w = file_new(F_PIPE_W);
    if (!pp->buf || !*r || !*w) return -12;
    (*r)->pipe = (*w)->pipe = pp;
    (*r)->mode = (*w)->mode = 010600;
    pp->readers = 1; pp->writers = 1;
    return 0;
}

/* ── I/O ───────────────────────────────────────────────────────────────── */

/* Block devices: any offset and length; the disk is reached through a kernel
 * buffer (virtio needs physically contiguous memory), partial sectors are
 * read, modified and written back. */
static long blkdev_rw(file_t *f, uint8_t *buf, long n, int write) {
    extern int disk_extent(int, int, uint64_t *, uint64_t *);
    extern int blk_read(int, uint64_t, uint32_t, void *), blk_write(int, uint64_t, uint32_t, const void *);
    uint64_t first, sectors;
    if (!disk_extent(f->conn, f->wm, &first, &sectors)) return -6;           /* -ENXIO: gone after a rescan */
    uint64_t size = sectors * 512;
    if (f->off >= size) return write ? -28 : 0;                               /* -ENOSPC at the end */
    if ((uint64_t)n > size - f->off) n = (long)(size - f->off);
    enum { CHUNK = 64 * 1024 };
    uint8_t *kb = kmalloc(CHUNK);
    if (!kb) return -12;
    long done = 0;
    while (done < n) {
        uint64_t pos = f->off + (uint64_t)done;
        uint64_t sec = pos / 512, in = pos % 512;
        uint64_t want = (uint64_t)(n - done);
        uint64_t span = (in + want + 511) / 512;                              /* sectors touched */
        if (span > CHUNK / 512) span = CHUNK / 512;
        uint64_t k = span * 512 - in; if (k > want) k = want;
        int partial = in || ((in + k) % 512);
        if (!write || partial)
            if (blk_read(f->conn, first + sec, (uint32_t)span, kb) != 0) { done = done ? done : -5; break; }
        if (write) {
            for (uint64_t i = 0; i < k; i++) kb[in + i] = buf[done + (long)i];
            if (blk_write(f->conn, first + sec, (uint32_t)span, kb) != 0) { done = done ? done : -5; break; }
        } else {
            for (uint64_t i = 0; i < k; i++) buf[done + (long)i] = kb[in + i];
        }
        done += (long)k;
    }
    kfree(kb);
    if (done > 0) f->off += (uint64_t)done;
    return done;
}

long file_read(file_t *f, uint8_t *buf, long n) {
    if (n <= 0) return 0;
    switch (f->kind) {
    case F_BLKDEV: return blkdev_rw(f, buf, n, 0);
    case F_REG: if (f->vn) {
        long k = vnode_read(f->vn, f->off, buf, (uint64_t)n);
        if (k > 0) f->off += (uint64_t)k;
        if (k > 0 && g_inotify_active) fsnotify(f->path, f->vn->ino, FSN_ACCESS, 0, 0, 0);
        return k;
    }   /* fall through */
    case F_TEXT: {
        if (f->off >= f->size) return 0;
        long k = 0;
        while (k < n && f->off < f->size) buf[k++] = f->data[f->off++];
        return k;
    }
    case F_DIR: return -21;
    case F_NULL: return 0;
    case F_ZERO: for (long i = 0; i < n; i++) buf[i] = 0; return n;
    case F_RANDOM: { extern void random_bytes(void *, uint64_t); random_bytes(buf, (uint64_t)n); return n; }
    case F_TTY: return tty_read(f->tty, buf, n, (f->flags & O_NONBLOCK) != 0);
    case F_CONSOLE: return 0;
    case F_PIPE_R: {
        pipe_t *pp = f->pipe;
        while (!pp->count) {
            if (!pp->writers) return 0;                  /* EOF */
            if (f->flags & O_NONBLOCK) return -11;
            if (pending_signal()) return -4;              /* -EINTR */
            task_wait_event(10);
        }
        long k = 0;
        while (k < n && pp->count) { buf[k++] = pp->buf[pp->tail]; pp->tail = (pp->tail + 1) % PIPE_SZ; pp->count--; }
        pp->gen++;
        task_wake_events();                              /* room for writers */
        return k;
    }
    case F_PIPE_W: return -9;
    case F_WM: {
        if (f->wm < 0) return 0;
        int c = wm_client_read_events(f->wm, buf, (int)(n / 16));
        return c > 0 ? (long)c * 16 : 0;
    }
    case F_TCP: return tcp_file_recv(f, buf, n, 0);
    case F_UDP: {                                        /* read(): the next datagram */
        extern int net_udp_recv_from(int, uint8_t *, uint32_t, uint32_t *, uint16_t *, uint32_t *, int);
        for (;;) {
            int r = net_udp_recv_from(f->conn, buf, (uint32_t)n, 0, 0, 0, 0);
            if (r != -11) return r;
            if (f->flags & O_NONBLOCK) return -11;
            if (pending_signal()) return -4;
            task_wait_event(10);
        }
    }
    case F_EPOLL: case F_EVENTFD: case F_TIMERFD: case F_SIGNALFD: return evfd_read(f, buf, n);
    case F_INOTIFY: { extern long inotify_read(file_t *, uint8_t *, long); return inotify_read(f, buf, n); }
    case F_UNIX: return unix_read(f, buf, n);
    case F_NETLINK: { extern long netlink_read(file_t *, uint8_t *, long); return netlink_read(f, buf, n); }
    case F_SHM: return shm_read(f, buf, n);
    case F_PTM: return ptm_read(f, buf, n);
    case F_CLIP: return clip_read(f, buf, n);
    }
    return -9;
}

/* Sets the length of a regular file (ftruncate/fallocate); new bytes are zero. */
long file_resize(file_t *f, uint64_t len) {
    if (f && f->kind == F_SHM) return mobj_resize(f->priv, len);
    if (!f || f->kind != F_REG || !f->vn) return -22;
    return vnode_truncate(f->vn, len);
}

long file_write(file_t *f, const uint8_t *buf, long n) {
    if (n < 0) return -22;
    switch (f->kind) {
    case F_BLKDEV: return blkdev_rw(f, (uint8_t *)buf, n, 1);
    case F_REG: {
        if ((f->flags & O_ACCMODE) == 0 || !f->vn) return -9;
        vnode_t *v = f->vn;
        if (f->flags & O_APPEND) f->off = v->size;
        long w = vnode_write(v, f->off, buf, (uint64_t)n);   /* gaps read back as zeros */
        if (w > 0) f->off += (uint64_t)w;
        if (w > 0 && g_inotify_active) fsnotify(f->path, v->ino, FSN_MODIFY, 0, 0, 0);
        task_wake_events();                              /* tail -f, pollers */
        return w;
    }
    case F_RANDOM: {                                  /* writes are mixed into the pool, not credited (as Linux) */
        extern void random_write(const void *, long); random_write(buf, n); return n; }
    case F_NULL: case F_ZERO: return n;
    case F_TEXT:
        if (f->path[0] == '/' && f->path[1] == 'p' && f->path[5] == '/' && f->path[6] >= '0' && f->path[6] <= '9') {
            int pid = 0, i = 6; while (f->path[i] >= '0' && f->path[i] <= '9') pid = pid * 10 + (f->path[i++] - '0');
            proc_t *q = proc_by_pid(pid); const char *rest = f->path + i;
            extern long ns_write_map(proc_t *, int, const uint8_t *, long), ns_write_setgroups(proc_t *, const uint8_t *, long);
            if (q && seq(rest, "/uid_map")) return ns_write_map(q, 0, buf, n);
            if (q && seq(rest, "/gid_map")) return ns_write_map(q, 1, buf, n);
            if (q && seq(rest, "/setgroups")) return ns_write_setgroups(q, buf, n);
            return -5;
        }
        {   /* /proc/sys/fs/binfmt_misc/<file>: root only, as on Linux */
            static const char bm[] = "/proc/sys/fs/binfmt_misc/";
            int k = 0; while (bm[k] && f->path[k] == bm[k]) k++;
            if (!bm[k]) {
                extern long binfmt_write(const char *, const uint8_t *, long);
                proc_t *p = proc_current();
                if (p && (p->cred.euid != 0 || p->ns.user)) return -1;   /* -EPERM */
                return binfmt_write(f->path + k, buf, n);
            }
        }
        if (seq(f->path, "/proc/sys/kernel/hyena_strace")) {
            extern int g_strace_pid;
            int neg = n > 0 && buf[0] == '-', v = 0;            /* -PID: failed calls only */
            for (long i = neg; i < n && buf[i] >= '0' && buf[i] <= '9'; i++) v = v * 10 + (buf[i] - '0');
            g_strace_pid = neg ? -v : v; return n;
        }
        return -9;
    case F_TTY: return tty_write(f->tty, buf, n);
    case F_CONSOLE: for (long i = 0; i < n; i++) vga_putchar((char)buf[i]); return n;
    case F_PIPE_W: {
        pipe_t *pp = f->pipe;
        long k = 0;
        while (k < n) {
            if (!pp->readers) {                          /* -EPIPE + SIGPIPE */
                if (k) return k;
                thread_t *t = thread_current(); if (t) thread_kill(t->tid, 13);
                return -32;
            }
            if (pp->count == PIPE_SZ) {
                if (f->flags & O_NONBLOCK) return k ? k : -11;
                if (pending_signal()) return k ? k : -4;
                task_wait_event(10); continue;
            }
            while (k < n && pp->count < PIPE_SZ) { pp->buf[pp->head] = buf[k++]; pp->head = (pp->head + 1) % PIPE_SZ; pp->count++; }
            pp->gen++;
            task_wake_events();                          /* data for readers */
        }
        return k;
    }
    case F_TCP: return tcp_file_send(f, buf, n, 0);
    case F_UDP: {                                        /* write(): to the connected peer */
        extern int net_udp_send(int, uint32_t, uint16_t, const uint8_t *, uint32_t);
        if (!f->dip && !f->dport) return -89;
        int k = net_udp_send(f->conn, f->dip, f->dport, buf, (uint32_t)n);
        task_wake_events();
        return k;
    }
    case F_EPOLL: case F_EVENTFD: case F_TIMERFD: case F_SIGNALFD: return evfd_write(f, buf, n);
    case F_UNIX: return unix_write(f, buf, n);
    case F_NETLINK: { extern long netlink_write(file_t *, const uint8_t *, long); return netlink_write(f, buf, n); }
    case F_SHM: return shm_write(f, buf, n);
    case F_PTM: return ptm_write(f, buf, n);
    case F_CLIP: return clip_write(f, buf, n);
    }
    return -9;
}

/* Readiness as poll(2) event bits (POLLIN, POLLOUT, POLLHUP, …). */
/* A counter that changes with every event on the object behind `f` (data
 * arriving, space freed, the other end closing).  Edge-triggered epoll
 * reports an event whenever it changes, as Linux reports one per wake-up:
 * a second write to an eventfd that is already readable is a new edge. */
uint32_t file_event_gen(file_t *f) {
    extern uint32_t evfd_gen(file_t *), unix_gen(file_t *), tty_gen(void *), pty_gen(file_t *);
    switch (f->kind) {
    case F_PIPE_R: case F_PIPE_W: return f->pipe->gen;
    case F_EVENTFD: case F_TIMERFD: return evfd_gen(f);
    case F_INOTIFY: { extern uint32_t inotify_gen(file_t *); return inotify_gen(f); }
    case F_UNIX: return unix_gen(f);
    case F_NETLINK: { extern uint32_t netlink_gen(file_t *); return netlink_gen(f); }
    case F_TTY: return tty_gen(f->tty);
    case F_PTM: return pty_gen(f);
    case F_UDP: { extern uint32_t net_udp_gen(int); return net_udp_gen(f->conn); }
    case F_TCP: { extern uint32_t tcp_gen(int); return f->conn >= 0 ? tcp_gen(f->conn) : 0; }
    default: return 0;
    }
}
int file_poll(file_t *f) {
    extern int tty_readable(struct tty *);
    switch (f->kind) {
    case F_TTY: return (tty_readable(f->tty) ? POLLIN : 0) | POLLOUT;
    case F_PIPE_R:
        if (!f->pipe->writers) return POLLIN | POLLHUP;
        return f->pipe->count ? POLLIN : 0;
    case F_PIPE_W:
        if (!f->pipe->readers) return POLLOUT | POLLERR;
        return f->pipe->count < PIPE_SZ ? POLLOUT : 0;
    case F_CONSOLE: return POLLOUT;
    case F_TCP: { extern int tcp_poll(int); return f->conn < 0 ? POLLOUT | POLLHUP : tcp_poll(f->conn); }
    case F_UDP: { extern int net_udp_pending(int); return (net_udp_pending(f->conn) ? POLLIN : 0) | POLLOUT; }
    case F_EPOLL: case F_EVENTFD: case F_TIMERFD: case F_SIGNALFD: return evfd_poll(f);
    case F_INOTIFY: { extern int inotify_poll(file_t *); return inotify_poll(f); }
    case F_UNIX: return unix_poll(f);
    case F_NETLINK: { extern int netlink_poll(file_t *); return netlink_poll(f); }
    case F_PTM: return ptm_poll(f);
    case F_WM: { extern int wm_client_pending(int); return (f->wm >= 0 && wm_client_pending(f->wm) ? POLLIN : 0) | POLLOUT; }
    }
    return POLLIN | POLLOUT;
}

/* Fills a Linux aarch64 struct stat (128 bytes). */
void stat_fill_n(uint8_t *st, uint16_t mode, uint64_t size, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t rdev, uint32_t nlink);
void stat_fill(uint8_t *st, uint16_t mode, uint64_t size, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t rdev) {
    stat_fill_n(st, mode, size, ino, uid, gid, rdev, (mode & 0xF000) == 0x4000 ? 2 : 1);
}
void stat_fill_n(uint8_t *st, uint16_t mode, uint64_t size, uint64_t ino, uint32_t uid, uint32_t gid, uint64_t rdev, uint32_t nlink) {
    for (int i = 0; i < 128; i++) st[i] = 0;
    extern volatile uint64_t g_wall_time;
    *(uint64_t *)(st + 0)  = 0x801;            /* st_dev    */
    *(uint64_t *)(st + 8)  = ino;              /* st_ino    */
    *(uint32_t *)(st + 16) = mode;             /* st_mode   */
    *(uint32_t *)(st + 20) = nlink;            /* st_nlink  */
    *(uint32_t *)(st + 24) = uid;
    *(uint32_t *)(st + 28) = gid;
    *(uint64_t *)(st + 32) = rdev;
    *(int64_t  *)(st + 48) = (int64_t)size;    /* st_size   */
    *(int32_t  *)(st + 56) = 4096;             /* st_blksize */
    *(int64_t  *)(st + 64) = (int64_t)((size + 511) / 512);
    *(int64_t  *)(st + 72) = (int64_t)g_wall_time;   /* atime */
    *(int64_t  *)(st + 88) = (int64_t)g_wall_time;   /* mtime */
    *(int64_t  *)(st + 104) = (int64_t)g_wall_time;  /* ctime */
}
uint64_t path_ino(const char *p) { uint64_t h = 1469598103934665603ull; while (*p) { h ^= (uint8_t)*p++; h *= 1099511628211ull; } return (h & 0xFFFFFFFFull) | 1; }
