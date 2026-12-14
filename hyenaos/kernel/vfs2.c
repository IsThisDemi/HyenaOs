#include "../include/vfs2.h"
#include "../include/fat32.h"
#include "../include/ext2.h"
#include <stdint.h>

/* ── Mount table ───────────────────────────────────────────────────────────── */
#define VFS_MAX_MOUNTS 8

typedef struct {
    char     mountpoint[32];
    vfs_fs_t type;
    int      active;
} vfs_mount_t;

static vfs_mount_t g_mounts[VFS_MAX_MOUNTS];

static uint32_t v_strlen(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }

void vfs2_mount(const char *mountpoint, vfs_fs_t type) {
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (g_mounts[i].active) continue;
        int j = 0; while (mountpoint[j] && j < 31) { g_mounts[i].mountpoint[j] = mountpoint[j]; j++; }
        g_mounts[i].mountpoint[j] = '\0';
        g_mounts[i].type = type;
        g_mounts[i].active = 1;
        return;
    }
}

/* True if `mp` is a prefix of `path` at a component boundary.  The root
 * mount "/" matches every absolute path. */
static int prefix_match(const char *path, const char *mp) {
    if (mp[0] == '/' && mp[1] == 0) return path[0] == '/';
    uint32_t i = 0;
    while (mp[i]) { if (path[i] != mp[i]) return 0; i++; }
    return path[i] == '\0' || path[i] == '/';
}

vfs_fs_t vfs2_typeof(const char *abspath, const char **rel_out) {
    int best = -1; uint32_t bestlen = 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!g_mounts[i].active) continue;
        if (!prefix_match(abspath, g_mounts[i].mountpoint)) continue;
        uint32_t l = v_strlen(g_mounts[i].mountpoint);
        if (best < 0 || l > bestlen) { best = i; bestlen = l; }
    }
    if (best < 0) { if (rel_out) *rel_out = abspath; return VFS_NONE; }
    const char *rel = abspath + (g_mounts[best].mountpoint[1] ? bestlen : 1);
    while (*rel == '/') rel++;           /* path relativo al FS, senza slash    */
    if (rel_out) *rel_out = rel;
    return g_mounts[best].type;
}

int vfs2_is_mount(const char *abspath) {
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!g_mounts[i].active) continue;
        const char *m = g_mounts[i].mountpoint; uint32_t k = 0;
        while (m[k] && abspath[k] == m[k]) k++;
        if (!m[k] && !abspath[k]) return 1;
    }
    return 0;
}

int vfs2_mount_count(void) {
    int n = 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) if (g_mounts[i].active) n++;
    return n;
}
const char *vfs2_mount_name(int idx, vfs_fs_t *type_out) {
    int n = 0;
    for (int i = 0; i < VFS_MAX_MOUNTS; i++) {
        if (!g_mounts[i].active) continue;
        if (n == idx) { if (type_out) *type_out = g_mounts[i].type; return g_mounts[i].mountpoint; }
        n++;
    }
    return 0;
}

/* ── Bridge dei callback (single-thread: puntatore statico) ─────────────────── */
static vfs2_dirent_cb g_cb;
static void fat_bridge(const char *name, uint32_t size, int is_dir) {
    /* Mode sintetizzato con bit di tipo (FAT32 non ha permessi reali). */
    g_cb(name, is_dir, size, (uint16_t)(is_dir ? 040755 : 0100644), 0, 0);
}
static void ext2_bridge(const char *name, uint16_t mode, uint16_t uid,
                        uint16_t gid, uint32_t size) {
    g_cb(name, (mode & 0xF000u) == 0x4000u, size, mode, uid, gid);
}

/* ── Serialization ─────────────────────────────────────────────────────────
 * The filesystem drivers use static block buffers and are not re-entrant:
 * every operation runs under one sleeping lock (tasks are preemptible). */
#ifdef HYENA_ARM64
extern int  task_current(void);
extern void task_yield(void);
static volatile int g_fs_owner = -1; static int g_fs_depth;
extern void lock_wait_report(const char *what, int me, int owner, uint64_t spins);
static void fs_lock(void) {
    int me = task_current();
    for (uint64_t spins = 0;; spins++) {
        uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");
        if (g_fs_owner == me || g_fs_owner < 0) { g_fs_owner = me; g_fs_depth++; __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); return; }
        int owner = g_fs_owner;
        __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
        if (spins && !(spins & 0xFFFF)) lock_wait_report("fs", me, owner, spins);
        task_yield();
    }
}
static void fs_unlock(void) {
    uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");
    if (--g_fs_depth <= 0) { g_fs_depth = 0; g_fs_owner = -1; }
    __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
}
/* A task leaving a syscall abnormally (a fault on a user address) must not
 * keep the filesystem locked. */
