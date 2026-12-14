/* syscall.c — Linux AArch64 system call layer.
 *
 * Entered from arm64_sync_handler for `svc #0` at EL0 with the exception frame
 * (x0–x5 = arguments, x8 = number; the return value goes back in x0).  The
 * goal is compatibility with unmodified static Linux programs (musl, e.g.
 * Alpine's busybox).  Unknown calls return -ENOSYS and are logged on the
 * serial port so missing pieces show up while testing real software. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern volatile uint64_t g_ticks, g_wall_time;
extern volatile uint32_t g_wall_tick, timer_ticks;
extern void  task_sleep_ticks(uint64_t);
extern void  task_yield(void);
extern int   task_current(void);

extern void  task_reload_mm(void);
extern void  sched_defer_mm_free(void *mm);
extern struct mm *mm_clone(struct mm *);
extern void  mm_destroy(struct mm *);
extern uint64_t proc_brk(uint64_t);
extern void *user_mmap_ex(uint64_t, uint64_t, int);
extern void  user_munmap(void *, uint64_t);
extern uint64_t proc_map_phys(uint64_t, uint64_t);
extern long  exec_load_path(const char *, char *const[], char *const[], const cred_t *, struct mm **, uint64_t *, uint64_t *, exec_info_t *);
extern int   pipe_create(file_t **, file_t **);
extern int   file_poll(file_t *);
extern void  stat_fill(uint8_t *, uint16_t, uint64_t, uint64_t, uint32_t, uint32_t, uint64_t);
extern uint64_t path_ino(const char *);
extern int   vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
extern int   vfs2_mkdir(const char *, uint32_t, uint32_t);
extern long  tty_ioctl(struct tty *, unsigned long, void *);
extern int   net_tcp_open(uint32_t ip, uint16_t port);
extern int      wm_client_create(uint32_t bw, uint32_t bh, const char *title);
extern void     wm_client_present(int id);
extern uint64_t wm_client_phys(int id);
extern uint32_t wm_client_bufsize(int id);
extern uint32_t g_net_ip;

extern int vfs2_unlink(const char *), vfs2_rmdir(const char *), vfs2_rename(const char *, const char *);
extern int vfs2_link(const char *, const char *), vfs2_symlink(const char *, const char *);
extern int vfs2_readlink(const char *, char *, uint32_t);
extern int vfs2_lstat(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
#define AT_FDCWD   -100
#define AT_EMPTY_PATH 0x1000
static void uart(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uart_num(long v) { char b[24]; int k = 0; if (v < 0) { klog_putc('-'); v = -v; } do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) klog_putc((uint8_t)b[--k]); }
extern void stat_fill_n(uint8_t *, uint16_t, uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint32_t);
static int  scmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (uint8_t)*a - (uint8_t)*b; }
extern void tty_set_fg(struct tty *, int);
static int  slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void scpy(char *d, const char *s, int max) { int i = 0; for (; s && s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static void mcpy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }

/* Resolves a path argument relative to dirfd (AT_FDCWD = cwd). */
static int at_path(long dirfd, const char *in, char *out) {
    proc_t *p = proc_current();
    if (!in) return -14;
    if (in[0] == '/' || dirfd == AT_FDCWD) return path_resolve(p->cwd, in, out, 256) ? 0 : -36;
    file_t *d = fd_get((int)dirfd);
    if (!d || d->kind != F_DIR) return -20;
    return path_resolve(d->path, in, out, 256) ? 0 : -36;
}

/* ── files ─────────────────────────────────────────────────────────────── */
static long sys_openat(long dirfd, const char *path, long flags, long mode) {
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    long err; file_t *f = file_open_path(abs, (int)flags, (int)mode, &err);
    if (!f) return err;
    if (!f->flags) f->flags = (int)flags;
    if (g_inotify_active && (f->kind == F_REG || f->kind == F_DIR)) {
        uint32_t ino = f->vn ? f->vn->ino : 0;
        fsnotify(abs, ino, FSN_OPEN, 0, f->kind == F_DIR, 0);
        if ((flags & 01000) && f->kind == F_REG) fsnotify(abs, ino, FSN_MODIFY, 0, 0, 0);   /* O_TRUNC */
    }
    int fd = fd_install(proc_current(), f, 0, (flags & 02000000) != 0);
    if (fd < 0) file_put(f);
    return fd;
}
static long sys_close(long fd) {
    proc_t *p = proc_current();
    if (fd < 0 || fd >= p->fds->cap || !p->fds->f[fd]) return -9;
    file_t *f = p->fds->f[fd]; p->fds->f[fd] = 0; p->fds->cloexec[fd] = 0;
    extern void plock_on_close(int, file_t *);
    plock_on_close(p->pid, f);                         /* POSIX: any close drops the locks */
    file_put(f);
    return 0;
}
static long sys_read(long fd, uint8_t *buf, long n) { file_t *f = fd_get((int)fd); return f ? file_read(f, buf, n) : -9; }
static long sys_write(long fd, const uint8_t *buf, long n) { file_t *f = fd_get((int)fd); return f ? file_write(f, buf, n) : -9; }
struct iovec { uint8_t *base; uint64_t len; };
static long sys_readv(long fd, struct iovec *iov, long cnt) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    long tot = 0;
    for (long i = 0; i < cnt; i++) {
        if (!iov[i].len) continue;
        long r = file_read(f, iov[i].base, (long)iov[i].len);
        if (r < 0) return tot ? tot : r;
        tot += r;
        if ((uint64_t)r < iov[i].len) break;
    }
    return tot;
}
static long sys_writev(long fd, const struct iovec *iov, long cnt) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    long tot = 0;
    for (long i = 0; i < cnt; i++) {
        if (!iov[i].len) continue;
        long r = file_write(f, iov[i].base, (long)iov[i].len);
        if (r < 0) return tot ? tot : r;
        tot += r;
    }
    return tot;
}
static long sys_lseek(long fd, long off, long whence) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind != F_REG && f->kind != F_TEXT && f->kind != F_DIR && f->kind != F_SHM && f->kind != F_BLKDEV) return -29;   /* -ESPIPE */
    long size = (long)file_size(f);
    long base = whence == 1 ? (long)f->off : whence == 2 ? size : 0;
    long np = base + off;
    if (np < 0) return -22;
    f->off = (uint64_t)np;
    return np;
}
static long sys_pread(long fd, uint8_t *buf, long n, long off) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind == F_DIR) return -21;                                     /* -EISDIR, as Linux */
    if (f->kind != F_REG && f->kind != F_TEXT && f->kind != F_SHM && f->kind != F_BLKDEV) return -29;
    uint64_t save = f->off; f->off = (uint64_t)off;
    long r = file_read(f, buf, n); f->off = save; return r;
}
static long sys_pwrite(long fd, const uint8_t *buf, long n, long off) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind != F_REG && f->kind != F_SHM && f->kind != F_BLKDEV) return -29;
    uint64_t save = f->off; int app = f->flags & 02000; f->flags &= ~02000; f->off = (uint64_t)off;
    long r = file_write(f, buf, n); f->off = save; f->flags |= app; return r;
}
static long sys_getdents64(long fd, uint8_t *buf, long n) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind != F_DIR) return -20;
    long out = 0;
    while (f->off < f->size) {
        uint16_t rec = *(uint16_t *)(f->data + f->off + 16);
        if (out + rec > n) { if (!out) return -22; break; }
        mcpy(buf + out, f->data + f->off, rec);
        out += rec; f->off += rec;
    }
    return out;
}
static int is_proc(const char *a) {                  /* /proc, and /sys (served by procfs.c too) */
    return (a[0] == '/' && a[1] == 'p' && a[2] == 'r' && a[3] == 'o' && a[4] == 'c' && (a[5] == '/' || !a[5])) ||
           (a[0] == '/' && a[1] == 's' && a[2] == 'y' && a[3] == 's' && (a[4] == '/' || !a[4]));
}
/* Real timestamps from ext2 (and a pending mtime of an open, written file). */
extern int vfs2_times(const char *, int, uint32_t *, uint32_t *, uint32_t *);
extern uint32_t vnode_mtime(const char *);
static void stat_times(const char *abs, int nofollow, uint8_t *st) {
    uint32_t a, m, c;
    if (!vfs2_times(abs, nofollow, &a, &m, &c)) return;
    uint32_t pm = nofollow ? 0 : vnode_mtime(abs);
    if (pm) { m = pm; if (pm > c) c = pm; }
    *(int64_t *)(st + 72) = a; *(int64_t *)(st + 80) = 0;
    *(int64_t *)(st + 88) = m; *(int64_t *)(st + 96) = 0;
    *(int64_t *)(st + 104) = c; *(int64_t *)(st + 112) = 0;
}
static long stat_path(const char *abs, uint8_t *st) {
    uint16_t mode, uid, gid; uint32_t size;
    if (is_proc(abs)) {
        extern int procfs_stat(const char *, uint16_t *);
        extern int procfs_readlink(const char *, char *, int);
        if (!procfs_stat(abs, &mode)) return -2;
        if ((mode & 0xF000) == 0xA000) {                 /* follow exe, cwd, self, fd/N */
            char t[256], full[256]; int l = procfs_readlink(abs, t, sizeof t - 1);
            if (l < 0) return l;
            t[l] = 0;
            if (t[0] == '/') return stat_path(t, st);
            if (t[0] < '0' || t[0] > '9') { stat_fill(st, 0140777, 0, path_ino(abs), 0, 0, 0); return 0; }  /* pipe:[n] */
            scpy(full, "/proc/", sizeof full); scpy(full + 6, t, (int)sizeof full - 6);
            return stat_path(full, st);
        }
        uint32_t ou = 0, og = 0;                         /* /proc/<pid>/...: the process's user */
        if (abs[6] >= '0' && abs[6] <= '9') {
            int pid = 0; for (int i = 6; abs[i] >= '0' && abs[i] <= '9'; i++) pid = pid * 10 + (abs[i] - '0');
            proc_t *q = proc_by_pid(pid); if (q) { ou = q->cred.euid; og = q->cred.egid; }
        }
        stat_fill(st, mode, 0, path_ino(abs), ou, og, 0);
        return 0;
    }
    if (abs[0] == '/' && abs[1] == 'd' && abs[2] == 'e' && abs[3] == 'v' && (abs[4] == '/' || !abs[4])) {
        if (!abs[4]) { stat_fill(st, 040755, 0, 2, 0, 0, 0); return 0; }
        if (!scmp(abs, "/dev/ptmx")) { stat_fill(st, 020666, 0, path_ino(abs), 0, 0, (5 << 8) | 2); return 0; }
        if (!scmp(abs, "/dev/pts")) { stat_fill(st, 040755, 0, path_ino(abs), 0, 0, 0); return 0; }
        if (abs[5] == 'p' && abs[6] == 't' && abs[7] == 's' && abs[8] == '/') {   /* /dev/pts/N */
            extern struct tty *tty_lookup(int);
            int n = 0; const char *q = abs + 9; if (!*q) return -2;
            while (*q >= '0' && *q <= '9') n = n * 10 + (*q++ - '0');
            if (*q || !tty_lookup(n)) return -2;
            stat_fill(st, 020620, 0, path_ino(abs), 0, 5, (uint64_t)((136 << 8) | n)); return 0;
        }
        long err; file_t *f = file_open_path(abs, 0, 0, &err);
        if (!f) return err;
        uint64_t rdev = 0x0501;
        if (f->kind == F_BLKDEV) { extern int blk_major(int); rdev = ((uint64_t)blk_major(f->conn) << 8) | (uint64_t)(f->conn * 16 + f->wm + 1); }
        stat_fill(st, f->mode ? f->mode : 020666, 0, path_ino(abs), 0, f->kind == F_BLKDEV ? 6 : 0, rdev);
        file_put(f); return 0;
    }
    extern int vfs2_stat_ex(const char *, int, uint16_t *, uint16_t *, uint16_t *, uint32_t *, uint32_t *, uint16_t *);
    extern void stat_fill_n(uint8_t *, uint16_t, uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint32_t);
    { extern int unix_path_owner(const char *, uint32_t *, uint32_t *, uint32_t *);
      uint32_t su, sg, sm;
      if (unix_path_owner(abs, &su, &sg, &sm)) { stat_fill(st, (uint16_t)(0140000 | sm), 0, path_ino(abs), su, sg, 0); return 0; } }   /* S_IFSOCK */
    uint32_t ino; uint16_t nlink;
    if (vfs2_stat_ex(abs, 0, &mode, &uid, &gid, &size, &ino, &nlink) == 1) {
        uint64_t vsz; if ((mode & 0xF000) == 0x8000 && vnode_size(abs, &vsz)) size = (uint32_t)vsz;
        stat_fill_n(st, mode, size, ino, uid, gid, 0, nlink);
        stat_times(abs, 0, st);
        return 0;
    }
    if (!vfs2_stat_full(abs, &mode, &uid, &gid, &size)) {
        if (abs[0] == '/' && !abs[1]) { stat_fill(st, 040755, 4096, 2, 0, 0, 0); return 0; }
        return -2;
    }
    stat_fill(st, mode, size, path_ino(abs), uid, gid, 0);
    return 0;
}
static long sys_fstatat(long dirfd, const char *path, uint8_t *st, long flags) {
    if ((flags & AT_EMPTY_PATH) && path && !path[0]) {
        file_t *f = fd_get((int)dirfd); if (!f) return -9;
        if (f->kind == F_SHM) { stat_fill(st, f->mode, mobj_size(f->priv), (uint64_t)(uintptr_t)f->priv & 0xFFFFFFF, 0, 0, 0); return 0; }
        if (f->kind == F_REG && f->vn && f->vn->deleted) {   /* unlinked but still open */
            stat_fill_n(st, f->mode, f->vn->size, path_ino(f->path), 0, 0, 0, 0); return 0;
        }
        if (f->kind == F_REG || f->kind == F_DIR) return stat_path(f->path, st);
        if (f->kind == F_TTY && f->path[0]) return stat_path(f->path, st);   /* same identity as /dev/pts/N */
        stat_fill(st, f->mode ? f->mode : 020620, f->size, path_ino(f->path), 0, 0, f->kind == F_PTM ? (5 << 8) | 2 : 0);
        return 0;
    }
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    long se = cred_path_search(abs); if (se) return se;
    if ((flags & 0x100) && is_proc(abs)) {            /* lstat in /proc */
        extern int procfs_stat(const char *, uint16_t *);
        uint16_t mode;
        if (!procfs_stat(abs, &mode)) return -2;
        stat_fill(st, mode, 0, path_ino(abs), 0, 0, 0);
        return 0;
    }
    if (flags & 0x100) {                              /* AT_SYMLINK_NOFOLLOW: lstat */
        extern int vfs2_stat_ex(const char *, int, uint16_t *, uint16_t *, uint16_t *, uint32_t *, uint32_t *, uint16_t *);
        extern void stat_fill_n(uint8_t *, uint16_t, uint64_t, uint64_t, uint32_t, uint32_t, uint64_t, uint32_t);
        uint16_t mode, uid, gid, nl; uint32_t size, ino;
        if (vfs2_stat_ex(abs, 1, &mode, &uid, &gid, &size, &ino, &nl) == 1 && (mode & 0xF000) == 0xA000) {
            stat_fill_n(st, mode, size, ino, uid, gid, 0, nl);
            stat_times(abs, 1, st);
            return 0;
        }
    }
    return stat_path(abs, st);
}
/* mode, owner and group of a path (follows symlinks); 0 when absent. */
static int path_attr(const char *abs, uint32_t *mode, uint32_t *uid, uint32_t *gid) {
    uint8_t st[128];
    if (stat_path(abs, st)) return 0;
    *mode = *(uint32_t *)(st + 16); *uid = *(uint32_t *)(st + 24); *gid = *(uint32_t *)(st + 28);
    return 1;
}
static long sys_fstat(long fd, uint8_t *st) { return sys_fstatat(fd, "", st, AT_EMPTY_PATH); }
/* statx: the same information as fstatat, in struct statx's layout. */
static long sys_statx(long dirfd, const char *path, long flags, uint32_t mask, uint8_t *sx) {
    (void)mask;
    if (!path || !sx) return -14;
    uint8_t st[128];
    long r = sys_fstatat(dirfd, path, st, flags & (AT_EMPTY_PATH | 0x100));
    if (r) return r;
    for (int i = 0; i < 256; i++) sx[i] = 0;
    uint64_t dev = *(uint64_t *)(st + 0), rdev = *(uint64_t *)(st + 32);
    *(uint32_t *)(sx + 0) = 0x7FF;                               /* STATX_BASIC_STATS */
    *(uint32_t *)(sx + 4) = *(uint32_t *)(st + 56);              /* blksize */
    *(uint32_t *)(sx + 16) = *(uint32_t *)(st + 20);             /* nlink */
    *(uint32_t *)(sx + 20) = *(uint32_t *)(st + 24);             /* uid */
    *(uint32_t *)(sx + 24) = *(uint32_t *)(st + 28);             /* gid */
    *(uint16_t *)(sx + 28) = (uint16_t)*(uint32_t *)(st + 16);   /* mode */
    *(uint64_t *)(sx + 32) = *(uint64_t *)(st + 8);              /* ino */
    *(uint64_t *)(sx + 40) = *(uint64_t *)(st + 48);             /* size */
    *(uint64_t *)(sx + 48) = *(uint64_t *)(st + 64);             /* blocks */
    static const int from[3] = { 72, 104, 88 }, to[3] = { 64, 96, 112 };   /* atime, ctime, mtime */
    for (int i = 0; i < 3; i++) {
        *(int64_t *)(sx + to[i]) = *(int64_t *)(st + from[i]);
        *(uint32_t *)(sx + to[i] + 8) = (uint32_t)*(int64_t *)(st + from[i] + 8);
    }
    *(uint32_t *)(sx + 128) = (uint32_t)(((rdev >> 8) & 0xFFF) | ((rdev >> 32) & ~0xFFFull));
    *(uint32_t *)(sx + 132) = (uint32_t)((rdev & 0xFF) | ((rdev >> 12) & ~0xFFull));
    *(uint32_t *)(sx + 136) = (uint32_t)(((dev >> 8) & 0xFFF) | ((dev >> 32) & ~0xFFFull));
    *(uint32_t *)(sx + 140) = (uint32_t)((dev & 0xFF) | ((dev >> 12) & ~0xFFull));
    return 0;
}
/* access(): checked with the REAL ids, as a setuid program asking whether
 * its user could open the file. */
static long sys_faccessat(long dirfd, const char *path, long mode) {
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    proc_t *p = proc_current();
    cred_t saved = p->cred;
    p->cred.euid = p->cred.uid; p->cred.egid = p->cred.gid;
    long r = cred_path_search(abs);
    uint32_t m, u, g;
    if (!r && !path_attr(abs, &m, &u, &g)) r = -2;
    if (!r && (mode & 7) && !cred_may(&p->cred, m, u, g, (int)(mode & 7))) r = -13;
    p->cred = saved;
    return r;
}
static long fs_err(int r) {               /* ext2/vfs2 result → -errno */
    switch (r) { case 1: return 0; case 0: return -2; case -1: return -13; case -2: return -21;
                 case -3: return -39; case -4: return -20; case -5: return -17; case -6: return -18; }
    return -5;
}
/* utimensat / futimens (path NULL).  times NULL or UTIME_NOW: the owner or
 * anyone who may write; explicit times: the owner or root. */
uint64_t clock_realtime_s(void);
#define UTIME_NOW_  ((1l << 30) - 1)
#define UTIME_OMIT_ ((1l << 30) - 2)
static long sys_utimensat(long dirfd, const char *path, const int64_t *ts, long flags) {
    char abs[256];
    if (!path || (!path[0] && (flags & 0x1000))) {          /* futimens / AT_EMPTY_PATH */
        file_t *f = fd_get((int)dirfd); if (!f) return -9;
        if (f->kind != F_REG && f->kind != F_DIR) return 0;
        scpy(abs, f->path, sizeof abs);
    } else { int e = at_path(dirfd, path, abs); if (e) return e; }
    int nofollow = (flags & 0x100) != 0;
    long se = cred_path_search(abs); if (se) return se;
    uint8_t st[128];
    if (stat_path(abs, st)) return -2;                    /* -ENOENT: touch then creates it */
    uint32_t m = *(uint32_t *)(st + 16), u = *(uint32_t *)(st + 24), g = *(uint32_t *)(st + 28);
    const cred_t *c = cred_cur();
    uint32_t now = (uint32_t)clock_realtime_s(), ta = now, tm = now;
    int explicit_ = 0;
    if (ts) {
        if (ts[1] == UTIME_OMIT_) ta = ~0u; else if (ts[1] != UTIME_NOW_) { ta = (uint32_t)ts[0]; explicit_ = 1; }
        if (ts[3] == UTIME_OMIT_) tm = ~0u; else if (ts[3] != UTIME_NOW_) { tm = (uint32_t)ts[2]; explicit_ = 1; }
        if (ta == ~0u && tm == ~0u) return 0;
    }
    if (c->euid && c->euid != u && (explicit_ || !cred_may(c, m, u, g, 2))) return explicit_ ? -1 : -13;
    extern int vfs2_set_times(const char *, int, uint32_t, uint32_t);
    extern void vnode_set_mtime(const char *, uint32_t);
    vfs2_set_times(abs, nofollow, ta, tm);
    if (tm != ~0u) vnode_set_mtime(abs, tm);
    if (g_inotify_active) fsnotify(abs, 0, FSN_ATTRIB, 0, (m & 0170000) == 0040000, 0);
    return 0;
}
extern int vfs2_lookup_ino_nofollow(const char *), vfs2_ino_info(uint32_t, uint32_t *, uint32_t *);
static long sys_unlinkat(long dirfd, const char *path, long flags) {
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    long pe = cred_may_delete(abs); if (pe) return pe;
    if (!(flags & 0x200) && unix_unbind_path(abs)) { vfs2_unlink(abs); return 0; }   /* a bound socket */
    if (!(flags & 0x200) && abs[0] == '/' && abs[1] == 'd' && abs[2] == 'e' && abs[3] == 'v' && abs[4] == '/' &&
        abs[5] == 's' && abs[6] == 'h' && abs[7] == 'm' && abs[8] == '/') return shm_unlink_path(abs + 9);
    uint32_t ino = g_inotify_active ? (uint32_t)vfs2_lookup_ino_nofollow(abs) : 0;
    if (flags & 0x200) {                                                    /* AT_REMOVEDIR */
        long r = fs_err(vfs2_rmdir(abs));
        if (!r && g_inotify_active) fsnotify(abs, ino, FSN_DELETE, 0, 1, 1);
        return r;
    }
    vnode_prepare_unlink(abs);                         /* open descriptors keep the data */
    long r = fs_err(vfs2_unlink(abs));
    if (!r && g_inotify_active) { uint32_t sz, links = 0; vfs2_ino_info(ino, &sz, &links); fsnotify(abs, ino, FSN_DELETE, 0, 0, links == 0); }
    return r;
}
static long sys_renameat(long ofd, const char *op, long nfd, const char *np) {
    char a[256], b[256]; int e = at_path(ofd, op, a); if (e) return e;
    e = at_path(nfd, np, b); if (e) return e;
    long pe = cred_may_delete(a); if (pe) return pe;
    { extern int unix_path_bound(const char *), unix_path_rename(const char *, const char *);
      if (unix_path_bound(a)) {                          /* a bound Unix socket: its name moves */
          pe = cred_may_create(b); if (pe) return pe;
          return unix_path_rename(a, b);
      } }
    uint32_t m, u, g;
    pe = path_attr(b, &m, &u, &g) ? cred_may_delete(b) : cred_may_create(b); if (pe) return pe;
    vnode_sync_path(a);                                /* the disk copy moves with the name */
    vnode_prepare_unlink(b);                           /* a replaced target stays readable */
    uint32_t ino = 0, old = 0; int isdir = 0;
    if (g_inotify_active) {
        ino = (uint32_t)vfs2_lookup_ino_nofollow(a); old = (uint32_t)vfs2_lookup_ino_nofollow(b);
        uint16_t fm; isdir = vfs2_stat_full(a, &fm, 0, 0, 0) && (fm & 0170000) == 0040000;
    }
    long r = fs_err(vfs2_rename(a, b));
    if (!r) vnode_renamed(a, b);
    if (!r && g_inotify_active) {
        uint32_t ck = fsnotify_cookie();
        fsnotify(a, ino, FSN_MOVED_FROM, ck, isdir, 0);
        if (old && old != ino) fsnotify(b, old, FSN_DELETE, 0, isdir, 1);   /* the replaced file: DELETE_SELF */
        fsnotify(b, ino, FSN_MOVED_TO, ck, isdir, 0);
    }
    return r;
}
static long sys_linkat(long ofd, const char *op, long nfd, const char *np) {
    char a[256], b[256]; int e = at_path(ofd, op, a); if (e) return e;
    e = at_path(nfd, np, b); if (e) return e;
    long pe = cred_path_search(a); if (pe) return pe;
    pe = cred_may_create(b); if (pe) return pe;
    long r = fs_err(vfs2_link(a, b));
    if (!r && g_inotify_active) { fsnotify(b, 0, FSN_CREATE, 0, 0, 0); fsnotify(a, 0, FSN_ATTRIB, 0, 0, 0); }
    return r;
}
static long sys_symlinkat(const char *target, long nfd, const char *np) {
    char b[256]; int e = at_path(nfd, np, b); if (e) return e;
    long pe = cred_may_create(b); if (pe) return pe;
    long r = fs_err(vfs2_symlink(target, b));
    extern int vfs2_lchown(const char *, uint16_t, uint16_t);
    if (!r && cred_cur()->euid) vfs2_lchown(b, (uint16_t)cred_cur()->euid, (uint16_t)cred_cur()->egid);
    if (!r && g_inotify_active) fsnotify(b, 0, FSN_CREATE, 0, 0, 0);
    return r;
}

static long sys_readlinkat(long dirfd, const char *path, char *buf, long n) {
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    if (abs[0] == '/' && abs[1] == 'p' && abs[2] == 'r' && abs[3] == 'o' && abs[4] == 'c' && abs[5] == '/') {
        extern int procfs_readlink(const char *, char *, int);
        char t[256]; int l = procfs_readlink(abs, t, sizeof t);
        if (l < 0) return l;
        if (l > n) l = (int)n;
        mcpy(buf, t, (uint64_t)l);
        return l;
    }
    int r = vfs2_readlink(abs, buf, (uint32_t)n);
    if (r == -2) return -22;                          /* not a symlink */
    return r > 0 ? r : -2;
}
/* Why a new name cannot be created at `abs`: 0 when its parent is an
 * existing directory, else -ENOENT or -ENOTDIR (as Linux reports them). */
long parent_dir_err(const char *abs) {
    char par[256]; int n = slen(abs);
    while (n > 1 && abs[n - 1] == '/') n--;                  /* "a/b/" → "a/b" */
    while (n > 0 && abs[n - 1] != '/') n--;
    if (n <= 1) return 0;                                    /* in "/" */
    mcpy(par, abs, (uint64_t)n - 1); par[n - 1] = 0;
    uint8_t st[128];
    long r = stat_path(par, st);
    if (r) return r;
    return ((*(uint32_t *)(st + 16)) & 0170000) == 0040000 ? 0 : -20;
}
static long sys_mkdirat(long dirfd, const char *path, long mode) {
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    uint8_t st[128]; if (!stat_path(abs, st)) return -17;    /* -EEXIST */
    long pe = parent_dir_err(abs); if (pe) return pe;
    pe = cred_may_create(abs); if (pe) return pe;
    const cred_t *c = cred_cur();
    if (vfs2_mkdir(abs, c->euid, c->egid) != 1) return -13;
    extern int vfs2_chmod(const char *, uint16_t);
    extern int vfs2_chown(const char *, uint16_t, uint16_t);
    vfs2_chmod(abs, (uint16_t)(040000 | (mode & 07777 & ~proc_current()->umask)));
    if (c->euid) vfs2_chown(abs, (uint16_t)c->euid, (uint16_t)c->egid);   /* owned by its creator */
    if (g_inotify_active) fsnotify(abs, 0, FSN_CREATE, 0, 1, 0);
    return 0;
}
static long sys_getcwd(char *buf, long n) {
    proc_t *p = proc_current();
    const char *c = p->cwd; int rl = slen(p->root);
    if (rl) { c += rl; if (!*c) c = "/"; }            /* as seen inside a chroot */
    int l = slen(c);
    if (l + 1 > n) return -34;
    mcpy(buf, c, (uint64_t)l + 1);
    return l + 1;
}
static long sys_chdir(const char *path) {
    proc_t *p = proc_current(); char abs[256];
    if (!path_resolve(p->cwd, path, abs, sizeof abs)) return -36;
    uint8_t st[128]; long r = cred_path_search(abs); if (r) return r;
    r = stat_path(abs, st); if (r) return r;
    if ((*(uint32_t *)(st + 16) & 0xF000) != 0x4000) return -20;
    if (!cred_may(cred_cur(), *(uint32_t *)(st + 16), *(uint32_t *)(st + 24), *(uint32_t *)(st + 28), 1)) return -13;
    scpy(p->cwd, abs, sizeof p->cwd);
    ns_fs_propagate(p);
    return 0;
}
static long sys_fchdir(long fd) { file_t *f = fd_get((int)fd); if (!f || f->kind != F_DIR) return -20; scpy(proc_current()->cwd, f->path, 256); ns_fs_propagate(proc_current()); return 0; }