int fs_lock_drop(int task) {
    if (g_fs_owner != task) return 0;
    g_fs_owner = -1; g_fs_depth = 0;
    return 1;
}
#else
static void fs_lock(void) {}
static void fs_unlock(void) {}
#endif
#define LOCKED(expr) do { fs_lock(); int r_ = (expr); fs_unlock(); return r_; } while (0)

/* ── Operazioni unificate ──────────────────────────────────────────────────── */
static int vfs2_readdir_nolock(const char *abspath, vfs2_dirent_cb cb, uint32_t uid, uint32_t gid) {
    const char *rel; vfs_fs_t t = vfs2_typeof(abspath, &rel);
    g_cb = cb;
    if (t == VFS_FAT32) return fat32_ls(rel, fat_bridge) ? 1 : 0;
    if (t == VFS_EXT2)  return ext2_ls(rel, ext2_bridge, uid, gid);
    return 0;
}

static int vfs2_read_nolock(const char *abspath, uint8_t *buf, uint32_t *len,
             uint32_t uid, uint32_t gid) {
    const char *rel; vfs_fs_t t = vfs2_typeof(abspath, &rel);
    if (t == VFS_FAT32) return fat32_read(rel, buf, len) ? 1 : 0;
    if (t == VFS_EXT2)  return ext2_read(rel, buf, len, uid, gid);
    return 0;
}

static int vfs2_stat_nolock(const char *abspath, uint32_t *size, int *is_dir,
             uint32_t uid, uint32_t gid) {
    const char *rel; vfs_fs_t t = vfs2_typeof(abspath, &rel);
    if (t == VFS_FAT32) return fat32_stat(rel, size, is_dir) ? 1 : 0;
    if (t == VFS_EXT2) {
        uint16_t mode; uint32_t sz;
        int r = ext2_stat(rel, &mode, 0, 0, &sz);
        if (!r) return 0;
        if (size)  *size  = sz;
        if (is_dir) *is_dir = (mode & 0xF000u) == 0x4000u;
        (void)uid; (void)gid;
        return 1;
    }
    return 0;
}

static int vfs2_write_nolock(const char *abspath, const uint8_t *buf, uint32_t len,
              uint32_t uid, uint32_t gid) {
    const char *rel; vfs_fs_t t = vfs2_typeof(abspath, &rel);
    if (t == VFS_FAT32) return fat32_write(rel, buf, len) ? 1 : 0;
    if (t == VFS_EXT2)  return ext2_write(rel, buf, len, uid, gid);
    return 0;
}

static int vfs2_mkdir_nolock(const char *abspath, uint32_t uid, uint32_t gid) {
    const char *rel; vfs_fs_t t = vfs2_typeof(abspath, &rel);
    if (t == VFS_FAT32) return fat32_mkdir(rel) ? 1 : 0;
    if (t == VFS_EXT2)  return ext2_mkdir(rel, 0755u, (uint16_t)uid, (uint16_t)gid);
    return 0;
}

/* Locked public entry points. */
int vfs2_readdir(const char *p, vfs2_dirent_cb cb, uint32_t u, uint32_t g) { LOCKED(vfs2_readdir_nolock(p, cb, u, g)); }
int vfs2_read(const char *p, uint8_t *b, uint32_t *l, uint32_t u, uint32_t g) { LOCKED(vfs2_read_nolock(p, b, l, u, g)); }
int vfs2_stat(const char *p, uint32_t *sz, int *d, uint32_t u, uint32_t g)    { LOCKED(vfs2_stat_nolock(p, sz, d, u, g)); }
int vfs2_write(const char *p, const uint8_t *b, uint32_t l, uint32_t u, uint32_t g) { LOCKED(vfs2_write_nolock(p, b, l, u, g)); }
int vfs2_mkdir(const char *p, uint32_t u, uint32_t g) { LOCKED(vfs2_mkdir_nolock(p, u, g)); }

/* Full metadata (mode with type bits, owner, size).  FAT32 synthesizes them. */
int vfs2_stat_full(const char *abspath, uint16_t *mode, uint16_t *uid, uint16_t *gid, uint32_t *size) {
    fs_lock();
    const char *rel; vfs_fs_t t = vfs2_typeof(abspath, &rel);
    int r = 0;
    if (t == VFS_EXT2) r = ext2_stat(rel, mode, uid, gid, size);
    else if (t == VFS_FAT32) {
        uint32_t sz; int dir;
        r = fat32_stat(rel, &sz, &dir) ? 1 : 0;
        if (r) { if (mode) *mode = (uint16_t)(dir ? 040755 : 0100644); if (uid) *uid = 0; if (gid) *gid = 0; if (size) *size = sz; }
    }
    fs_unlock();
    return r;
}