static long sys_dup3(long oldfd, long newfd, long flags) {
    proc_t *p = proc_current();
    file_t *f = fd_get((int)oldfd); if (!f) return -9;
    if (newfd < 0 || fdtab_reserve(p->fds, (int)newfd)) return -9;   /* beyond RLIMIT_NOFILE: EBADF */
    if (oldfd == newfd) return flags ? -22 : newfd;
    if (p->fds->f[newfd]) { extern void plock_on_close(int, file_t *); plock_on_close(p->pid, p->fds->f[newfd]); file_put(p->fds->f[newfd]); }
    p->fds->f[newfd] = file_get(f);
    p->fds->cloexec[newfd] = (flags & 02000000) != 0;
    return newfd;
}
static long sys_fcntl(long fd, long cmd, long arg) {
    proc_t *p = proc_current();
    file_t *f = fd_get((int)fd); if (!f) return -9;
    switch (cmd) {
    case 0: case 1030: {                               /* F_DUPFD, F_DUPFD_CLOEXEC */
        int n = fd_install(p, file_get(f), (int)arg, cmd == 1030);
        if (n < 0) file_put(f);
        return n;
    }
    case 1: return p->fds->cloexec[fd] ? 1 : 0;        /* F_GETFD */
    case 2: p->fds->cloexec[fd] = (arg & 1) != 0; return 0;   /* F_SETFD */
    case 3: return f->flags;                          /* F_GETFL */
    case 4: f->flags = (f->flags & ~04000) | ((int)arg & 04000); return 0;  /* F_SETFL: O_NONBLOCK */
    case 5: case 6: case 7: case 36: case 37: case 38: {   /* record locks (POSIX, OFD) */
        extern long fcntl_lock(file_t *, int, void *);
        return fcntl_lock(f, (int)cmd, (void *)arg);
    }
    case 1033: return 0;                              /* F_ADD_SEALS: accepted (no enforcement) */
    case 1034: return 0;                              /* F_GET_SEALS */
    }
    return -22;
}
static long sys_pipe2(int *fds, long flags) {
    file_t *r, *w;
    if (pipe_create(&r, &w)) return -12;
    r->flags |= (int)(flags & 04000); w->flags |= (int)(flags & 04000) | 1;
    proc_t *p = proc_current();
    int a = fd_install(p, r, 0, (flags & 02000000) != 0);
    int b = a >= 0 ? fd_install(p, w, 0, (flags & 02000000) != 0) : -24;
    if (a < 0 || b < 0) { if (a >= 0) p->fds->f[a] = 0; file_put(r); file_put(w); return -24; }
    fds[0] = a; fds[1] = b;
    return 0;
}

#define WM_CREATE  0x5700u
#define WM_PRESENT 0x5701u
static long sys_ioctl(long fd, unsigned long req, void *arg) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if ((req & 0xFFFFu) >= 0x8910 && (req & 0xFFFFu) <= 0x8943 &&      /* SIOCGIF*: interface queries */
        (f->kind == F_TCP || f->kind == F_UDP || f->kind == F_UNIX || f->kind == F_NETLINK)) {
        extern long netlink_ifioctl(unsigned long, uint8_t *);
        long r = netlink_ifioctl(req & 0xFFFFu, (uint8_t *)arg);
        if (r != -25) return r;
    }
    if (f->kind == F_BLKDEV) {                        /* disks (e2fsprogs, partitioning tools) */
        extern int disk_extent(int, int, uint64_t *, uint64_t *);
        extern void disk_rescan(int);
        uint64_t first = 0, sectors = 0;
        disk_extent(f->conn, f->wm, &first, &sectors);
        switch (req & 0xFFFFFFFFu) {
        case 0x80081272: if (!arg) return -14; *(uint64_t *)arg = sectors * 512; return 0;   /* BLKGETSIZE64 */
        case 0x1260:     if (!arg) return -14; *(unsigned long *)arg = sectors; return 0;     /* BLKGETSIZE */
        case 0x1268: case 0x127b: case 0x1279:                                               /* BLKSSZGET, BLKPBSZGET, BLKIOOPT */
                         if (!arg) return -14; *(int *)arg = 512; return 0;
        case 0x1278:     if (!arg) return -14; *(int *)arg = 512; return 0;                   /* BLKIOMIN */
        case 0x127a:     if (!arg) return -14; *(int *)arg = 0; return 0;                     /* BLKALIGNOFF */
        case 0x125e:     if (!arg) return -14; *(int *)arg = 0; return 0;                     /* BLKROGET */
        case 0x1261:     return 0;                                                            /* BLKFLSBUF: writes are synchronous */
        case 0x125f:     if (f->wm >= 0) return -22; disk_rescan(f->conn); return 0;           /* BLKRRPART */
        case 0x0301:     if (!arg) return -14;                                                /* HDIO_GETGEO */
            { uint8_t *g = arg; g[0] = 255; g[1] = 63; *(uint16_t *)(g + 2) = (uint16_t)(sectors / (255 * 63));
              *(unsigned long *)(g + 8) = first; }
            return 0;
        }
    }
    switch (req & 0xFFFFFFFFu) {                      /* generic, any descriptor */
    case 0x5421:                                      /* FIONBIO */
        if (!arg) return -14;
        if (*(int *)arg) f->flags |= 04000; else f->flags &= ~04000;
        return 0;
    case 0x5451: case 0x5450:                         /* FIOCLEX / FIONCLEX */
        proc_current()->fds->cloexec[fd] = (req & 0xFFFF) == 0x5451;
        return 0;
    case 0x541B:                                      /* FIONREAD */
        if (f->kind == F_TTY) break;
        if (!arg) return -14;
        {
            extern int net_tcp_rx_avail(int); extern long unix_avail(file_t *);
            long n = 0;
            if (f->kind == F_PIPE_R) n = f->pipe->count;
            else if (f->kind == F_UNIX) n = unix_avail(f);
            else if (f->kind == F_NETLINK) { extern long netlink_avail(file_t *); n = netlink_avail(f); }
            else if (f->kind == F_INOTIFY) { extern long inotify_ioctl(file_t *, unsigned long, void *); return inotify_ioctl(f, 0x541B, arg); }
            else if (f->kind == F_TCP && f->conn >= 0) { extern int tcp_rx_avail(int); n = tcp_rx_avail(f->conn); }
            else if (f->kind == F_REG || f->kind == F_TEXT) { uint64_t sz = file_size(f); n = sz > f->off ? (long)(sz - f->off) : 0; }
            *(int *)arg = (int)n;
        }
        return 0;
    }
    if (f->kind == F_INOTIFY) { extern long inotify_ioctl(file_t *, unsigned long, void *); return inotify_ioctl(f, req, arg); }
    if (f->kind == F_PTM) return ptm_ioctl(f, req, arg);
    if (f->kind == F_CLIP) return clip_ioctl(f, req, arg);
    if (f->kind == F_TTY) {
        proc_t *me = proc_current();
        if ((req & 0xFFFF) == 0x540E) { me->tty = f->tty; tty_set_fg(f->tty, me->pgid); return 0; }   /* TIOCSCTTY */
        if ((req & 0xFFFF) == 0x5422) { if (me->tty == f->tty) me->tty = 0; return 0; }               /* TIOCNOTTY */
        return tty_ioctl(f->tty, req, arg);
    }
    if (f->kind == F_WM) {
        if ((req & 0xFFFFu) == WM_CREATE) {
            struct { uint32_t w, h; char title[64]; } *c = arg;
            if (!c) return -14;
            int id = wm_client_create(c->w, c->h, c->title);
            if (id < 0) return -12;
            f->wm = id;
            { extern void wm_client_set_app(int, int, const char *); wm_client_set_app(id, proc_current()->pid, ""); }
            return 0;
        }
        if ((req & 0xFFFFu) == WM_PRESENT) { if (f->wm >= 0) wm_client_present(f->wm); return 0; }
        if ((req & 0xFFFFu) == 0x5702) {                     /* WM_SET_TITLE: char[64] */
            extern void wm_client_set_title(int, const char *);
            if (f->wm < 0 || !arg) return -22;
            char t[64]; scpy(t, (const char *)arg, sizeof t);
            wm_client_set_title(f->wm, t); return 0;
        }
        /* protocol v3 */
        switch (req & 0xFFFFu) {
        case 0x5704: { extern void wm_client_set_flags(int, uint32_t);               /* WM_SET_FLAGS */
            if (f->wm < 0) return -22;
            wm_client_set_flags(f->wm, (uint32_t)(uintptr_t)arg); return 0; }
        case 0x5705: return f->wm;                                                       /* WM_GET_ID */
        case 0x570B: {                                         /* WM_SET_APP_ID {pid, app_id[64]} */
            extern void wm_client_set_app(int, int, const char *);
            if (f->wm < 0 || !arg) return -22;
            const int32_t *v = arg; char id[64]; scpy(id, (const char *)(v + 1), sizeof id);
            wm_client_set_app(f->wm, v[0], id); return 0; }
        case 0x570A: {                                          /* WM_CREATE_EX {w,h,flags,pad,title[64]} */
            extern int wm_client_create_ex(uint32_t, uint32_t, const char *, uint32_t);
            const uint32_t *c = arg;
            if (!c || f->wm >= 0) return -22;
            char t[64]; scpy(t, (const char *)(c + 4), sizeof t);
            int id = wm_client_create_ex(c[0], c[1], t, c[2]);
            if (id < 0) return -12;
            f->wm = id;
            { extern void wm_client_set_app(int, int, const char *); wm_client_set_app(id, proc_current()->pid, ""); }
            return 0; }
        case 0x5706: { extern void wm_client_place(int, int, int, int);                /* WM_PLACE {parent,x,y} */
            if (f->wm < 0 || !arg) return -22;
            const int32_t *v = arg; wm_client_place(f->wm, v[0], v[1], v[2]); return 0; }
        case 0x5707: { extern void wm_client_grab(int, int);                           /* WM_GRAB edges (0 = move) */
            if (f->wm < 0) return -22;
            wm_client_grab(f->wm, (int)(uintptr_t)arg); return 0; }
        case 0x5708: { extern void wm_client_window_op(int, int);                      /* WM_WINDOW_OP */
            if (f->wm < 0) return -22;
            wm_client_window_op(f->wm, (int)(uintptr_t)arg); return 0; }
        case 0x5709: {                                                                   /* WM_SET_CURSOR */
            extern void wm_client_set_cursor(int, uint32_t *, int, int, int, int, int);
            if (f->wm < 0 || !arg) return -22;
            const int32_t *c = arg;                       /* {w,h,hx,hy,hidden,pad, pixels*} */
            int w = c[0], h = c[1];
            if (w < 0 || h < 0 || w > 128 || h > 128) return -22;
            uint32_t *img = 0;
            if (w && h) {
                const uint32_t *src = *(const uint32_t *const *)(c + 6);
                img = kmalloc((uint64_t)w * h * 4);
                if (!img) return -12;
                mcpy(img, src, (uint64_t)w * h * 4);
            }
            wm_client_set_cursor(f->wm, img, w, h, c[2], c[3], c[4]); return 0; }
        }
        if ((req & 0xFFFFu) == 0x5703) {                     /* WM_RESIZE: {w,h} → 1 = mmap again */
            extern int wm_client_resize(int, uint32_t, uint32_t);
            if (f->wm < 0 || !arg) return -22;
            int r = wm_client_resize(f->wm, ((uint32_t *)arg)[0], ((uint32_t *)arg)[1]);
            return r < 0 ? -22 : r;
        }
        return 0;
    }
    return -25;                                       /* -ENOTTY */
}

struct pollfd { int fd; short events, revents; };
static long sys_ppoll(struct pollfd *fds, long n, const int64_t *ts) {
    uint64_t deadline = ts ? g_ticks + (uint64_t)(ts[0] * 100 + ts[1] / 10000000) : ~0ull;
    for (;;) {
        long ready = 0;
        for (long i = 0; i < n; i++) {
            fds[i].revents = 0;
            if (fds[i].fd < 0) continue;
            file_t *f = fd_get(fds[i].fd);
            if (!f) { fds[i].revents = POLLNVAL; ready++; continue; }
            int r = file_poll(f);
            fds[i].revents = (int16_t)(r & (fds[i].events | POLLERR | POLLHUP));
            if (fds[i].revents) ready++;
        }
        if (ready || g_ticks >= deadline) return ready;
        if (signal_pending()) return -4;
        task_wait_event(deadline - g_ticks < 10 ? deadline - g_ticks : 10);
    }
}
static long sys_pselect6(long nfds, uint64_t *rd, uint64_t *wr, uint64_t *ex, const int64_t *ts) {
    uint64_t deadline = ts ? g_ticks + (uint64_t)(ts[0] * 100 + ts[1] / 10000000) : ~0ull;
    uint64_t r0[16] = {0}, w0[16] = {0};
    int words = (int)((nfds + 63) / 64); if (words > 16) words = 16;
    for (int i = 0; i < words; i++) { if (rd) r0[i] = rd[i]; if (wr) w0[i] = wr[i]; }
    if (ex) for (int i = 0; i < words; i++) ex[i] = 0;
    for (;;) {
        long ready = 0;
        for (long fd = 0; fd < nfds && fd < 1024; fd++) {
            uint64_t bit = 1ull << (fd & 63); int w = (int)(fd / 64);
            int want_r = (r0[w] & bit) != 0, want_w = (w0[w] & bit) != 0;
            if (!want_r && !want_w) continue;
            file_t *f = fd_get((int)fd);
            if (!f) return -9;
            int r = file_poll(f);
            if (rd) { if (want_r && (r & (POLLIN | POLLHUP | POLLERR))) { rd[w] |= bit; ready++; } else rd[w] &= ~bit; }
            if (wr) { if (want_w && (r & (POLLOUT | POLLERR))) { wr[w] |= bit; ready++; } else wr[w] &= ~bit; }
        }
        if (ready || g_ticks >= deadline) return ready;
        if (signal_pending()) return -4;
        task_wait_event(deadline - g_ticks < 10 ? deadline - g_ticks : 10);
    }
}

/* ── processes ─────────────────────────────────────────────────────────── */
#define CLONE_VM             0x00000100
#define CLONE_THREAD         0x00010000
#define CLONE_SETTLS         0x00080000
#define CLONE_PARENT_SETTID  0x00100000
#define CLONE_CHILD_CLEARTID 0x00200000
#define CLONE_CHILD_SETTID   0x01000000
extern int  task_create_from_frame(const uint64_t *frame, void *thread, uint64_t **child_frame);
extern void task_start(int id);
extern void thread_set_task(thread_t *, int);

/* clone(flags, stack, ptid, tls, ctid): threads (CLONE_THREAD, shared
 * address space) or processes (fork; CLONE_VM without CLONE_THREAD — vfork,
 * posix_spawn — gets a copied address space, which is semantically safe). */
static long sys_clone(uint64_t *frame, uint64_t flags, uint64_t stack, int32_t *ptid, uint64_t tls, int32_t *ctid) {
    proc_t *parent = proc_current();
    { extern int proc_nproc_exceeded(void); if (proc_nproc_exceeded()) return -11; }   /* RLIMIT_NPROC: EAGAIN */
    if ((flags & CLONE_THREAD) && (flags & CLONE_VM)) {
        thread_t *nt = thread_alloc(parent);
        if (!nt) return -11;
        uint64_t *cf;
        int t = task_create_from_frame(frame, nt, &cf);
        if (t < 0) { extern void thread_discard(thread_t *); thread_discard(nt); parent->nthreads--; return -11; }
        thread_set_task(nt, t);
        nt->sigmask = thread_current()->sigmask;
        { extern void seccomp_inherit(thread_t *, const thread_t *); seccomp_inherit(nt, thread_current()); }
        if (stack) cf[31] = stack;
        if (flags & CLONE_SETTLS) cf[100] = tls;
        if ((flags & CLONE_PARENT_SETTID) && ptid) *ptid = nt->nstid ? nt->nstid : nt->tid;
        if ((flags & CLONE_CHILD_SETTID) && ctid) *ctid = nt->tid;
        if (flags & CLONE_CHILD_CLEARTID) nt->clear_tid = (uint64_t)(uintptr_t)ctid;
        task_start(t);                                /* only now may it run */
        return nt->nstid ? nt->nstid : nt->tid;
    }
    proc_t *c = proc_alloc(parent);
    if (!c) return -11;
    if (flags & 0x200) {                               /* CLONE_FS: root, cwd, umask shared */
        if (!parent->fs_group) parent->fs_group = parent->pid;
        c->fs_group = parent->fs_group;
    }
    { long ne = ns_create(c, parent, (long)flags, 0);  /* CLONE_NEW* */
      if (ne) { proc_free(c); return ne; }
      if (flags & 0x20000000) ns_assign_pid(c); }      /* pid 1 of its new pid namespace */
    c->mm = mm_clone(parent->mm);
    c->fds = fdtab_dup(parent->fds);
    thread_t *ct = c->mm && c->fds ? thread_alloc(c) : 0;
    if (!ct) { if (c->mm) mm_destroy(c->mm); fdtab_free(c->fds); proc_free(c); return -12; }
    ct->sigmask = thread_current()->sigmask;
    { extern void seccomp_inherit(thread_t *, const thread_t *); seccomp_inherit(ct, thread_current()); }
    for (int i = 0; i < 16; i++) ct->comm[i] = thread_current()->comm[i];
    uint64_t *cf;
    int t = task_create_from_frame(frame, ct, &cf);
    if (t < 0) {                                       /* no task slot: undo everything, the thread too */
        extern void thread_discard(thread_t *);
        thread_discard(ct); mm_destroy(c->mm); fdtab_free(c->fds); proc_free(c); return -11;
    }
    thread_set_task(ct, t);
    if (stack) cf[31] = stack;
    if (flags & CLONE_SETTLS) cf[100] = tls;
    if ((flags & CLONE_PARENT_SETTID) && ptid) *ptid = ns_pid_of(parent, c);
    if (flags & CLONE_CHILD_CLEARTID) ct->clear_tid = (uint64_t)(uintptr_t)ctid;
    task_start(t);
    return ns_pid_of(parent, c);                       /* as the parent's pid namespace sees it */
}

static long sys_execve(uint64_t *frame, const char *path, char *const *uargv, char *const *uenvp) {
    proc_t *p = proc_current();
    char abs[256];
    if (!path || !path_resolve(p->cwd, path, abs, sizeof abs)) return -2;
    if (is_proc(abs)) {                               /* /proc/self/exe and friends: their target */
        extern int procfs_readlink(const char *, char *, int);
        char t[256]; int n = procfs_readlink(abs, t, sizeof t - 1);
        if (n > 0 && t[0] == '/') { t[n] = 0; scpy(abs, t, sizeof abs); }
    }

    /* copy argv/envp into kernel memory before the address space goes away */
    char *kargv[257], *kenvp[257]; int ac = 0, ec = 0;
    uint64_t total = 0;
    while (uargv && uargv[ac] && ac < 256) total += (uint64_t)slen(uargv[ac++]) + 1;
    while (uenvp && uenvp[ec] && ec < 256) total += (uint64_t)slen(uenvp[ec++]) + 1;
    char *pool = kmalloc(total + 1);
    if (!pool) return -12;
    char *w = pool;
    for (int i = 0; i < ac; i++) { kargv[i] = w; int n = slen(uargv[i]) + 1; mcpy(w, uargv[i], (uint64_t)n); w += n; }
    for (int i = 0; i < ec; i++) { kenvp[i] = w; int n = slen(uenvp[i]) + 1; mcpy(w, uenvp[i], (uint64_t)n); w += n; }
    kargv[ac] = 0; kenvp[ec] = 0;
    /* the credentials the new image runs with: setuid/setgid files */
    cred_t nc = p->cred;
    { uint16_t fm, fu, fg;
      if (!thread_current()->no_new_privs && vfs2_stat_full(abs, &fm, &fu, &fg, 0)) {   /* no_new_privs: no setuid */
          if (fm & 04000) nc.euid = fu;
          if ((fm & 02010) == 02010) nc.egid = fg;
      }
      nc.suid = nc.euid; nc.sgid = nc.egid; }
    struct mm *nm; uint64_t entry, sp;
    exec_info_t *ei = kmalloc(sizeof *ei);
    if (!ei) { kfree(pool); return -12; }
    long rc = exec_load_path(abs, kargv, kenvp, &nc, &nm, &entry, &sp, ei);
    if (rc) { kfree(ei); kfree(pool); return rc; }
    p->cred = nc;
    caps_for_exec(p);
    const char *base = abs; for (const char *q = abs; *q; q++) if (*q == '/') base = q + 1;
    scpy(p->name, base, sizeof p->name);               /* comm = file name, as Linux */
    proc_set_exec_info(p, ei);                         /* exe: the interpreter, as Linux */
    kfree(ei); kfree(pool);
    struct mm *old = p->mm;
    p->mm = nm;
    task_reload_mm();                                 /* now running on the new image */
    sched_defer_mm_free(old);
    fdtab_cloexec(p->fds);
    for (int i = 0; i < NSIG; i++)                      /* handlers reset, SIG_IGN kept */
        if (p->sigact[i].handler > SIG_IGN) { p->sigact[i].handler = SIG_DFL; p->sigact[i].flags = 0; p->sigact[i].mask = 0; }
    for (int i = 0; i < 102; i++) frame[i] = 0;         /* registers, FP state, TLS */
    frame[31] = sp; frame[32] = entry; frame[33] = 0;   /* EL0t */
    return 0;
}

/* struct rusage (aarch64): two timevals, then 14 longs; times are ticks of 1/100 s. */
static void rusage_fill(uint64_t *ru, uint64_t ut, uint64_t st) {
    for (int i = 0; i < 18; i++) ru[i] = 0;
    ru[0] = ut / 100; ru[1] = (ut % 100) * 10000;
    ru[2] = st / 100; ru[3] = (st % 100) * 10000;
}
static long sys_getrusage(long who, uint64_t *ru) {
    if (!ru) return -14;
    proc_t *me = proc_current();
    uint64_t ut = 0, st = 0;
    if (who == 0) proc_times(me, &ut, &st);                    /* RUSAGE_SELF */
    else if (who == -1) { ut = me->cutime; st = me->cstime; } /* RUSAGE_CHILDREN */
    else if (who == 1) { thread_t *t = thread_current(); if (t) { ut = t->utime; st = t->stime; } }
    else return -22;
    rusage_fill(ru, ut, st);
    return 0;
}

/* wait4 and waitid: `pid` as wait4 takes it; a found child's status goes to
 * *status; with `keep` (WNOWAIT) it stays a zombie for a later wait. */
static long wait_child(long pid, int *status, long options, uint64_t *ru, int keep);
static long sys_wait4(long pid, int *status, long options, uint64_t *ru) {
    return wait_child(pid, status, options, ru, 0);
}
/* waitid(idtype, id, siginfo, options): P_ALL 0, P_PID 1, P_PGID 2. */
static long sys_waitid(long idtype, long id, uint8_t *info, long options, uint64_t *ru) {
    if (!(options & 4)) return -22;                    /* only WEXITED is reported */
    long pid = idtype == 0 ? -1 : idtype == 1 ? id : idtype == 2 ? (id ? -id : 0) : -9999;
    if (pid == -9999 || (idtype == 1 && id <= 0)) return -22;
    int st = 0;
    long r = wait_child(pid, &st, options & 1, ru, (options & 0x1000000) != 0);
    if (r < 0) return r;
    if (info) {
        for (int i = 0; i < 128; i++) info[i] = 0;
        if (r > 0) {
            *(int32_t *)(info + 0) = 17;                   /* si_signo = SIGCHLD */
            int sig = st & 0x7F;
            *(int32_t *)(info + 8) = sig ? ((st & 0x80) ? 3 : 2) : 1;   /* CLD_DUMPED/KILLED/EXITED */
            *(int32_t *)(info + 16) = (int32_t)r;          /* si_pid */
            *(int32_t *)(info + 24) = sig ? sig : (st >> 8) & 0xFF;      /* si_status */
        }
    }
    return 0;
}
static long wait_child(long pid, int *status, long options, uint64_t *ru, int keep) {
    proc_t *me = proc_current();
    extern void sched_reap(void);
    sched_reap();
    for (;;) {
        int have_child = 0;
        proc_t *zombie = 0;
        extern proc_t *proc_iter(int idx);
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *c = proc_iter(i);
            if (!c || c->ppid != me->pid || c->state == P_REAPED) continue;
            if (pid > 0 && c != ns_find_pid(me, (int)pid)) continue;
            if (pid == 0 && c->pgid != me->pgid) continue;
            if (pid < -1 && c->pgid != -pid) continue;
            have_child = 1;
            if (c->state == P_ZOMBIE) { zombie = c; break; }
        }
        if (zombie) {
            int cpid = ns_pid_of(me, zombie) ? ns_pid_of(me, zombie) : zombie->pid;
            int zst = zombie->status;
            uint64_t ut = zombie->utime + zombie->cutime, stt = zombie->stime + zombie->cstime;
            if (!keep) {
                /* Claim it before touching user memory: a fault there may sleep,
                 * and another thread of this process may be waiting too. */
                if (!proc_claim_zombie(zombie)) continue;
                me->cutime += ut; me->cstime += stt;            /* rusage of children */
                proc_free(zombie);
            }
            if (status) *status = zst;
            if (ru) rusage_fill(ru, ut, stt);
            return cpid;
        }
        if (!have_child) return -10;                  /* -ECHILD */
        if (options & 1) return 0;                    /* WNOHANG */
        if (signal_pending()) return -4;
        task_wait_event(10);
    }
}