/* Namespace operations (ext2 only).  Return codes as ext2_* (1 = ok). */
#define EXT2_ONLY(abspath, call) do { fs_lock(); const char *rel; int r_ = 0; \
    if (vfs2_typeof(abspath, &rel) == VFS_EXT2) r_ = (call); fs_unlock(); return r_; } while (0)
int vfs2_unlink(const char *p)  { EXT2_ONLY(p, ext2_unlink(rel, 0, 0)); }
int vfs2_rmdir(const char *p)   { EXT2_ONLY(p, ext2_rmdir(rel, 0, 0)); }
int vfs2_readlink(const char *p, char *buf, uint32_t max) { EXT2_ONLY(p, ext2_readlink(rel, buf, max)); }
int vfs2_lstat(const char *p, uint16_t *m, uint16_t *u, uint16_t *g, uint32_t *sz) { EXT2_ONLY(p, ext2_lstat(rel, m, u, g, sz)); }
/* Page-cache I/O (ext2 only): files are named by inode number. */
int vfs2_lookup_ino(const char *p) { EXT2_ONLY(p, (int)ext2_lookup(rel)); }
int vfs2_lookup_ino_nofollow(const char *p) { EXT2_ONLY(p, (int)ext2_lookup_nofollow(rel)); }
int vfs2_times(const char *p, int nofollow, uint32_t *a, uint32_t *m, uint32_t *c) { EXT2_ONLY(p, ext2_times(rel, nofollow, a, m, c)); }
int vfs2_set_times(const char *p, int nofollow, uint32_t a, uint32_t m) { EXT2_ONLY(p, ext2_set_times(rel, nofollow, a, m)); }
int vfs2_ino_set_times(uint32_t ino, uint32_t a, uint32_t m) { fs_lock(); int r = ext2_ino_set_times(ino, a, m); fs_unlock(); return r; }
int vfs2_ino_info(uint32_t ino, uint32_t *size, uint32_t *links) {
    fs_lock(); int r = ext2_ino_info(ino, size, links); fs_unlock(); return r;
}
int vfs2_ino_read_pages(uint32_t ino, uint32_t off, uint32_t len, uint8_t **pages, uint32_t pgsz) {
    fs_lock(); int r = ext2_ino_read_pages(ino, off, len, pages, pgsz); fs_unlock(); return r;
}
uint32_t vfs2_ino_nblocks(uint32_t ino) { fs_lock(); uint32_t n = ext2_ino_nblocks(ino); fs_unlock(); return n; }
int vfs2_ino_write(uint32_t ino, uint32_t len, ext2_fill_cb fill, void *ctx) {
    fs_lock(); int r = ext2_ino_write(ino, len, fill, ctx); fs_unlock(); return r;
}
int vfs2_chmod(const char *p, uint16_t mode) { EXT2_ONLY(p, ext2_chmod(rel, mode, 0, 0)); }
int vfs2_chown(const char *p, uint16_t uid, uint16_t gid) { EXT2_ONLY(p, ext2_chown(rel, uid, gid, 0)); }
int vfs2_lchown(const char *p, uint16_t uid, uint16_t gid) { EXT2_ONLY(p, ext2_lchown(rel, uid, gid, 0)); }
int vfs2_symlink(const char *target, const char *p) { EXT2_ONLY(p, ext2_symlink(target, rel, 0, 0)); }
int vfs2_rename(const char *from, const char *to) {
    fs_lock();
    const char *rf, *rt; int r = 0;
    if (vfs2_typeof(from, &rf) == VFS_EXT2 && vfs2_typeof(to, &rt) == VFS_EXT2) r = ext2_rename(rf, rt, 0, 0);
    else r = -6;                                              /* EXDEV */
    fs_unlock();
    return r;
}
int vfs2_link(const char *from, const char *to) {
    fs_lock();
    const char *rf, *rt; int r = 0;
    if (vfs2_typeof(from, &rf) == VFS_EXT2 && vfs2_typeof(to, &rt) == VFS_EXT2) r = ext2_link(rf, rt, 0, 0);
    else r = -6;
    fs_unlock();
    return r;
}
int vfs2_stat_ex(const char *p, int nofollow, uint16_t *m, uint16_t *u, uint16_t *g, uint32_t *sz, uint32_t *ino, uint16_t *nl) {
    extern int ext2_stat_ex(const char *, int, uint16_t *, uint16_t *, uint16_t *, uint32_t *, uint32_t *, uint16_t *);
    EXT2_ONLY(p, ext2_stat_ex(rel, nofollow, m, u, g, sz, ino, nl));
}