/* ── sockets ───────────────────────────────────────────────────────────── */
static inline uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t sa_ip(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void ip_to_sa(uint32_t ip, uint8_t *p) { p[0] = (uint8_t)(ip >> 24); p[1] = (uint8_t)(ip >> 16); p[2] = (uint8_t)(ip >> 8); p[3] = (uint8_t)ip; }
extern long unix_socket(long), unix_socketpair(long, int *), unix_bind(file_t *, const uint8_t *, long),
            unix_listen(file_t *, long), unix_connect(file_t *, const uint8_t *, long),
            unix_accept(file_t *, uint8_t *, uint32_t *, long), unix_getname(file_t *, uint8_t *, uint32_t *, int),
            unix_sendto(file_t *, const uint8_t *, long, long, const uint8_t *, long),
            unix_recvfrom(file_t *, uint8_t *, long, long, uint8_t *, uint32_t *),
            unix_getsockopt(file_t *, long, long, uint8_t *, uint32_t *), unix_shutdown(file_t *, long);
struct msghdr;
extern long unix_sendmsg(file_t *, const struct msghdr *, long), unix_recvmsg(file_t *, struct msghdr *, long);
static file_t *unix_fd(long fd) { file_t *f = fd_get((int)fd); return (f && f->kind == F_UNIX) ? f : 0; }
static file_t *nl_fd(long fd) { file_t *f = fd_get((int)fd); return (f && f->kind == F_NETLINK) ? f : 0; }
extern long netlink_bind(file_t *, const uint8_t *, long), netlink_getname(file_t *, uint8_t *, uint32_t *, int),
            netlink_sendto(file_t *, const uint8_t *, long, long, const uint8_t *, long),
            netlink_recvfrom(file_t *, uint8_t *, long, long, uint8_t *, uint32_t *);
struct msghdr;
extern long netlink_sendmsg(file_t *, const struct msghdr *, long), netlink_recvmsg(file_t *, struct msghdr *, long);

extern int      tcp_socket(void), tcp_bind(int, uint32_t, uint16_t), tcp_listen(int, int), tcp_accept(int),
                tcp_connect(int, uint32_t, uint16_t), tcp_connecting(int), tcp_connected(int), tcp_sockerr(int),
                tcp_shutdown(int, int), tcp_rx_avail(int);
extern void     tcp_names(int, uint32_t *, uint16_t *, uint32_t *, uint16_t *);
extern long     tcp_file_recv(file_t *, uint8_t *, long, long), tcp_file_send(file_t *, const uint8_t *, long, long);
extern int      net_udp_socket(void), net_udp_bind(int, uint16_t);
extern uint16_t net_udp_port(int);
extern int      net_udp_send(int, uint32_t, uint16_t, const uint8_t *, uint32_t);
extern int      net_udp_recv_from(int, uint8_t *, uint32_t, uint32_t *, uint16_t *, uint32_t *, int);
static long sys_socket(long domain, long type, long proto) {
    (void)proto;
    if (domain == 1) return unix_socket(type);        /* AF_UNIX */
    if (domain == 16) { extern long netlink_socket(long, long); return netlink_socket(type, proto); }   /* AF_NETLINK */
    if (domain != 2) return -97;                      /* AF_INET; AF_INET6 → -EAFNOSUPPORT */
    file_t *f = file_new(((type & 0xF) == 2) ? F_UDP : F_TCP);
    if (!f) return -12;
    f->mode = 0140777; f->flags = 2 | (int)(type & 04000);
    if (f->kind == F_UDP && (f->conn = net_udp_socket()) < 0) { long e = f->conn; f->conn = -1; file_put(f); return e; }
    if (f->kind == F_TCP && (f->conn = tcp_socket()) < 0) { long e = f->conn; f->conn = -1; file_put(f); return e; }
    int fd = fd_install(proc_current(), f, 0, (type & 02000000) != 0);
    if (fd < 0) file_put(f);
    return fd;
}
static long sys_connect(long fd, const uint8_t *sa, long len) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (proc_current()->ns.net && (f->kind == F_TCP || f->kind == F_UDP)) return -101;   /* a net namespace without interfaces */
    if (f->kind != F_TCP && f->kind != F_UDP) return -88;
    if (len < 8) return -22;
    if (be16(sa) == 0 && sa[0] == 0) return 0;          /* AF_UNSPEC: dissolve (UDP) */
    f->dport = be16(sa + 2); f->dip = sa_ip(sa + 4);
    if (f->kind == F_UDP) return 0;
    long r = tcp_connect(f->conn, f->dip, f->dport);
    if (r != -115) return r;
    if (f->flags & 04000) return -115;                   /* O_NONBLOCK: poll for POLLOUT */
    while (tcp_connecting(f->conn)) {
        if (signal_pending()) return -4;
        task_wait_event(10);
    }
    if (tcp_connected(f->conn)) return 0;
    int e = tcp_sockerr(f->conn);
    return e ? -e : -111;
}
/* ── UDP: one datagram per call, with its own source address ──────────── */
static void sa_in(uint8_t *sa, uint32_t ip, uint16_t port, uint32_t *len) {
    if (!sa) return;
    for (int i = 0; i < 16; i++) sa[i] = 0;
    sa[0] = 2; sa[2] = (uint8_t)(port >> 8); sa[3] = (uint8_t)port; ip_to_sa(ip, sa + 4);
    if (len) *len = 16;
}
static long udp_recv(file_t *f, uint8_t *buf, long len, long flags, uint32_t *src, uint16_t *sport, uint32_t *full) {
    for (;;) {
        int r = net_udp_recv_from(f->conn, buf, (uint32_t)len, src, sport, full, (flags & 2) != 0);   /* MSG_PEEK */
        if (r != -11) return r;
        if ((f->flags & 04000) || (flags & 0x40)) return -11;           /* O_NONBLOCK, MSG_DONTWAIT */
        if (signal_pending()) return -4;
        task_wait_event(10);
    }
}
static long udp_send(file_t *f, const uint8_t *buf, long len, const uint8_t *dst, long dlen) {
    if (proc_current()->ns.net) return -101;                             /* -ENETUNREACH */
    uint32_t ip = f->dip; uint16_t port = f->dport;
    if (dst && dlen >= 8) { port = be16(dst + 2); ip = sa_ip(dst + 4); }
    if (!ip && !port) return -89;                                       /* -EDESTADDRREQ */
    long r = net_udp_send(f->conn, ip, port, buf, (uint32_t)len);
    task_wake_events();                                                  /* loopback readers */
    return r;
}
/* accept/accept4 on a listening TCP socket. */
/* tkill/tgkill: a thread id as the caller's pid namespace knows it. */
static int ns_real_tid(proc_t *p, int v) {
    if (!p->ns.pid) return v;
    for (int i = 0; i < MAX_THREADS; i++) {
        thread_t *t = thread_iter(i);
        if (!t || t->proc->ns.pid != p->ns.pid) continue;
        if ((t->tid == t->proc->pid ? t->proc->nspid : t->nstid) == v) return t->tid;
    }
    return -1;
}
static long sys_tcp_accept(file_t *s, uint8_t *sa, uint32_t *salen, long flags) {
    int c;
    for (;;) {
        c = tcp_accept(s->conn);
        if (c != -11) break;
        if (s->flags & 04000) return -11;
        if (signal_pending()) return -4;
        task_wait_event(10);
    }
    if (c < 0) return c;
    file_t *nf = file_new(F_TCP);
    if (!nf) { extern void tcp_close(int); tcp_close(c); return -12; }
    nf->conn = c; nf->mode = 0140777; nf->flags = 2 | (int)(flags & 04000);
    uint32_t rip; uint16_t rp; tcp_names(c, 0, 0, &rip, &rp);
    nf->dip = rip; nf->dport = rp;
    int fd = fd_install(proc_current(), nf, 0, (flags & 02000000) != 0);
    if (fd < 0) { file_put(nf); return fd; }
    if (sa) sa_in(sa, rip, rp, salen);
    return fd;
}
static long sys_sendto(long fd, const uint8_t *buf, long len, long flags, const uint8_t *dst, long dlen) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind == F_UDP) return udp_send(f, buf, len, dst, dlen);
    if (f->kind == F_TCP) return tcp_file_send(f, buf, len, flags);
    if (dst && dlen >= 8) { f->dport = be16(dst + 2); f->dip = sa_ip(dst + 4); }
    return file_write(f, buf, len);
}
static long sys_recvfrom(long fd, uint8_t *buf, long len, long flags, uint8_t *src, uint32_t *slen_) {
    file_t *f = fd_get((int)fd); if (!f) return -9;
    if (f->kind == F_UDP) {
        uint32_t ip; uint16_t port; uint32_t full;
        long n = udp_recv(f, buf, len, flags, &ip, &port, &full);
        if (n >= 0) { sa_in(src, ip, port, slen_); if (flags & 0x20) n = full; }   /* MSG_TRUNC */
        return n;
    }
    if (f->kind == F_TCP) {
        long n = tcp_file_recv(f, buf, len, flags);
        if (n >= 0 && src) { uint32_t rip; uint16_t rp; tcp_names(f->conn, 0, 0, &rip, &rp); sa_in(src, rip, rp, slen_); }
        return n;
    }
    long n = file_read(f, buf, len);
    if (n > 0 && src) { src[0] = 2; src[1] = 0; src[2] = (uint8_t)(f->dport >> 8); src[3] = (uint8_t)f->dport; ip_to_sa(f->dip, src + 4); if (slen_) *slen_ = 16; }
    return n;
}
struct msghdr { void *name; uint32_t namelen; struct iovec *iov; uint64_t iovlen; void *ctl; uint64_t ctllen; int flags; };
static long sys_sendmsg(long fd, const struct msghdr *m, long flags) {
    file_t *f = fd_get((int)fd); if (!f || !m) return -9;
    if (f->kind == F_UDP) {                                              /* the iovecs form one datagram */
        uint8_t d[1472]; uint64_t tot = 0;
        for (uint64_t v = 0; v < m->iovlen; v++) {
            if (tot + m->iov[v].len > sizeof d) return -90;              /* -EMSGSIZE */
            mcpy(d + tot, m->iov[v].base, m->iov[v].len); tot += m->iov[v].len;
        }
        return udp_send(f, d, (long)tot, m->name, m->name ? m->namelen : 0);
    }
    if (f->kind == F_TCP) {
        long tot = 0;
        for (uint64_t v = 0; v < m->iovlen; v++) {
            long n = tcp_file_send(f, m->iov[v].base, (long)m->iov[v].len, flags);
            if (n < 0) return tot ? tot : n;
            tot += n;
            if ((uint64_t)n < m->iov[v].len) break;
        }
        return tot;
    }
    if (m->name && m->namelen >= 8) { const uint8_t *d = m->name; f->dport = be16(d + 2); f->dip = sa_ip(d + 4); }
    long tot = 0;
    for (uint64_t v = 0; v < m->iovlen; v++) { long n = file_write(f, m->iov[v].base, (long)m->iov[v].len); if (n < 0) return n; tot += n; }
    return tot;
}
static long sys_recvmsg(long fd, struct msghdr *m, long flags) {
    file_t *f = fd_get((int)fd); if (!f || !m || !m->iovlen) return -9;
    if (f->kind == F_UDP) {
        uint8_t d[1472]; uint32_t ip, full; uint16_t port;
        long n = udp_recv(f, d, sizeof d, flags, &ip, &port, &full);
        if (n < 0) return n;
        uint64_t off = 0;
        for (uint64_t v = 0; v < m->iovlen && off < (uint64_t)n; v++) {
            uint64_t k = m->iov[v].len; if (k > (uint64_t)n - off) k = (uint64_t)n - off;
            mcpy(m->iov[v].base, d + off, k); off += k;
        }
        if (m->name) sa_in(m->name, ip, port, &m->namelen);
        m->ctllen = 0;
        m->flags = full > off ? 0x20 : 0;                                /* MSG_TRUNC */
        return (flags & 0x20) ? (long)full : (long)off;
    }
    if (f->kind == F_TCP) {                                              /* scatter into the iovecs */
        long tot = 0;
        for (uint64_t v = 0; v < m->iovlen; v++) {
            if (!m->iov[v].len) continue;
            long n = tcp_file_recv(f, m->iov[v].base, (long)m->iov[v].len, tot ? (flags | 0x40) : flags);
            if (n < 0) { if (tot) break; return n; }
            tot += n;
            if (n == 0 || (uint64_t)n < m->iov[v].len) break;
        }
        if (m->name) { uint32_t rip; uint16_t rp; tcp_names(f->conn, 0, 0, &rip, &rp); sa_in(m->name, rip, rp, &m->namelen); }
        m->ctllen = 0; m->flags = 0;
        return tot;
    }
    long n = file_read(f, m->iov[0].base, (long)m->iov[0].len);
    if (n > 0 && m->name) { uint8_t *sa = m->name; sa[0] = 2; sa[1] = 0; sa[2] = (uint8_t)(f->dport >> 8); sa[3] = (uint8_t)f->dport; ip_to_sa(f->dip, sa + 4); m->namelen = 16; }
    return n;
}


/* ── permissions, statfs, memfd ───────────────────────────────────────── */
extern int  vfs2_chmod(const char *, uint16_t);
extern int  vfs2_chown(const char *, uint16_t, uint16_t);
extern long file_resize(file_t *, uint64_t);
extern uint32_t ext2_block_size(void), ext2_blocks_count(void), ext2_free_blocks(void);
static long ns_err(int r) { return r == 1 ? 0 : r == 0 ? -2 : -1; }
static long do_chmod(const char *abs, long mode) {
    if (!abs[0]) return 0;                                /* memfd and friends */
    uint16_t m0, u0, g0;
    if (!vfs2_stat_full(abs, &m0, &u0, &g0, 0)) return -2;
    long se = cred_path_search(abs); if (se) return se;
    const cred_t *c = cred_cur();
    if (c->euid && c->euid != u0) return -1;              /* -EPERM: owner or root */
    int r = vfs2_chmod(abs, (uint16_t)(mode & 07777));
    if (g_inotify_active) fsnotify(abs, 0, FSN_ATTRIB, 0, (m0 & 0170000) == 0040000, 0);
    return r == 0 ? 0 : ns_err(r);                       /* not on ext2: accepted */
}
extern int vfs2_lchown(const char *, uint16_t, uint16_t);
static long do_chown(const char *abs, long uid, long gid, int nofollow) {
    if (!abs[0]) return 0;
    uint16_t m, u, g; uint32_t sz;
    if (!(nofollow ? vfs2_lstat(abs, &m, &u, &g, &sz) : vfs2_stat_full(abs, &m, &u, &g, &sz))) return -2;
    long se = cred_path_search(abs); if (se) return se;
    const cred_t *c = cred_cur();
    if (c->euid) {                                        /* only root gives files away; the */
        if ((int)uid != -1 && (uint32_t)uid != u) return -1;   /* owner may change the group to */
        if (c->euid != u) return -1;                      /* one of its own                 */
        if ((int)gid != -1 && (uint32_t)gid != c->egid) {
            int in = 0; for (int i = 0; i < c->ngroups; i++) if (c->groups[i] == (uint32_t)gid) in = 1;
            if (!in) return -1;
        }
    }
    if ((int)uid != -1) u = (uint16_t)uid;
    if ((int)gid != -1) g = (uint16_t)gid;
    int r = nofollow ? vfs2_lchown(abs, u, g) : vfs2_chown(abs, u, g);
    if (g_inotify_active) fsnotify(abs, 0, FSN_ATTRIB, 0, (m & 0170000) == 0040000, 0);
    return r == 0 ? 0 : ns_err(r);
}
static const char *fd_path(long fd, long *err) {
    file_t *f = fd_get((int)fd); if (!f) { *err = -9; return 0; }
    *err = 0;
    return (f->kind == F_REG || f->kind == F_DIR) ? f->path : "";
}
static long sys_fchmod(long fd, long mode) {
    long e; const char *p = fd_path(fd, &e); if (!p) return e;
    file_t *f = fd_get((int)fd);
    if (p[0]) f->mode = (uint16_t)((f->mode & 0xF000) | (mode & 07777));
    return do_chmod(p, mode);
}
extern int unix_path_bound(const char *), unix_path_chmod(const char *, uint32_t, uint32_t), unix_path_chown(const char *, long, long, uint32_t);
static long sys_fchmodat(long dirfd, const char *path, long mode) {
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    if (unix_path_bound(abs)) return unix_path_chmod(abs, (uint32_t)mode, proc_current()->cred.euid);   /* a socket */
    return do_chmod(abs, mode);
}
static long sys_fchown(long fd, long uid, long gid) {
    long e; const char *p = fd_path(fd, &e); if (!p) return e;
    return do_chown(p, uid, gid, 0);
}
static long sys_fchownat(long dirfd, const char *path, long uid, long gid, long flags) {
    if (path && !path[0] && (flags & 0x1000)) return sys_fchown(dirfd, uid, gid);   /* AT_EMPTY_PATH */
    char abs[256]; int e = at_path(dirfd, path, abs); if (e) return e;
    if (unix_path_bound(abs)) return unix_path_chown(abs, uid, gid, proc_current()->cred.euid);
    return do_chown(abs, uid, gid, (flags & 0x100) != 0);                        /* AT_SYMLINK_NOFOLLOW */
}
/* struct statfs (AArch64): type bsize blocks bfree bavail files ffree fsid
 * namelen frsize flags spare[4] — 15 words. */
static long sys_statfs_fill(uint64_t *st) {
    if (!st) return -14;
    for (int i = 0; i < 15; i++) st[i] = 0;
    uint64_t bs = ext2_block_size() ? ext2_block_size() : 4096;
    st[0] = 0xEF53;                                       /* EXT2_SUPER_MAGIC */
    st[1] = bs; st[2] = ext2_blocks_count(); st[3] = st[4] = ext2_free_blocks();
    st[5] = 65536; st[6] = 32768;
    st[8] = 255; st[9] = bs;
    return 0;
}

/* ── mmap ──────────────────────────────────────────────────────────────── */
extern void mm_sync_icache_mapped(uint64_t, uint64_t);
extern void *user_mmap_shm(uint64_t addr, uint64_t len, int flags, void *obj, uint64_t off);
#define MAP_SHARED 0x01
#define MAP_ANON   0x20
extern void *user_mmap_prot(uint64_t, uint64_t, int, int);
extern void *user_mmap_shm_prot(uint64_t, uint64_t, int, void *, uint64_t, int);
extern void *user_mmap_file(uint64_t, uint64_t, int, int, void *, uint64_t, int);
static long sys_mmap_nl(uint64_t addr, uint64_t len, long prot, long flags, long fd, uint64_t off);
/* mmap checks the range and maps it as one step: no other thread in between */
static long sys_mmap(uint64_t addr, uint64_t len, long prot, long flags, long fd, uint64_t off) {
    extern void mm_lock_current(void), mm_unlock_current(void);
    mm_lock_current();
    long r = sys_mmap_nl(addr, len, prot, flags, fd, off);
    mm_unlock_current();
    return r;
}
static long sys_mmap_nl(uint64_t addr, uint64_t len, long prot, long flags, long fd, uint64_t off) {
    if (!len) return -22;
    if (off & 4095) return -22;
    {   /* where: MAP_FIXED_NOREPLACE maps exactly there or fails; a plain address is
         * a hint, taken when that range is free (Wine places PE images this way) */
        extern int user_range_state(uint64_t, uint64_t);
        uint64_t rl = (len + 4095) & ~4095ull;
        if (flags & 0x100000) {                                  /* MAP_FIXED_NOREPLACE */
            if (addr & 4095) return -22;
            int st = user_range_state(addr, rl);
            if (st < 0) return -12;                              /* -ENOMEM: not in user space */
            if (st == 0) return -17;                             /* -EEXIST */
            flags |= 0x10;                                       /* MAP_FIXED */
        } else if (addr && !(flags & 0x10)) {
            uint64_t a = addr & ~4095ull;
            if (user_range_state(a, rl) == 1) { addr = a; flags |= 0x10; }
            else addr = 0;
        }
    }
    int pr = (int)(prot & 7), shared = (flags & MAP_SHARED) != 0;
    if (!(flags & MAP_ANON) && fd >= 0) {
        file_t *f = fd_get((int)fd); if (!f) return -9;
        if (f->kind == F_WM) {
            if (f->wm < 0) return -22;
            uint64_t va = proc_map_phys(wm_client_phys(f->wm), wm_client_bufsize(f->wm));
            return va ? (long)va : -12;
        }
        if ((f->flags & 3) == 1) return -13;                     /* write-only descriptor */
        if (shared && (pr & 2) && (f->flags & 3) == 0 && f->kind != F_SHM) return -13;   /* shared writes need O_RDWR */
        if (f->kind == F_SHM) {          /* the object's frames: shared, or copy-on-write (MAP_PRIVATE) */
            void *p = user_mmap_shm_prot(addr, len, shared ? (int)flags & ~2 : (int)flags | 2, f->priv, off, pr);
            return p ? (long)(uintptr_t)p : -12;
        }
        if (f->kind == F_REG && f->vn) {                         /* the page cache, shared or COW */
            void *p = user_mmap_file(addr, len, (int)flags, pr, f->vn, off, shared);
            if (!p) return -12;
            if (shared && (pr & 2)) { extern void vnode_mark_dirty(void *); vnode_mark_dirty(f->vn); }
            extern void mm_name_range(uint64_t, uint64_t, const char *);
            mm_name_range((uint64_t)(uintptr_t)p, (uint64_t)(uintptr_t)p + len, f->path);   /* /proc/<pid>/maps */
            return (long)(uintptr_t)p;
        }
        if (f->kind != F_REG && f->kind != F_TEXT) return -19;
        /* other files (/proc text): a copy */
        uint8_t *p = user_mmap_prot(addr, len, (int)flags, 3);
        if (!p) return -12;
        for (uint64_t i = 0; i < len && off + i < f->size; i++) p[i] = f->data[off + i];
        if (pr != 3) { extern long user_mprotect(uint64_t, uint64_t, int); user_mprotect((uint64_t)(uintptr_t)p, len, pr); }
        return (long)(uintptr_t)p;
    }
    if (shared) {                                                /* shared anonymous memory */
        void *o = mobj_new(len);
        if (!o) return -12;
        void *p = user_mmap_shm_prot(addr, len, (int)flags, o, 0, pr);
        mobj_put(o);                                             /* the mapping holds it */
        return p ? (long)(uintptr_t)p : -12;
    }
    void *p = user_mmap_prot(addr, len, (int)flags, pr);
    return p ? (long)(uintptr_t)p : -12;
}

/* ── misc ──────────────────────────────────────────────────────────────── */
static long sys_uname(char *u) {
    static const char *f[6] = { "Linux", "hyena", "6.1.0-hyenaos", "#1 SMP HyenaOS 0.9", "aarch64", "(none)" };
    for (int i = 0; i < 6; i++) scpy(u + i * 65, f[i], 65);
    return 0;
}
/* CLOCK_REALTIME: the monotonic counter plus an offset fixed when the wall
 * clock was last set (RTC at boot, NTP) — so it never jumps backwards
 * between two settings, unlike seconds and fractions taken from two clocks. */
static uint64_t mono_ns_now(void) {
    uint64_t c, fq; __asm__ volatile("mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(c), "=r"(fq));
    return (c / fq) * 1000000000ull + (c % fq) * 1000000000ull / fq;
}
uint64_t clock_realtime_ns(void) {
    static uint64_t anchor_wall = ~0ull, anchor_tick, offset;
    uint64_t mono = mono_ns_now();
    if (g_wall_time != anchor_wall || g_wall_tick != anchor_tick) {
        anchor_wall = g_wall_time; anchor_tick = g_wall_tick;
        uint64_t since = (uint64_t)(uint32_t)(timer_ticks - g_wall_tick) * 10000000ull;   /* ns since set */
        offset = g_wall_time * 1000000000ull - (mono - since);
    }
    return mono + offset;
}
uint64_t clock_realtime_s(void) { return clock_realtime_ns() / 1000000000ull; }
static long sys_clock_gettime(long clk, int64_t *ts) {
    if (!ts) return -14;
    uint64_t c, fq; __asm__ volatile("mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(c), "=r"(fq));
    uint64_t ns_mono = (c / fq) * 1000000000ull + (c % fq) * 1000000000ull / fq;
    if (clk == 0 || clk == 5 || clk == 8 || clk == 11) { uint64_t r = clock_realtime_ns(); ts[0] = (int64_t)(r / 1000000000ull); ts[1] = (int64_t)(r % 1000000000ull); }
    else { ts[0] = (int64_t)(ns_mono / 1000000000ull); ts[1] = (int64_t)(ns_mono % 1000000000ull); }
    return 0;
}
static long sys_sysinfo(uint64_t *si) {
    extern uint64_t pmm_get_total(void), pmm_get_free(void);
    for (int i = 0; i < 14; i++) si[i] = 0;
    si[0] = g_ticks / 100;                            /* uptime */
    si[4] = pmm_get_total() * 4096; si[5] = pmm_get_free() * 4096;
    ((uint16_t *)&si[10])[0] = 32;                    /* procs (approx) */
    ((uint32_t *)si)[26] = 1;                         /* mem_unit */
    return 0;
}

static long syscall_dispatch_inner(uint64_t *f) {
    long nr = (long)f[8];
    long a0 = (long)f[0], a1 = (long)f[1], a2 = (long)f[2], a3 = (long)f[3], a4 = (long)f[4], a5 = (long)f[5];
    proc_t *p = proc_current();
    if (!p) return -38;
    switch (nr) {
    case 17:  return sys_getcwd((char *)a0, a1);
    case 23:  { file_t *x = fd_get((int)a0); if (!x) return -9; int n = fd_install(p, file_get(x), 0, 0); if (n < 0) file_put(x); return n; }
    case 24:  return sys_dup3(a0, a1, a2);
    case 25:  return sys_fcntl(a0, a1, a2);
    case 29:  return sys_ioctl(a0, (unsigned long)a1, (void *)a2);
    case 34:  return sys_mkdirat(a0, (const char *)a1, a2);
    case 35:  return sys_unlinkat(a0, (const char *)a1, a2);
    case 36:  return sys_symlinkat((const char *)a0, a1, (const char *)a2);
    case 37:  return sys_linkat(a0, (const char *)a1, a2, (const char *)a3);
    case 38: case 276: return sys_renameat(a0, (const char *)a1, a2, (const char *)a3);
    case 46: {                                                                   /* ftruncate */
        file_t *x = fd_get((int)a0); long r = file_resize(x, (uint64_t)a1);
        if (!r && x && g_inotify_active && x->kind == F_REG) fsnotify(x->path, x->vn ? x->vn->ino : 0, FSN_MODIFY, 0, 0, 0);
        return r; }
    case 47:  { file_t *x = fd_get((int)a0); if (!x) return -9; if (a1 & ~1L) return -95;   /* fallocate */
                if (x->kind != F_REG && x->kind != F_SHM) return -19;
                uint64_t e = (uint64_t)a2 + (uint64_t)a3;
                uint64_t cur = x->kind == F_SHM ? mobj_size(x->priv) : x->size;
                return (a1 & 1) || e <= cur ? 0 : file_resize(x, e); }
    case 32:  return fd_get((int)a0) ? 0 : -9;          /* flock: one user, locks always granted */
    case 43:  { char abs[256]; int e = at_path(AT_FDCWD, (const char *)a0, abs); if (e) return e;
                uint16_t m; if (!vfs2_stat_full(abs, &m, 0, 0, 0)) return -2;
                return sys_statfs_fill((uint64_t *)a1); }
    case 44:  return fd_get((int)a0) ? sys_statfs_fill((uint64_t *)a1) : -9;
    case 48:  return sys_faccessat(a0, (const char *)a1, a2);
    case 439: return sys_faccessat(a0, (const char *)a1, a2);      /* faccessat2 */
    case 49:  return sys_chdir((const char *)a0);
    case 50:  return sys_fchdir(a0);
    case 52:  return sys_fchmod(a0, a1);
    case 53:  return sys_fchmodat(a0, (const char *)a1, a2);
    case 54:  return sys_fchownat(a0, (const char *)a1, a2, a3, a4);
    case 55:  return sys_fchown(a0, a1, a2);
    case 279: return shm_memfd((const char *)a0, a1);         /* memfd_create */
    case 56:  return sys_openat(a0, (const char *)a1, a2, a3);
    case 57:  return sys_close(a0);
    case 59:  return sys_pipe2((int *)a0, a1);
    case 61:  return sys_getdents64(a0, (uint8_t *)a1, a2);
    case 62:  return sys_lseek(a0, a1, a2);
    case 63:  return sys_read(a0, (uint8_t *)a1, a2);
    case 64:  return sys_write(a0, (const uint8_t *)a1, a2);
    case 65:  return sys_readv(a0, (struct iovec *)a1, a2);
    case 66:  return sys_writev(a0, (const struct iovec *)a1, a2);
    case 67:  return sys_pread(a0, (uint8_t *)a1, a2, a3);
    case 68:  return sys_pwrite(a0, (const uint8_t *)a1, a2, a3);
    case 71: {                                        /* sendfile(out, in, off*, count) */
        file_t *in = fd_get((int)a1), *out = fd_get((int)a0);
        if (!in || !out) return -9;
        int64_t *offp = (int64_t *)a2; uint64_t save = in->off;
        if (offp) in->off = (uint64_t)*offp;
        uint8_t *tmp = kmalloc(65536); if (!tmp) return -12;
        long done = 0;
        while (done < a3) {
            long want = a3 - done; if (want > 65536) want = 65536;
            long r = file_read(in, tmp, want);
            if (r <= 0) { if (r < 0 && !done) done = r; break; }
            long w = file_write(out, tmp, r);
            if (w < 0) { if (!done) done = w; break; }
            done += w;
            if (w < r) break;
        }
        kfree(tmp);
        if (offp) { *offp = (int64_t)in->off; in->off = save; }
        return done;
    }
    case 72:  return sys_pselect6(a0, (uint64_t *)a1, (uint64_t *)a2, (uint64_t *)a3, (const int64_t *)a4);
    case 73: {
        thread_t *t = thread_current(); uint64_t old = t->sigmask;
        if (a3) t->sigmask = *(const uint64_t *)a3 & ~(SIGBIT(9) | SIGBIT(19));
        long r = sys_ppoll((struct pollfd *)a0, a1, (const int64_t *)a2);
        if (a3) { if (r == -4) { t->saved_mask = old; t->has_saved_mask = 1; } else t->sigmask = old; }
        return r;
    }
    case 78:  return sys_readlinkat(a0, (const char *)a1, (char *)a2, a3);
    case 79:  return sys_fstatat(a0, (const char *)a1, (uint8_t *)a2, a3);
    case 80:  return sys_fstat(a0, (uint8_t *)a1);
    case 5: case 6: case 7: case 8: case 9: case 10:      /* set/get xattr (path, link, fd) */
    case 11: case 12: case 13: case 14: case 15: case 16:   /* list/remove xattr */
        return -95;                                       /* ext2 here has no extended attributes */
    case 282: return -38;                               /* userfaultfd: not built in (callers fall back) */
    case 92: {                                          /* personality: query (0xffffffff) or set */
        proc_t *p = proc_current(); if (!p) return 0;
        uint32_t old = p->persona;
        if ((uint32_t)a0 != 0xFFFFFFFFu) {
            if (((uint32_t)a0 & 0xFF) != 0) return -22;       /* only PER_LINUX (0) runs here */
            p->persona = (uint32_t)a0;
        }
        return old;
    }
    case 194: { extern long sysv_shmget(long, uint64_t, long); return sysv_shmget(a0, (uint64_t)a1, a2); }
    case 195: { extern long sysv_shmctl(long, long, uint8_t *); return sysv_shmctl(a0, a1, (uint8_t *)a2); }
    case 196: { extern long sysv_shmat(long, uint64_t, long); return sysv_shmat(a0, (uint64_t)a1, a2); }
    case 197: { extern long sysv_shmdt(uint64_t); return sysv_shmdt((uint64_t)a0); }
    case 291: return sys_statx(a0, (const char *)a1, a2, (uint32_t)a3, (uint8_t *)a4);
    case 81: vnode_sync_all(); return 0;               /* sync */
    case 82: case 83: {                                /* fsync, fdatasync: to disk now */
        file_t *x = fd_get((int)a0); if (!x) return -9;
        if (x->kind == F_REG && x->vn) { long e = vnode_sync_path(x->vn->path); if (e) return e; }
        return 0; }
    case 88:  return sys_utimensat(a0, (const char *)a1, (const int64_t *)a2, a3);
    case 93:  thread_exit((int)a0); return 0;          /* exit: this thread       */
    case 94:  proc_exit((int)a0, 0); return 0;         /* exit_group              */
    case 96:  thread_current()->clear_tid = (uint64_t)a0; return thread_current()->tid;   /* set_tid_address */
    case 98: { extern long sys_futex(uint64_t, int, int32_t, const int64_t *, uint64_t, int32_t);
               return sys_futex((uint64_t)a0, (int)a1, (int32_t)a2, (const int64_t *)a3, (uint64_t)a4, (int32_t)a5); }
    case 99:  return 0;                               /* set_robust_list */
    case 101: case 115: {                             /* nanosleep / clock_nanosleep */
        /* clock_nanosleep(clock, flags, req, rem): with TIMER_ABSTIME `req` is a
         * time on that clock, otherwise a duration; nanosleep(req, rem) is the
         * relative CLOCK_MONOTONIC case.  rem gets what is left on EINTR. */
        long clk = nr == 101 ? 1 : a0;
        int abs = nr == 115 && (a1 & 1);
        const int64_t *ts = (const int64_t *)(nr == 101 ? a0 : a2);
        int64_t *rem = (int64_t *)(nr == 101 ? a1 : a3);
        if (!ts) return -14;
        if (ts[1] < 0 || ts[1] >= 1000000000 || ts[0] < 0) return -22;
        int realtime = clk == 0 || clk == 8 || clk == 11;      /* REALTIME, *_ALARM, TAI */
        if (!realtime && clk != 1 && clk != 4 && clk != 7 && clk != 9) return nr == 115 ? -95 : -22;   /* CPU-time clocks */
        uint64_t req = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1];
        uint64_t now = realtime ? clock_realtime_ns() : mono_ns_now();
        uint64_t deadline = abs ? req : now + req;
        for (;;) {
            now = realtime ? clock_realtime_ns() : mono_ns_now();
            if (now >= deadline) return 0;
            if (signal_pending()) {                   /* -EINTR, with what remains */
                if (rem && !abs) { uint64_t left = deadline - now; rem[0] = (int64_t)(left / 1000000000ull); rem[1] = (int64_t)(left % 1000000000ull); }
                return -4;
            }
            uint64_t ticks = (deadline - now + 9999999ull) / 10000000ull;   /* 10 ms ticks, rounded up */
            task_sleep_ticks(ticks < 1 ? 1 : ticks > 5 ? 5 : ticks);
        }
    }
    case 102: case 103:                               /* getitimer / setitimer */
        if (nr == 103 && a2) for (int i = 0; i < 4; i++) ((int64_t *)a2)[i] = 0;
        if (nr == 102 && a1) for (int i = 0; i < 4; i++) ((int64_t *)a1)[i] = 0;
        return 0;                                     /* timers need signal delivery: PLAN 1.5 */
    case 113: return sys_clock_gettime(a0, (int64_t *)a1);
    case 114: if (a1) { ((int64_t *)a1)[0] = 0; ((int64_t *)a1)[1] = 1; } return 0;
    case 124: task_yield(); return 0;
    case 122: return 0;                               /* sched_setaffinity: one CPU */
    case 223: return fd_get((int)a0) ? 0 : -9;        /* fadvise64: advice accepted */
    case 123:                                         /* sched_getaffinity → CPU 0 */
        if (a1 < 8) return -22;
        if (!a2) return -14;
        for (long i = 0; i < a1; i++) ((uint8_t *)a2)[i] = 0;
        ((uint8_t *)a2)[0] = 1;
        return 8;
    case 118: case 119: return 0;                     /* sched_setparam / setscheduler */
    case 120: return 0;                               /* sched_getscheduler: SCHED_OTHER */
    case 121: if (a1) *(int *)a1 = 0; return 0;       /* sched_getparam */
    case 125: return a0 == 0 ? 0 : -22;               /* sched_get_priority_max */
    case 126: return a0 == 0 ? 0 : -22;               /* sched_get_priority_min */
    case 283:                                         /* membarrier: one CPU, every */
        if (a0 == 0) return 1 | 8 | 16;               /* barrier is trivially global */
        return 0;
    case 129: {                                       /* kill */
        if (a0 == 0) { proc_signal_group(p->pgid, (int)a1); return 0; }
        if (a0 < -1) { proc_signal_group((int)-a0, (int)a1); return 0; }
        if (a0 == -1) return -1;
        { extern int cred_may_signal(proc_t *); if (!cred_may_signal(proc_by_pid((int)a0)) && proc_by_pid((int)a0)) return -1; }
        { proc_t *tq = ns_find_pid(p, (int)a0); return tq ? proc_kill(tq->pid, (int)a1) : -3; }
    }
    case 130: return thread_kill(ns_real_tid(p, (int)a0), (int)a1);   /* tkill  */
    case 131: return thread_kill(ns_real_tid(p, (int)a1), (int)a2);   /* tgkill */
    case 97:  { extern long sys_unshare(long); return sys_unshare(a0); }
    case 90:  { extern long sys_capget(uint32_t *, uint32_t *); return sys_capget((uint32_t *)a0, (uint32_t *)a1); }
    case 91:  { extern long sys_capset(uint32_t *, const uint32_t *); return sys_capset((uint32_t *)a0, (const uint32_t *)a1); }
    case 51:  {                                       /* chroot */
        char abs[256]; if (!path_resolve(p->cwd, (const char *)a0, abs, sizeof abs)) return -36;
        extern long sys_chroot(const char *); return sys_chroot(abs);
    }
    case 132: if (a1) { ((uint64_t *)a1)[0] = 0; ((int32_t *)a1)[2] = 2 /* SS_DISABLE */; ((uint64_t *)a1)[2] = 0; } return 0;  /* sigaltstack */
    case 133: {                                       /* rt_sigsuspend */
        thread_t *t = thread_current();
        t->saved_mask = t->sigmask; t->has_saved_mask = 1;
        t->sigmask = *(const uint64_t *)a0 & ~(SIGBIT(9) | SIGBIT(19));
        while (!signal_pending()) task_wait_event(100);
        return -4;
    }
    case 134: {                                       /* rt_sigaction(sig, act, oact) */
        if (a0 <= 0 || a0 >= NSIG || a0 == 9 || a0 == 19) return a0 == 9 || a0 == 19 ? -22 : -22;
        ksigaction_t *k = &p->sigact[a0];
        if (a2) { ((uint64_t *)a2)[0] = k->handler; ((uint64_t *)a2)[1] = k->flags; ((uint64_t *)a2)[2] = k->restorer; ((uint64_t *)a2)[3] = k->mask; }
        if (a1) { const uint64_t *n = (const uint64_t *)a1; k->handler = n[0]; k->flags = n[1]; k->restorer = n[2]; k->mask = n[3]; }
        return 0;
    }
    case 135: {                                       /* rt_sigprocmask(how, set, old) */
        thread_t *t = thread_current();
        if (a2) *(uint64_t *)a2 = t->sigmask;
        if (a1) {
            uint64_t set = *(const uint64_t *)a1;
            if (a0 == 0) t->sigmask |= set; else if (a0 == 1) t->sigmask &= ~set; else if (a0 == 2) t->sigmask = set; else return -22;
            t->sigmask &= ~(SIGBIT(9) | SIGBIT(19));
        }
        return 0;
    }
    case 136: if (a0) *(uint64_t *)a0 = (p->sig_pending | thread_current()->sig_pending) & thread_current()->sigmask; return 0;
    case 139: { extern long signal_return(uint64_t *); return signal_return(f); }
    case 153: if (a0) { ((uint64_t *)a0)[0] = g_ticks; ((uint64_t *)a0)[1] = 0; ((uint64_t *)a0)[2] = 0; ((uint64_t *)a0)[3] = 0; } return (long)g_ticks;
    case 154: {                                       /* setpgid */
        proc_t *t = a0 ? proc_by_pid((int)a0) : p; if (!t) return -3;
        t->pgid = a1 ? (int)a1 : t->pid; return 0;
    }
    case 155: { proc_t *t = a0 ? proc_by_pid((int)a0) : p; return t ? t->pgid : -3; }
    case 156: { proc_t *t = a0 ? proc_by_pid((int)a0) : p; return t ? t->sid : -3; }
    case 157:                                         /* setsid: new session, no controlling tty */
        if (p->pgid == p->pid) return -1;              /* a process-group leader cannot: EPERM */
        p->sid = p->pid; p->pgid = p->pid; p->tty = 0; return p->pid;
    case 160: return sys_uname((char *)a0);
    case 163: case 164: case 261: {                   /* getrlimit / setrlimit / prlimit64 */
        extern long proc_rlimit(proc_t *, int, const uint64_t *, uint64_t *);
        if (nr == 163) return proc_rlimit(0, (int)a0, 0, (uint64_t *)a1);
        if (nr == 164) return proc_rlimit(0, (int)a0, (const uint64_t *)a1, 0);
        proc_t *q = a0 ? ns_find_pid(p, (int)a0) : p;
        if (!q) return -3;                                /* -ESRCH */
        if (q != p && cred_cur()->euid != 0 && cred_cur()->uid != q->cred.uid) return -1;
        return proc_rlimit(q, (int)a1, (const uint64_t *)a2, (uint64_t *)a3);
    }
    case 165: return sys_getrusage(a0, (uint64_t *)a1);
    case 116: { extern long klog_syslog(long, char *, long); return klog_syslog(a0, (char *)a1, a2); }   /* syslog */
    case 166: { long o = p->umask; p->umask = (uint32_t)a0 & 0777; ns_fs_propagate(p); return o; }
    case 167: { extern long prctl_syscall(long, long, long, long, long); return prctl_syscall(a0, a1, a2, a3, a4); }
    case 277: { extern long seccomp_syscall(long, long, const void *); return seccomp_syscall(a0, a1, (const void *)a2); }
    case 169: { if (a0) { uint64_t r = clock_realtime_ns(); ((int64_t *)a0)[0] = (int64_t)(r / 1000000000ull); ((int64_t *)a0)[1] = (int64_t)(r % 1000000000ull / 1000); } return 0; }   /* gettimeofday */
    case 172: return ns_getpid(p);                    /* pids as the caller's namespace sees them */
    case 173: return ns_getppid(p);
    case 174: case 175: case 176: case 177: case 143: case 144: case 145: case 146: case 147:
    case 148: case 149: case 150: case 151: case 152: case 158: case 159: {   /* users and groups */
        extern long cred_syscall(long, long, long, long);
        return cred_syscall(nr, a0, a1, a2);
    }
    case 178: { thread_t *ct = thread_current(); return ct->tid == p->pid ? ns_getpid(p) : (ct->nstid ? ct->nstid : ct->tid); }
    case 179: return sys_sysinfo((uint64_t *)a0);
    case 198: return sys_socket(a0, a1, a2);
    case 199: return a0 == 1 ? unix_socketpair(a1, (int *)a3) : -95;       /* socketpair */
    case 200: { file_t *u = unix_fd(a0); if (u) return unix_bind(u, (const uint8_t *)a1, a2);
                if ((u = nl_fd(a0))) return netlink_bind(u, (const uint8_t *)a1, a2);
                file_t *s = fd_get((int)a0); if (!s) return -9;
                if (s->kind == F_UDP) {
                    if (!a1 || a2 < 8) return -22;
                    if (net_udp_port(s->conn)) return -22;                       /* already bound */
                    if (be16((const uint8_t *)a1 + 2) && be16((const uint8_t *)a1 + 2) < 1024 && cred_cur()->euid) return -13;
                    long r = net_udp_bind(s->conn, be16((const uint8_t *)a1 + 2));
                    return r < 0 ? r : 0;
                }
                if (s->kind == F_TCP) {
                    if (!a1 || a2 < 8) return -22;
                    if (be16((const uint8_t *)a1 + 2) && be16((const uint8_t *)a1 + 2) < 1024 && cred_cur()->euid) return -13;   /* privileged port */
                    return tcp_bind(s->conn, sa_ip((const uint8_t *)a1 + 4), be16((const uint8_t *)a1 + 2));
                }
                return 0; }                                                  /* bind */
    case 201: { file_t *u = unix_fd(a0); if (u) return unix_listen(u, a1);
                file_t *s = fd_get((int)a0); if (!s) return -9;
                return s->kind == F_TCP ? tcp_listen(s->conn, (int)a1) : -95; }   /* listen */
    case 202: case 242: { file_t *u = unix_fd(a0);                          /* accept / accept4 */
                if (u) return unix_accept(u, (uint8_t *)a1, (uint32_t *)a2, nr == 242 ? a3 : 0);
                file_t *s = fd_get((int)a0); if (!s) return -9;
                if (s->kind != F_TCP) return -95;
                return sys_tcp_accept(s, (uint8_t *)a1, (uint32_t *)a2, nr == 242 ? a3 : 0); }
    case 203: { file_t *u = unix_fd(a0); if (u) return unix_connect(u, (const uint8_t *)a1, a2); }
              return sys_connect(a0, (const uint8_t *)a1, a2);
    case 204: case 205: { file_t *u = unix_fd(a0); if (u) return unix_getname(u, (uint8_t *)a1, (uint32_t *)a2, nr == 205);
                          if ((u = nl_fd(a0))) return netlink_getname(u, (uint8_t *)a1, (uint32_t *)a2, nr == 205); }
              { file_t *s = fd_get((int)a0); if (!s) return -9;
                if (s->kind == F_TCP) {
                    uint32_t lip, rip; uint16_t lp, rp; tcp_names(s->conn, &lip, &lp, &rip, &rp);
                    if (nr == 205) { if (!tcp_connected(s->conn)) return -107; sa_in((uint8_t *)a1, rip, rp, (uint32_t *)a2); }
                    else sa_in((uint8_t *)a1, lp ? lip : 0, lp, (uint32_t *)a2);
                    return 0;
                }
                if (nr == 205) { if (!s->dip && !s->dport) return -107; sa_in((uint8_t *)a1, s->dip, s->dport, (uint32_t *)a2); return 0; }
                uint16_t lp = s->kind == F_UDP ? net_udp_port(s->conn) : 0;
                sa_in((uint8_t *)a1, lp || s->kind == F_UDP ? 0 : g_net_ip, lp, (uint32_t *)a2); return 0; }
    case 206: { file_t *u = unix_fd(a0); if (u) return unix_sendto(u, (const uint8_t *)a1, a2, a3, (const uint8_t *)a4, a5);
                if ((u = nl_fd(a0))) return netlink_sendto(u, (const uint8_t *)a1, a2, a3, (const uint8_t *)a4, a5); }
              return sys_sendto(a0, (const uint8_t *)a1, a2, a3, (const uint8_t *)a4, a5);
    case 207: { file_t *u = unix_fd(a0); if (u) return unix_recvfrom(u, (uint8_t *)a1, a2, a3, (uint8_t *)a4, (uint32_t *)a5);
                if ((u = nl_fd(a0))) return netlink_recvfrom(u, (uint8_t *)a1, a2, a3, (uint8_t *)a4, (uint32_t *)a5); }
              return sys_recvfrom(a0, (uint8_t *)a1, a2, a3, (uint8_t *)a4, (uint32_t *)a5);
    case 208: return fd_get((int)a0) ? 0 : -9;        /* setsockopt: accepted */
    case 209: { file_t *u = unix_fd(a0); if (u) return unix_getsockopt(u, a1, a2, (uint8_t *)a3, (uint32_t *)a4); }
              if (!fd_get((int)a0)) return -9;
              if (a3 && a4 && *(uint32_t *)a4 >= 4) {
                  file_t *s = fd_get((int)a0); int v = 0;
                  if (a1 == 1 && a2 == 3) v = s->kind == F_UDP ? 2 : 1;                       /* SO_TYPE */
                  else if (a1 == 1 && a2 == 4 && s->kind == F_TCP) v = tcp_sockerr(s->conn);   /* SO_ERROR */
                  else if (a1 == 1 && (a2 == 7 || a2 == 8)) v = 65536;                         /* SO_SNDBUF/RCVBUF */
                  *(int *)a3 = v; *(uint32_t *)a4 = 4;
              }
              return 0;                               /* getsockopt (SO_TYPE = STREAM, SO_ERROR = 0) */
    case 210: { file_t *u = unix_fd(a0); if (u) return unix_shutdown(u, a1); }
              { file_t *s = fd_get((int)a0); if (!s) return -9;
                return s->kind == F_TCP ? tcp_shutdown(s->conn, (int)a1) : 0; }   /* shutdown */
    case 211: { file_t *u = unix_fd(a0); if (u) return unix_sendmsg(u, (const struct msghdr *)a1, a2);
                if ((u = nl_fd(a0))) return netlink_sendmsg(u, (const struct msghdr *)a1, a2); }
              return sys_sendmsg(a0, (const struct msghdr *)a1, a2);
    case 212: { file_t *u = unix_fd(a0); if (u) return unix_recvmsg(u, (struct msghdr *)a1, a2);
                if ((u = nl_fd(a0))) return netlink_recvmsg(u, (struct msghdr *)a1, a2); }
              return sys_recvmsg(a0, (struct msghdr *)a1, a2);
    case 26: { extern long inotify_init1(long); return inotify_init1(a0); }
    case 27: {                                        /* inotify_add_watch(fd, path, mask) */
        extern long inotify_add_watch(long, const char *, uint32_t);
        char abs[256]; int e = at_path(AT_FDCWD, (const char *)a1, abs); if (e) return e;
        return inotify_add_watch(a0, abs, (uint32_t)a2);
    }
    case 28: { extern long inotify_rm_watch(long, long); return inotify_rm_watch(a0, a1); }
    case 19: case 20: case 21: case 22: case 441: case 74: case 85: case 86: case 87:
              return evfd_syscall(nr, a0, a1, a2, a3, a4, a5);       /* eventfd, epoll, signalfd, timerfd */
    case 214: return (long)proc_brk((uint64_t)a0);
    case 215: user_munmap((void *)a0, (uint64_t)a1); return 0;
    case 220: return sys_clone(f, (uint64_t)a0, (uint64_t)a1, (int32_t *)a2, (uint64_t)a3, (int32_t *)a4);
    case 435: {                                       /* clone3(struct clone_args *, size) */
        const uint64_t *ca = (const uint64_t *)a0;
        if (!ca || a1 < 64) return -22;               /* CLONE_ARGS_SIZE_VER0 */
        uint64_t fl = ca[0], exit_sig = ca[4], stack = ca[5], ssize = ca[6];
        if (fl & 0x1000) return -22;                  /* CLONE_PIDFD: no pidfds yet */
        if (a1 >= 80 && (ca[8] || ca[9])) return -22; /* set_tid */
        if (fl & 0x200000000ull) return -22;          /* CLONE_INTO_CGROUP */
        if (exit_sig > 64 || (fl & 0xFF)) return -22;
        if ((stack == 0) != (ssize == 0)) return -22;
        return sys_clone(f, fl | exit_sig, stack ? stack + ssize : 0, (int32_t *)ca[3], ca[7], (int32_t *)ca[2]);
    }
    case 293: return -38;                             /* rseq: not registered (glibc copes); a real one must
                                                         abort critical sections on preemption */
    case 221: return sys_execve(f, (const char *)a0, (char *const *)a1, (char *const *)a2);
    case 216: { extern long user_mremap(uint64_t, uint64_t, uint64_t, int);
                return user_mremap((uint64_t)a0, (uint64_t)a1, (uint64_t)a2, (int)a3); }
    case 40:  return 0;                               /* mount: /proc, /sys, /dev are built in */
    case 39:  return 0;                               /* umount2 */
    case 222: return sys_mmap((uint64_t)a0, (uint64_t)a1, a2, a3, a4, (uint64_t)a5);
    case 226: { extern long user_mprotect(uint64_t, uint64_t, int); return user_mprotect((uint64_t)a0, (uint64_t)a1, (int)a2); }
    case 227: { extern long user_msync(uint64_t, uint64_t); return user_msync((uint64_t)a0, (uint64_t)a1); }   /* msync */
    case 232: { extern long user_mincore(uint64_t, uint64_t, uint8_t *); return user_mincore((uint64_t)a0, (uint64_t)a1, (uint8_t *)a2); }
    case 233: { extern long user_madvise(uint64_t, uint64_t, int); return user_madvise((uint64_t)a0, (uint64_t)a1, (int)a2); }
    case 213: return 0;                               /* readahead: the page cache reads ahead itself */
    case 142: {                                       /* reboot(2): root only; powers off or restarts */
        if (cred_cur()->euid) return -1;
        if ((uint32_t)a0 != 0xfee1deadu || ((uint32_t)a1 != 672274793u && (uint32_t)a1 != 85072278u &&
            (uint32_t)a1 != 369367448u && (uint32_t)a1 != 537993216u)) return -22;
        extern void shell_do_poweroff(int reboot);            /* writes the page cache back first */
        switch ((uint32_t)a2) {
        case 0x89ABCDEFu: case 0x00000000u: return 0;                  /* Ctrl-Alt-Del on / off */
        case 0x01234567u: shell_do_poweroff(1); return 0;                    /* RESTART */
        case 0x4321FEDCu: case 0xCDEF0123u: shell_do_poweroff(0); return 0;  /* POWER_OFF, HALT */
        default: return -22;
        }
    }
    case 140: case 141: {                             /* setpriority / getpriority (PRIO_PROCESS) */
        if (a0 != 0) return nr == 141 ? 20 : 0;       /* process groups/users: default nice */
        proc_t *t = a1 ? proc_by_pid((int)a1) : p;
        if (!t) {                                     /* Linux also takes a thread id */
            for (int i = 0; i < MAX_THREADS && !t; i++) { thread_t *th = thread_iter(i); if (th && th->tid == (int)a1) t = th->proc; }
            if (!t) return -3;                        /* -ESRCH */
        }
        if (nr == 141) return 20 - t->nice;           /* the raw call returns 20 - nice */
        long n = a2 < -20 ? -20 : a2 > 19 ? 19 : a2;
        if (n < t->nice && cred_cur()->euid) return -13;      /* raising priority: root only */
        t->nice = (int)n; return 0;
    }
    case 260: return sys_wait4(a0, (int *)a1, a2, (uint64_t *)a3);
    case 95:  return sys_waitid(a0, a1, (uint8_t *)a2, a3, (uint64_t *)a4);
    case 278: {                                       /* getrandom(buf, len, flags): never blocks here */
        extern void random_bytes(void *, uint64_t);
        if (a2 & ~7ull) return -22;                   /* GRND_NONBLOCK | GRND_RANDOM | GRND_INSECURE */
        if (a1 > 33554431) a1 = 33554431;             /* as Linux: at most 32 MB - 1 per call */
        random_bytes((void *)a0, (uint64_t)a1); return a1; }
    }
    {   /* report each missing call once per process (programs probe in loops) */
        static struct { int pid; long nr; } seen[32]; static unsigned next;
        for (unsigned i = 0; i < 32; i++) if (seen[i].pid == p->pid && seen[i].nr == nr) return -38;
        seen[next++ % 32].pid = p->pid; seen[(next - 1) % 32].nr = nr;
        uart("[syscall "); uart_num(nr); uart(" not implemented, pid "); uart_num(p->pid); uart("]\n");
    }
    return -38;
}

/* Syscall tracing, switched on at run time: `echo PID > /proc/sys/kernel/
 * hyena_strace` traces that process, its threads and its descendants into the
 * kernel log (0 turns it off).  One line per call: pid/tid, number, the first
 * three arguments (paths as strings) and the result. */
int g_strace_pid;
static int traced(proc_t *p) {
    int want = g_strace_pid < 0 ? -g_strace_pid : g_strace_pid;
    for (int depth = 0; p && depth < 16; depth++) {
        if (p->pid == want) return 1;
        p = p->ppid > 0 ? proc_by_pid(p->ppid) : 0;
    }
    return 0;
}
static void uart_hex(uint64_t v) {
    uart("0x"); int started = 0;
    for (int i = 60; i >= 0; i -= 4) { int d = (int)((v >> i) & 15); if (d || started || i == 0) { klog_putc((uint32_t)(d < 10 ? '0' + d : 'a' + d - 10)); started = 1; } }
}
/* Every syscall runs with a recovery point: a fault on a user address the
 * kernel cannot resolve (an unmapped or read-only buffer) comes back here and
 * the call fails with -EFAULT, as on Linux (irq.c, uaccess_fault). */
static long syscall_dispatch_checked(uint64_t *f);
long syscall_dispatch(uint64_t *f) {
    extern int kjmp_set(uint64_t *);
    thread_t *t = thread_current();
    if (!t) return syscall_dispatch_checked(f);
    if (kjmp_set(t->ujb)) { t->ujb_on = 0; return -14; }
    t->ujb_on = 1;
    long r = syscall_dispatch_checked(f);
    t->ujb_on = 0;
    return r;
}
/* irq.c: the current thread faulted on user address `far` inside a syscall.
 * Releases the kernel locks it holds and arranges for the exception return
 * to land in kjmp_long; returns 0 when there is no recovery point. */
int uaccess_fault(uint64_t *frame, uint64_t far) {
    thread_t *t = thread_current();
    if (!t || !t->ujb_on) return 0;
    extern int fs_lock_drop(int), wm_lock_drop(int), task_current(void);
    extern void kjmp_long(uint64_t *);
    int me = task_current();
    fs_lock_drop(me); wm_lock_drop(me);
    { extern void mm_lock_drop(int); mm_lock_drop(me); }
    static int logged;
    if (logged++ < 20) {
        proc_t *p = proc_current();
        uart("[efault] pid "); uart_num(p ? p->pid : 0);
        uart(" tid "); uart_num(t->tid); uart(" syscall "); uart_num((int)t->sys_nr);
        uart(" addr "); uart_hex(far); uart(" pc "); uart_hex(frame[32]); uart("\n");
    }
    t->ujb_on = 0;
    frame[0] = (uint64_t)(uintptr_t)t->ujb;              /* x0 for kjmp_long */
    frame[32] = (uint64_t)(uintptr_t)kjmp_long;          /* ELR: resume there, at EL1 */
    return 1;
}
static long syscall_dispatch_checked(uint64_t *f) {
    thread_t *st = thread_current();
    if (st && (st->seccomp || st->seccomp_strict)) {          /* seccomp filters decide first */
        extern int seccomp_check(uint64_t *, long *);
        long r; if (seccomp_check(f, &r)) return r;
    }
    if (!g_strace_pid) return syscall_dispatch_inner(f);
    proc_t *p = proc_current();
    if (!p || !traced(p)) return syscall_dispatch_inner(f);
    long nr = (long)f[8]; uint64_t a0 = f[0], a1 = f[1], a2 = f[2];
    int spath = nr == 56 || nr == 48 || nr == 79 || nr == 35 || nr == 34 || nr == 38 || nr == 53 || nr == 54 || nr == 78 || nr == 221;
    const char *sarg = spath ? (const char *)(nr == 221 ? a0 : a1) : 0;
    char sbuf[96]; sbuf[0] = 0; if (sarg) scpy(sbuf, sarg, sizeof sbuf);
    long r = syscall_dispatch_inner(f);
    if (g_strace_pid < 0 && (r >= 0 || r < -4095 || r == -11)) return r;   /* errors-only mode */
    thread_t *t = thread_current();
    uart("[st "); uart_num(p->pid); uart("/"); uart_num(t ? t->tid : 0); uart("] "); uart_num(nr); uart("(");
    uart_hex(a0); uart(", ");
    if (sbuf[0]) { uart("\""); uart(sbuf); uart("\""); } else uart_hex(a1);
    uart(", "); uart_hex(a2); uart(") = "); uart_num(r); uart("\n");
    return r;
}
