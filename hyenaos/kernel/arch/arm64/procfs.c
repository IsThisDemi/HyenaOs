/* procfs.c — /proc for Linux tools (ps, top, htop, free, uptime, lsof, …).
 *
 * Files are generated as text at open time (F_TEXT); directories are built as
 * linux_dirent64 records.  Layouts follow proc(5):
 *
 *   /proc/<pid>/            stat statm status cmdline comm environ maps mounts
 *                           exe -> binary, cwd -> directory, fd/<n> -> file
 *   /proc/<pid>/task/<tid>/ stat statm status cmdline comm (one per thread)
 *   /proc/self, /proc/thread-self
 *   /proc/{meminfo,uptime,loadavg,stat,cpuinfo,version,mounts,filesystems}
 *   /proc/sys/kernel/{pid_max,osrelease,ostype,hostname,version}
 *
 * Times are in clock ticks (USER_HZ = 100, the scheduler's tick). */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern volatile uint64_t g_ticks;
extern volatile uint64_t g_wall_time;
extern uint64_t pmm_get_total(void), pmm_get_free(void);
extern uint64_t sched_idle_ticks(void);
extern uint64_t mm_rss_pages(struct mm *);
extern uint64_t mm_vsize(struct mm *);
extern uint64_t mm_brk_start(struct mm *);
extern int      mm_vma_get(struct mm *, int, uint64_t *, uint64_t *, int *, const char **);
extern char     task_run_state(int slot);
extern proc_t  *proc_iter(int idx);
extern void dir_add(file_t *f, const char *name, int is_dir);
extern void dir_add_lnk(file_t *f, const char *name);
extern int  vfs2_readlink(const char *, char *, uint32_t);
file_t *procfs_open(const char *path, long *err);

typedef struct { char *b; int n, cap; } sbuf_t;
static void sb_c(sbuf_t *s, char c) { if (s->n < s->cap - 1) { if (s->b) s->b[s->n] = c; s->n++; } }   /* no buffer: counts */
static void sb_s(sbuf_t *s, const char *t) { while (*t) sb_c(s, *t++); }
static void sb_u(sbuf_t *s, uint64_t v) { char t[24]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) sb_c(s, t[--k]); }
static void sb_i(sbuf_t *s, int64_t v) { if (v < 0) { sb_c(s, '-'); v = -v; } sb_u(s, (uint64_t)v); }
static void sb_x(sbuf_t *s, uint64_t v, int w) {
    char t[16]; int k = 0;
    do { t[k++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    while (k < w) t[k++] = '0';
    while (k) sb_c(s, t[--k]);
}
/* "Label:" padded to 16 columns, value right-aligned in 8, as Linux prints. */
static void sb_kb(sbuf_t *s, const char *label, uint64_t kb) {
    int l = 0; for (const char *q = label; *q; q++) l++;
    sb_s(s, label); for (; l < 16; l++) sb_c(s, ' ');
    int d = 0; uint64_t v = kb; do { d++; v /= 10; } while (v);
    for (; d < 8; d++) sb_c(s, ' ');
    sb_u(s, kb); sb_s(s, " kB\n");
}

static int parse_num(const char *p, const char **rest) {
    int v = 0, any = 0;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p++ - '0'); any = 1; }
    *rest = p;
    return any ? v : -1;
}
#define NETSTAT_FILES "rx_bytes rx_packets tx_bytes tx_packets rx_errors tx_errors rx_dropped tx_dropped"
static int starts(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }
static int seq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }
static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }

static file_t *text_file(sbuf_t *sb) {
    file_t *f = file_new(F_TEXT);
    if (!f) { kfree(sb->b); return 0; }
    f->data = (uint8_t *)sb->b; f->size = (uint64_t)sb->n; f->mode = 0100444;
    return f;
}
static file_t *new_dir(const char *path) {
    file_t *f = file_new(F_DIR);
    if (!f) return 0;
    f->mode = 040555; scopy(f->path, path, sizeof f->path);
    dir_add(f, ".", 1); dir_add(f, "..", 1);
    return f;
}

/* Rewrites /proc/self/... and /proc/thread-self/... to /proc/<pid>/... */
static void canon(const char *in, char *out) {
    sbuf_t s = { out, 0, 256 };
    if (starts(in, "/proc/self") && (in[10] == '/' || !in[10])) {
        sb_s(&s, "/proc/"); sb_u(&s, (uint64_t)proc_current()->pid); sb_s(&s, in + 10);
    } else if (starts(in, "/proc/thread-self") && (in[17] == '/' || !in[17])) {
        thread_t *t = thread_current();
        sb_s(&s, "/proc/"); sb_u(&s, (uint64_t)proc_current()->pid);
        sb_s(&s, "/task/"); sb_u(&s, (uint64_t)(t ? t->tid : proc_current()->pid)); sb_s(&s, in + 17);
    } else sb_s(&s, in);
    out[s.n] = 0;
}

static thread_t *thread_of(proc_t *p, int tid) {
    for (int i = 0; i < MAX_THREADS; i++) { thread_t *t = thread_iter(i); if (t && t->proc == p && t->tid == tid) return t; }
    return 0;
}
static int nthreads_of(proc_t *p) {
    int n = 0;
    for (int i = 0; i < MAX_THREADS; i++) { thread_t *t = thread_iter(i); if (t && t->proc == p) n++; }
    return n;
}
/* Process state letter: R if any thread can run, Z for zombies, else S. */
static char state_of(proc_t *p, thread_t *only) {
    if (p->state == P_ZOMBIE) return 'Z';
    for (int i = 0; i < MAX_THREADS; i++) {
        thread_t *t = thread_iter(i);
        if (!t || t->proc != p || (only && t != only)) continue;
        if (task_run_state(t->task) == 'R') return 'R';
    }
    return 'S';
}
static const char *state_name(char c) {
    return c == 'R' ? "R (running)" : c == 'Z' ? "Z (zombie)" : "S (sleeping)";
}

/* ── Symbolic links: exe, cwd, fd/<n> ─────────────────────────────────── */
/* Follows symlinks so that /proc/<pid>/exe names the real binary. */
static void realpath_of(const char *in, char *out) {
    char cur[256]; scopy(cur, in, sizeof cur);
    for (int hop = 0; hop < 8; hop++) {
        char t[256]; int n = vfs2_readlink(cur, t, sizeof t - 1);
        if (n <= 0) break;
        t[n] = 0;
        if (t[0] == '/') scopy(cur, t, sizeof cur);
        else {
            char dir[256]; scopy(dir, cur, sizeof dir);
            int k = 0; for (int i = 0; dir[i]; i++) if (dir[i] == '/') k = i;
            dir[k ? k : 1] = 0;
            extern int path_resolve_raw(const char *, const char *, char *, int);
            path_resolve_raw(dir, t, cur, sizeof cur);
        }
    }
    scopy(out, cur, 256);
}
static void fd_target(file_t *f, sbuf_t *s) {
    switch (f->kind) {
    case F_REG: case F_DIR: sb_s(s, f->path[0] ? f->path : "/memfd: (deleted)"); break;
    case F_PIPE_R: case F_PIPE_W: sb_s(s, "pipe:["); sb_u(s, (uint64_t)(uintptr_t)f->pipe & 0xFFFFFF); sb_c(s, ']'); break;
    case F_TCP: case F_UDP: sb_s(s, "socket:["); sb_u(s, (uint64_t)(uintptr_t)f & 0xFFFFFF); sb_c(s, ']'); break;
    case F_TTY: sb_s(s, f->path[0] ? f->path : "/dev/console"); break;
    case F_PTM: sb_s(s, "/dev/ptmx"); break;
    case F_CONSOLE: sb_s(s, "/dev/console"); break;
    case F_NULL: sb_s(s, "/dev/null"); break;
    case F_ZERO: sb_s(s, "/dev/zero"); break;
    case F_RANDOM: sb_s(s, "/dev/urandom"); break;
    case F_WM: sb_s(s, "/dev/wm"); break;
    default: sb_s(s, "anon_inode:[file]"); break;
    }
}
/* Returns the link length, or -errno (-22 when the path is not a link). */
int procfs_readlink(const char *path, char *buf, int max) {
    sbuf_t s = { buf, 0, max };
    if (seq(path, "/proc/self")) { sb_u(&s, (uint64_t)proc_current()->pid); return s.n; }
    if (seq(path, "/proc/thread-self")) {
        thread_t *t = thread_current();
        sb_u(&s, (uint64_t)proc_current()->pid); sb_s(&s, "/task/"); sb_u(&s, (uint64_t)(t ? t->tid : 0));
        return s.n;
    }
    char p[256]; canon(path, p);
    const char *rest = p + 6;
    int pid = parse_num(rest, &rest);
    if (pid <= 0) return -22;
    proc_t *q = proc_by_pid(pid);
    if (!q) return -2;
    if (starts(rest, "/task/")) { const char *r2; if (parse_num(rest + 6, &r2) < 0) return -2; rest = r2; }
    if (seq(rest, "/exe")) { char rp[256]; realpath_of(q->exe[0] ? q->exe : "/", rp); sb_s(&s, rp); return s.n; }
    if (seq(rest, "/cwd")) { sb_s(&s, q->cwd); return s.n; }
    if (seq(rest, "/root")) { if (q->root[0]) sb_s(&s, q->root); else sb_c(&s, '/'); return s.n; }
    if (starts(rest, "/ns/")) { extern int ns_link(proc_t *, const char *, char *, int); return ns_link(q, rest + 4, buf, max); }
    if (starts(rest, "/fd/")) {
        const char *r2; int fd = parse_num(rest + 4, &r2);
        if (fd < 0 || *r2 || !q->fds || fd >= q->fds->cap || !q->fds->f[fd]) return -2;
        fd_target(q->fds->f[fd], &s);
        return s.n;
    }
    return -22;
}

/* ── per-process / per-thread files ───────────────────────────────────── */
static void put_stat(sbuf_t *s, proc_t *q, thread_t *t) {
    uint64_t ut, st;
    if (t) { ut = t->utime; st = t->stime; } else proc_times(q, &ut, &st);
    uint64_t rss = q->mm ? mm_rss_pages(q->mm) : 0, vsz = q->mm ? mm_vsize(q->mm) : 0;
    int tty_nr = q->tty ? (136 << 8) : 0;
    sb_u(s, (uint64_t)(t ? t->tid : q->pid)); sb_s(s, " ("); sb_s(s, q->name); sb_s(s, ") ");
    sb_c(s, state_of(q, t));
    sb_c(s, ' '); sb_i(s, q->ppid); sb_c(s, ' '); sb_i(s, q->pgid); sb_c(s, ' '); sb_i(s, q->sid);
    sb_c(s, ' '); sb_i(s, tty_nr); sb_s(s, " -1 4194304 0 0 0 0 ");          /* tpgid flags faults */
    sb_u(s, ut); sb_c(s, ' '); sb_u(s, st); sb_c(s, ' ');
    sb_u(s, t ? 0 : q->cutime); sb_c(s, ' '); sb_u(s, t ? 0 : q->cstime);
    sb_s(s, " 20 0 "); sb_u(s, (uint64_t)nthreads_of(q)); sb_s(s, " 0 ");    /* prio nice threads itreal */
    sb_u(s, q->start_tick); sb_c(s, ' ');
    sb_u(s, vsz); sb_c(s, ' '); sb_u(s, rss);
    sb_s(s, " 18446744073709551615 0 0 0 0 0 0 0 0 0 0 0 0 17 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n");
}
static void put_statm(sbuf_t *s, proc_t *q) {
    uint64_t rss = q->mm ? mm_rss_pages(q->mm) : 0, vsz = q->mm ? mm_vsize(q->mm) / 4096 : 0;
    sb_u(s, vsz); sb_c(s, ' '); sb_u(s, rss); sb_s(s, " 0 0 0 "); sb_u(s, rss); sb_s(s, " 0\n");
}
static void put_status(sbuf_t *s, proc_t *q, thread_t *t) {
    uint64_t rss = q->mm ? mm_rss_pages(q->mm) : 0, vsz = q->mm ? mm_vsize(q->mm) : 0;
    sb_s(s, "Name:\t"); sb_s(s, q->name);
    sb_s(s, "\nUmask:\t0"); sb_u(s, (q->umask >> 6) & 7); sb_u(s, (q->umask >> 3) & 7); sb_u(s, q->umask & 7);
    sb_s(s, "\nState:\t"); sb_s(s, state_name(state_of(q, t)));
    sb_s(s, "\nTgid:\t"); sb_u(s, (uint64_t)q->pid);
    sb_s(s, "\nPid:\t"); sb_u(s, (uint64_t)(t ? t->tid : q->pid));
    sb_s(s, "\nPPid:\t"); sb_i(s, q->ppid);
    sb_s(s, "\nTracerPid:\t0\nUid:\t"); sb_u(s, q->cred.uid); sb_c(s, '\t'); sb_u(s, q->cred.euid); sb_c(s, '\t');
    sb_u(s, q->cred.suid); sb_c(s, '\t'); sb_u(s, q->cred.euid);
    sb_s(s, "\nGid:\t"); sb_u(s, q->cred.gid); sb_c(s, '\t'); sb_u(s, q->cred.egid); sb_c(s, '\t');
    sb_u(s, q->cred.sgid); sb_c(s, '\t'); sb_u(s, q->cred.egid);
    sb_s(s, "\nGroups:\t"); for (int i = 0; i < q->cred.ngroups; i++) { sb_u(s, q->cred.groups[i]); sb_c(s, ' '); }
    {   /* seccomp state of the thread (the main one for the process) */
        thread_t *mt = t;
        for (int i = 0; i < MAX_THREADS && !mt; i++) { thread_t *c = thread_iter(i); if (c && c->proc == q && c->tid == q->pid) mt = c; }
        sb_s(s, "\nNoNewPrivs:\t"); sb_u(s, mt ? (uint64_t)mt->no_new_privs : 0);
        sb_s(s, "\nSeccomp:\t"); sb_u(s, mt ? (mt->seccomp_strict ? 1u : mt->seccomp ? 2u : 0u) : 0);
    }
    sb_s(s, "\nFDSize:\t256\n");
    sb_kb(s, "VmPeak:", vsz / 1024); sb_kb(s, "VmSize:", vsz / 1024);
    sb_kb(s, "VmHWM:", rss * 4); sb_kb(s, "VmRSS:", rss * 4);
    sb_kb(s, "RssAnon:", rss * 4); sb_kb(s, "RssFile:", 0); sb_kb(s, "RssShmem:", 0);
    sb_s(s, "Threads:\t"); sb_u(s, (uint64_t)nthreads_of(q));
    thread_t *mt = t ? t : thread_of(q, q->pid);
    sb_s(s, "\nSigPnd:\t"); sb_x(s, mt ? mt->sig_pending : 0, 16);
    sb_s(s, "\nShdPnd:\t"); sb_x(s, q->sig_pending, 16);
    sb_s(s, "\nSigBlk:\t"); sb_x(s, mt ? mt->sigmask : 0, 16);
    uint64_t ign = 0, cgt = 0;
    for (int i = 1; i < NSIG; i++) {
        if (q->sigact[i].handler == SIG_IGN) ign |= SIGBIT(i);
        else if (q->sigact[i].handler > SIG_IGN) cgt |= SIGBIT(i);
    }
    sb_s(s, "\nSigIgn:\t"); sb_x(s, ign, 16); sb_s(s, "\nSigCgt:\t"); sb_x(s, cgt, 16);
    sb_s(s, "\nCpus_allowed:\t1\nCpus_allowed_list:\t0\nvoluntary_ctxt_switches:\t0\nnonvoluntary_ctxt_switches:\t0\n");
}
static void put_cmdline(sbuf_t *s, proc_t *q) {
    if (q->state == P_ZOMBIE) return;
    if (!q->cmdline_len) { sb_s(s, q->name); sb_c(s, 0); return; }
    for (int i = 0; i < q->cmdline_len; i++) sb_c(s, q->cmdline[i]);
}
static void put_maps(sbuf_t *s, proc_t *q) {
    uint64_t a, e; int kind; const char *name;
    uint64_t brk = q->mm ? mm_brk_start(q->mm) : 0;
    for (int i = 0; q->mm && mm_vma_get(q->mm, i, &a, &e, &kind, &name); i++) {
        sb_x(s, a, 8); sb_c(s, '-'); sb_x(s, e, 8);
        sb_s(s, kind != 1 ? " rw-s 00000000 00:00 0" : " rwxp 00000000 00:00 0");
        if (name) { sb_s(s, "          "); sb_s(s, name); }
        else if (e == USER_STACK_TOP) sb_s(s, "          [stack]");
        else if (brk && a <= brk && brk <= e) sb_s(s, "          [heap]");
        sb_c(s, '\n');
    }
}
/* The mounts, with the device the root file system really is on (disk.c). */
static void put_rootdev(sbuf_t *s) {
    extern int disk_root(void), disk_root_part(void);
    extern void blk_part_name(int, int, char *, int);
    char nm[24]; blk_part_name(disk_root(), disk_root_part(), nm, sizeof nm);
    sb_s(s, "/dev/"); sb_s(s, nm);
}
static void put_mounts(sbuf_t *s) {
    put_rootdev(s);
    sb_s(s, " / ext2 rw,relatime 0 0\nproc /proc proc rw,nosuid,nodev,noexec,relatime 0 0\n"
            "devtmpfs /dev devtmpfs rw,relatime 0 0\nsysfs /sys sysfs rw,nosuid,nodev,noexec,relatime 0 0\n");
}
/* the same as /proc/<pid>/mountinfo (udisks, systemd-style tools read it) */
static void put_mountinfo(sbuf_t *s) {
    extern int disk_root(void), disk_root_part(void);
    extern int blk_major(int);
    sb_s(s, "1 0 "); sb_u(s, (uint64_t)blk_major(disk_root())); sb_c(s, ':'); sb_u(s, (uint64_t)(disk_root() * 16 + disk_root_part() + 1));
    sb_s(s, " / / rw,relatime shared:1 - ext2 "); put_rootdev(s); sb_s(s, " rw\n");
    sb_s(s, "2 1 0:4 / /proc rw,nosuid,nodev,noexec,relatime shared:2 - proc proc rw\n"
            "3 1 0:5 / /dev rw,relatime shared:3 - devtmpfs devtmpfs rw\n"
            "4 1 0:6 / /sys rw,nosuid,nodev,noexec,relatime shared:4 - sysfs sysfs rw\n");
}
/* What a thread is blocked in, as Linux shows it: "nr x0" or "running". */
static void put_syscall(sbuf_t *s, proc_t *q, thread_t *t) {
    if (!t) for (int i = 0; i < MAX_THREADS && !t; i++) { thread_t *c = thread_iter(i); if (c && c->proc == q && c->tid == q->pid) t = c; }
    if (!t || !t->in_syscall) {                        /* "-1 sp pc", as Linux */
        extern int task_user_regs(int, uint64_t *, uint64_t *);
        uint64_t pc, sp;
        if (t && t != thread_current() && task_user_regs(t->task, &pc, &sp)) {
            sb_s(s, "-1 0x"); sb_x(s, sp, 1); sb_s(s, " 0x"); sb_x(s, pc, 1); sb_c(s, '\n');
        } else sb_s(s, "running\n");
        return;
    }
    sb_u(s, (uint64_t)t->sys_nr); sb_s(s, " 0x");
    for (int i = 60; i >= 0; i -= 4) { int d = (int)((t->sys_x0 >> i) & 15); if (d || i == 0 || (t->sys_x0 >> i)) sb_c(s, (char)(d < 10 ? '0' + d : 'a' + d - 10)); }
    sb_c(s, '\n');
}
/* A per-process (or per-thread when t != NULL) file named `name`. */
static int proc_file(sbuf_t *s, proc_t *q, thread_t *t, const char *name) {
    if (seq(name, "stat")) put_stat(s, q, t);
    else if (seq(name, "statm")) put_statm(s, q);
    else if (seq(name, "status")) put_status(s, q, t);
    else if (seq(name, "cmdline")) put_cmdline(s, q);
    else if (seq(name, "comm")) { sb_s(s, t && t->comm[0] ? t->comm : q->name); sb_c(s, '\n'); }
    else if (seq(name, "environ") || seq(name, "auxv")) { }
    else if (seq(name, "maps")) put_maps(s, q);
    else if (seq(name, "mounts")) put_mounts(s);
    else if (seq(name, "mountinfo")) put_mountinfo(s);
    else if (seq(name, "oom_score_adj") || seq(name, "oom_score")) sb_s(s, "0\n");
    else if (seq(name, "syscall")) put_syscall(s, q, t);
    else if (seq(name, "uid_map") || seq(name, "gid_map")) {         /* user namespace id maps */
        userns_t *u = q->ns.user; int g = name[0] == 'g';
        uint32_t in = 0, out = 0, cnt = 4294967295u; int set = 1;
        if (u) { set = g ? u->gid_set : u->uid_set; in = g ? u->gid_in : u->uid_in; out = g ? u->gid_out : u->uid_out; cnt = g ? u->gid_cnt : u->uid_cnt; }
        if (set) {
            uint32_t v[3] = { in, out, cnt };
            for (int k = 0; k < 3; k++) {
                char d[12]; int m = 0; uint32_t x = v[k]; do { d[m++] = (char)('0' + x % 10); x /= 10; } while (x);
                for (int pad = m; pad < 10; pad++) sb_c(s, ' ');
                while (m) sb_c(s, d[--m]);
                sb_c(s, k < 2 ? ' ' : '\n');
            }
        }
    }
    else if (seq(name, "setgroups")) sb_s(s, q->ns.user && q->ns.user->setgroups_deny ? "deny\n" : "allow\n");
    else return 0;
    return 1;
}
static const char *proc_files[] = { "stat", "statm", "status", "cmdline", "comm", "environ", "auxv",
                                    "maps", "mounts", "mountinfo", "oom_score", "oom_score_adj", "syscall", "uid_map", "gid_map", "setgroups", 0 };

/* lstat-style mode of a /proc path (links report S_IFLNK). 1 = exists. */
int procfs_stat(const char *path, uint16_t *mode) {
    if (seq(path, "/proc/self") || seq(path, "/proc/thread-self")) { *mode = 0120777; return 1; }
    char p[256]; canon(path, p);
    char t[256];
    if (procfs_readlink(p, t, sizeof t) >= 0) { *mode = 0120777; return 1; }
    long err = 0;
    file_t *f = procfs_open(p, &err);
    if (!f) return 0;
    *mode = f->mode;
    file_put(f);
    return 1;
}

file_t *procfs_open(const char *path, long *err) {
    char p[256]; canon(path, p);
    if (seq(p, "/proc")) {
        file_t *f = new_dir("/proc");
        if (!f) { *err = -12; return 0; }
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *q = proc_iter(i);
            if (!q || q->state == P_FREE) continue;
            char num[12]; sbuf_t n = { num, 0, 12 }; sb_u(&n, (uint64_t)q->pid); num[n.n] = 0;
            dir_add(f, num, 1);
        }
        dir_add_lnk(f, "self"); dir_add_lnk(f, "thread-self"); dir_add(f, "sys", 1); dir_add(f, "net", 1);
        const char *files[] = { "meminfo", "uptime", "loadavg", "stat", "cpuinfo", "version", "mounts", "filesystems", "partitions", 0 };
        for (int i = 0; files[i]; i++) dir_add(f, files[i], 0);
        return f;
    }
    if (seq(p, "/proc/sys")) { file_t *f = new_dir(p); if (f) { dir_add(f, "kernel", 1); dir_add(f, "fs", 1); } else *err = -12; return f; }
    if (seq(p, "/proc/sys/fs")) { file_t *f = new_dir(p); if (f) { dir_add(f, "nr_open", 0); dir_add(f, "file-nr", 0); dir_add(f, "binfmt_misc", 1); dir_add(f, "inotify", 1); } else *err = -12; return f; }
    if (seq(p, "/proc/sys/fs/inotify")) {
        file_t *f = new_dir(p);
        if (f) { dir_add(f, "max_queued_events", 0); dir_add(f, "max_user_instances", 0); dir_add(f, "max_user_watches", 0); } else *err = -12;
        return f;
    }
    {   /* binfmt_misc (binfmt.c): register (write-only), status and one file per entry */
        extern int binfmt_count(void), binfmt_exists(const char *), binfmt_text(const char *, char *, int);
        extern const char *binfmt_name(int);
        static const char bm[] = "/proc/sys/fs/binfmt_misc";
        if (seq(p, bm)) {
            file_t *f = new_dir(p);
            if (!f) { *err = -12; return 0; }
            dir_add(f, "register", 0); dir_add(f, "status", 0);
            for (int i = 0, n = binfmt_count(); i < n; i++) dir_add(f, binfmt_name(i), 0);
            return f;
        }
        int k = 0; while (bm[k] && p[k] == bm[k]) k++;
        if (!bm[k] && p[k] == '/') {
            const char *name = p + k + 1;
            if (!seq(name, "register") && !seq(name, "status") && !binfmt_exists(name)) { *err = -2; return 0; }
            sbuf_t t = { kmalloc(1024), 0, 1024 };
            if (!t.b) { *err = -12; return 0; }
            t.n = binfmt_text(name, t.b, 1024); if (t.n < 0) t.n = 0;
            file_t *f = text_file(&t);
            if (f) {
                f->mode = seq(name, "register") ? 0100200 : 0100644;
                int j = 0; for (; p[j] && j < 255; j++) f->path[j] = p[j]; f->path[j] = 0;   /* writes go by name */
            }
            return f;
        }
    }
    if (seq(p, "/proc/sys/kernel")) {
        file_t *f = new_dir(p);
        if (!f) { *err = -12; return 0; }
        const char *k[] = { "hostname", "osrelease", "ostype", "pid_max", "threads-max", "version", "hyena_stack_peak", 0 };
        for (int i = 0; k[i]; i++) dir_add(f, k[i], 0);
        return f;
    }

    const char *rest = p + 6;
    int pid = parse_num(rest, &rest);
    if (pid > 0) {
        proc_t *q = proc_by_pid(pid);
        if (!q) { *err = -2; return 0; }
        /* links: open what they point to */
        char t[256]; int tl = procfs_readlink(p, t, sizeof t - 1);
        if (tl >= 0) {
            t[tl] = 0;
            if (t[0] != '/') { *err = -2; return 0; }
            return file_open_path(t, 0, 0, err);
        }
        if (!*rest) {
            file_t *f = new_dir(p);
            if (!f) { *err = -12; return 0; }
            for (int i = 0; proc_files[i]; i++) dir_add(f, proc_files[i], 0);
            dir_add(f, "task", 1); dir_add(f, "fd", 1); dir_add(f, "fdinfo", 1); dir_add(f, "ns", 1);
            dir_add_lnk(f, "exe"); dir_add_lnk(f, "cwd"); dir_add_lnk(f, "root");
            return f;
        }
        if (seq(rest, "/ns")) {                        /* namespaces: kind:[id] links */
            extern const char *const ns_kinds[];
            file_t *f = new_dir(p);
            if (!f) { *err = -12; return 0; }
            for (int i = 0; ns_kinds[i]; i++) dir_add_lnk(f, ns_kinds[i]);
            return f;
        }
        if (seq(rest, "/fdinfo")) {                    /* empty (sandboxes chroot into it) */
            file_t *f = new_dir(p);
            if (!f) { *err = -12; return 0; }
            return f;
        }
        if (seq(rest, "/fd")) {
            file_t *f = new_dir(p);
            if (!f) { *err = -12; return 0; }
            for (int fd = 0; q->fds && fd < q->fds->cap; fd++) {
                if (!q->fds->f[fd]) continue;
                char num[12]; sbuf_t n = { num, 0, 12 }; sb_u(&n, (uint64_t)fd); num[n.n] = 0;
                dir_add_lnk(f, num);
            }
            return f;
        }
        if (seq(rest, "/task")) {
            file_t *f = new_dir(p);
            if (!f) { *err = -12; return 0; }
            for (int i = 0; i < MAX_THREADS; i++) {
                thread_t *th = thread_iter(i);
                if (!th || th->proc != q) continue;
                char num[12]; sbuf_t n = { num, 0, 12 }; sb_u(&n, (uint64_t)th->tid); num[n.n] = 0;
                dir_add(f, num, 1);
            }
            return f;
        }
        thread_t *th = 0;
        if (starts(rest, "/task/")) {
            const char *r2; int tid = parse_num(rest + 6, &r2);
            th = tid > 0 ? thread_of(q, tid) : 0;
            if (!th) { *err = -2; return 0; }
            rest = r2;
            if (!*rest) {
                file_t *f = new_dir(p);
                if (!f) { *err = -12; return 0; }
                for (int i = 0; proc_files[i]; i++) dir_add(f, proc_files[i], 0);
                dir_add_lnk(f, "exe"); dir_add_lnk(f, "cwd");
                return f;
            }
        }
        if (*rest != '/') { *err = -2; return 0; }
        int cap = 16384;
        if (seq(rest + 1, "maps")) {                   /* thousands of mappings (Qt apps): measure first */
            sbuf_t m = { 0, 0, 1 << 30 };
            put_maps(&m, q);
            if (m.n + 8192 > cap) cap = m.n + 8192;   /* room for mappings added meanwhile */
        }
        sbuf_t s = { kmalloc((uint64_t)cap), 0, cap };
        if (!s.b) { *err = -12; return 0; }
        if (!proc_file(&s, q, th, rest + 1)) { kfree(s.b); *err = -2; return 0; }
        file_t *tf = text_file(&s);
        if (tf) { int k = 0; for (; p[k] && k < 255; k++) tf->path[k] = p[k]; tf->path[k] = 0; }   /* writable ones: by name */
        return tf;
    }

    /* fixed directories of /sys and /proc/net: entries, a trailing '/' marks a directory */
    static const char *const fixed_dirs[][2] = {
        { "/sys", "devices/ class/" },
        { "/sys/devices", "system/" },
        { "/sys/devices/system", "cpu/" },
        { "/sys/devices/system/cpu", "cpu0/ possible present online kernel_max" },
        { "/sys/devices/system/cpu/cpu0", "" },
        { "/sys/class", "net/" },
        { "/sys/class/net", "lo/ eth0/" },
        { "/sys/class/net/lo", "address mtu operstate carrier type statistics/" },
        { "/sys/class/net/eth0", "address mtu operstate carrier type statistics/" },
        { "/sys/class/net/lo/statistics", NETSTAT_FILES },
        { "/sys/class/net/eth0/statistics", NETSTAT_FILES },
        { "/proc/net", "dev" },
    };
    for (unsigned i = 0; i < sizeof fixed_dirs / sizeof fixed_dirs[0]; i++) {
        if (!seq(p, fixed_dirs[i][0])) continue;
        file_t *f = new_dir(p);
        if (!f) { *err = -12; return 0; }
        const char *e = fixed_dirs[i][1];
        while (*e) {
            char name[32]; int n = 0;
            while (*e && *e != ' ' && *e != '/' && n < 31) name[n++] = *e++;
            name[n] = 0;
            int dir = *e == '/'; if (dir) e++;
            while (*e == ' ') e++;
            if (n) dir_add(f, name, dir);
        }
        return f;
    }

    sbuf_t s = { kmalloc(8192), 0, 8192 };
    if (!s.b) { *err = -12; return 0; }
    extern uint64_t g_net_rx_bytes, g_net_rx_packets, g_net_tx_bytes, g_net_tx_packets, g_net_tx_errors;
    extern unsigned char g_mac[6];
    int eth = starts(p, "/sys/class/net/eth0/"), lo = starts(p, "/sys/class/net/lo/");
    const char *nf = (eth || lo) ? p + (eth ? sizeof "/sys/class/net/eth0/" : sizeof "/sys/class/net/lo/") - 1 : "";
    uint64_t total_kb = pmm_get_total() * 4, free_kb = pmm_get_free() * 4;
    if (seq(p, "/proc/meminfo")) {
        sb_kb(&s, "MemTotal:", total_kb); sb_kb(&s, "MemFree:", free_kb); sb_kb(&s, "MemAvailable:", free_kb);
        sb_kb(&s, "Buffers:", 0); sb_kb(&s, "Cached:", 0); sb_kb(&s, "SwapCached:", 0);
        sb_kb(&s, "Active:", total_kb - free_kb); sb_kb(&s, "Inactive:", 0);
        sb_kb(&s, "SwapTotal:", 0); sb_kb(&s, "SwapFree:", 0); sb_kb(&s, "Shmem:", 0);
        sb_kb(&s, "SReclaimable:", 0);
    } else if (seq(p, "/proc/uptime")) {
        sb_u(&s, g_ticks / 100); sb_c(&s, '.'); sb_u(&s, (g_ticks % 100) / 10); sb_u(&s, g_ticks % 10); sb_c(&s, ' ');
        uint64_t idle = sched_idle_ticks();
        sb_u(&s, idle / 100); sb_c(&s, '.'); sb_u(&s, (idle % 100) / 10); sb_u(&s, idle % 10); sb_c(&s, '\n');
    } else if (seq(p, "/proc/loadavg")) {
        int n = 0, run = 0, last = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *q = proc_iter(i);
            if (!q || q->state != P_RUN) continue;
            n += nthreads_of(q); if (state_of(q, 0) == 'R') run++;
            if (q->pid > last) last = q->pid;
        }
        sb_s(&s, "0.00 0.00 0.00 "); sb_u(&s, (uint64_t)run); sb_c(&s, '/'); sb_u(&s, (uint64_t)n);
        sb_c(&s, ' '); sb_u(&s, (uint64_t)last); sb_c(&s, '\n');
    } else if (seq(p, "/proc/stat")) {
        uint64_t user = 0, sys = 0, idle = sched_idle_ticks();
        int nproc = 0, running = 0;
        for (int i = 0; i < MAX_PROCS; i++) {
            proc_t *q = proc_iter(i);
            if (!q || q->state == P_FREE) continue;
            uint64_t u, st; proc_times(q, &u, &st); user += u + q->cutime; sys += st + q->cstime;
            nproc++; if (state_of(q, 0) == 'R') running++;
        }
        /* kernel tasks (compositor, network) are charged as system time */
        uint64_t busy = g_ticks > idle ? g_ticks - idle : 0;
        if (busy > user + sys) sys = busy - user;
        for (int line = 0; line < 2; line++) {
            sb_s(&s, line ? "cpu0 " : "cpu  "); sb_u(&s, user); sb_s(&s, " 0 "); sb_u(&s, sys); sb_c(&s, ' ');
            sb_u(&s, idle); sb_s(&s, " 0 0 0 0 0 0\n");
        }
        sb_s(&s, "intr 0\nctxt 0\nbtime "); sb_u(&s, g_wall_time > g_ticks / 100 ? g_wall_time - g_ticks / 100 : 0);
        sb_s(&s, "\nprocesses "); sb_u(&s, (uint64_t)nproc);
        sb_s(&s, "\nprocs_running "); sb_u(&s, (uint64_t)(running ? running : 1));
        sb_s(&s, "\nprocs_blocked 0\n");
    } else if (seq(p, "/proc/cpuinfo")) {
        uint64_t midr; __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
        sb_s(&s, "processor\t: 0\nBogoMIPS\t: 48.00\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 atomics\n");
        sb_s(&s, "CPU implementer\t: 0x"); sb_x(&s, (midr >> 24) & 0xFF, 2);
        sb_s(&s, "\nCPU architecture: 8\nCPU variant\t: 0x"); sb_x(&s, (midr >> 20) & 0xF, 1);
        sb_s(&s, "\nCPU part\t: 0x"); sb_x(&s, (midr >> 4) & 0xFFF, 3);
        sb_s(&s, "\nCPU revision\t: "); sb_u(&s, midr & 0xF);
        sb_s(&s, "\nmodel name\t: ");
        sb_s(&s, ((midr >> 24) & 0xFF) == 0x61 ? "Apple Silicon (virtualized)" : "ARMv8-A (virtualized)");
        sb_c(&s, '\n');
    } else if (seq(p, "/proc/version") || seq(p, "/proc/sys/kernel/version")) {
        sb_s(&s, "Linux version 6.1.0-hyenaos (HyenaOS 0.9 \"Savanna\") #1 SMP aarch64\n");
    } else if (seq(p, "/proc/mounts")) {
        put_mounts(&s);
    } else if (seq(p, "/proc/filesystems")) {
        sb_s(&s, "nodev\tproc\nnodev\tdevtmpfs\n\text2\n\tvfat\n");
    } else if (seq(p, "/proc/sys/kernel/hyena_stack_peak")) {    /* deepest kernel stack use, bytes */
        extern uint64_t sched_stack_peak(void);
        sb_u(&s, sched_stack_peak()); sb_s(&s, "\n");
    } else if (seq(p, "/proc/sys/kernel/threads-max")) {
        sb_u(&s, (uint64_t)g_max_tasks); sb_s(&s, "\n");
    } else if (seq(p, "/proc/sys/fs/inotify/max_queued_events")) {
        extern int g_inotify_max_queued; sb_u(&s, (uint64_t)g_inotify_max_queued); sb_s(&s, "\n");
    } else if (seq(p, "/proc/sys/fs/inotify/max_user_instances")) {
        extern int g_inotify_max_instances; sb_u(&s, (uint64_t)g_inotify_max_instances); sb_s(&s, "\n");
    } else if (seq(p, "/proc/sys/fs/inotify/max_user_watches")) {
        extern int g_inotify_max_watches; sb_u(&s, (uint64_t)g_inotify_max_watches); sb_s(&s, "\n");
    } else if (seq(p, "/proc/sys/fs/nr_open")) {
        sb_u(&s, NR_OPEN); sb_s(&s, "\n");
    } else if (seq(p, "/proc/sys/kernel/pid_max")) {
        sb_s(&s, "4194304\n");
    } else if (seq(p, "/proc/sys/kernel/osrelease")) {
        sb_s(&s, "6.1.0-hyenaos\n");
    } else if (seq(p, "/proc/sys/kernel/ostype")) {
        sb_s(&s, "Linux\n");
    } else if (seq(p, "/proc/sys/kernel/hostname")) {
        sb_s(&s, "hyena\n");
    } else if (seq(p, "/proc/partitions")) {             /* disks and GPT partitions (disk.c) */
        extern int disk_count(void), disk_nparts(int), disk_extent(int, int, uint64_t *, uint64_t *), blk_major(int);
        extern void blk_part_name(int, int, char *, int);
        sb_s(&s, "major minor  #blocks  name\n\n");
        for (int d = 0; d < disk_count(); d++)
            for (int q = -1; q < disk_nparts(d); q++) {
                uint64_t first, sectors; char nm[24];
                if (!disk_extent(d, q, &first, &sectors)) continue;
                blk_part_name(d, q, nm, sizeof nm);
                sb_c(&s, ' '); sb_u(&s, (uint64_t)blk_major(d)); sb_c(&s, ' '); sb_u(&s, (uint64_t)(d * 16 + q + 1)); sb_c(&s, ' ');
                sb_u(&s, sectors / 2); sb_c(&s, ' '); sb_s(&s, nm);
                sb_c(&s, '\n');
            }
    } else if (seq(p, "/proc/sys/kernel/hyena_root")) {  /* the device holding the root file system */
        extern int disk_root(void), disk_root_part(void);
        extern void blk_part_name(int, int, char *, int);
        char nm[24]; blk_part_name(disk_root(), disk_root_part(), nm, sizeof nm);
        sb_s(&s, nm); sb_c(&s, '\n');
    } else if (seq(p, "/proc/sys/fs/file-nr")) {
        sb_s(&s, "0\t0\t"); sb_u(&s, NR_OPEN); sb_s(&s, "\n");
    } else if (seq(p, "/sys/devices/system/cpu/possible") || seq(p, "/sys/devices/system/cpu/present") ||
               seq(p, "/sys/devices/system/cpu/online")) {
        sb_s(&s, "0\n");                                        /* one CPU (see /proc/cpuinfo) */
    } else if (seq(p, "/sys/devices/system/cpu/kernel_max")) {
        sb_s(&s, "0\n");
    } else if (seq(p, "/proc/net/dev")) {
        sb_s(&s, "Inter-|   Receive                                                |  Transmit\n"
                 " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n"
                 "    lo: 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0 0\n  eth0: ");
        sb_u(&s, g_net_rx_bytes); sb_c(&s, ' '); sb_u(&s, g_net_rx_packets); sb_s(&s, " 0 0 0 0 0 0 ");
        sb_u(&s, g_net_tx_bytes); sb_c(&s, ' '); sb_u(&s, g_net_tx_packets); sb_c(&s, ' ');
        sb_u(&s, g_net_tx_errors); sb_s(&s, " 0 0 0 0 0\n");
    } else if ((eth || lo) && seq(nf, "address")) {
        if (lo) sb_s(&s, "00:00:00:00:00:00");
        else for (int i = 0; i < 6; i++) { if (i) sb_c(&s, ':'); sb_x(&s, g_mac[i], 2); }
        sb_c(&s, '\n');
    } else if ((eth || lo) && seq(nf, "mtu")) {
        sb_s(&s, lo ? "65536\n" : "1500\n");
    } else if ((eth || lo) && seq(nf, "operstate")) {
        sb_s(&s, lo ? "unknown\n" : "up\n");
    } else if ((eth || lo) && seq(nf, "carrier")) {
        sb_s(&s, "1\n");
    } else if ((eth || lo) && seq(nf, "type")) {
        sb_s(&s, lo ? "772\n" : "1\n");                      /* ARPHRD_LOOPBACK, ARPHRD_ETHER */
    } else if ((eth || lo) && starts(nf, "statistics/")) {
        const char *k = nf + 11;
        uint64_t v = 0;
        if (eth && seq(k, "rx_bytes")) v = g_net_rx_bytes;
        else if (eth && seq(k, "rx_packets")) v = g_net_rx_packets;
        else if (eth && seq(k, "tx_bytes")) v = g_net_tx_bytes;
        else if (eth && seq(k, "tx_packets")) v = g_net_tx_packets;
        else if (eth && seq(k, "tx_errors")) v = g_net_tx_errors;
        else if (!seq(k, "rx_errors") && !seq(k, "tx_errors") && !seq(k, "rx_dropped") && !seq(k, "tx_dropped") &&
                 !seq(k, "rx_bytes") && !seq(k, "rx_packets") && !seq(k, "tx_bytes") && !seq(k, "tx_packets")) { kfree(s.b); *err = -2; return 0; }
        sb_u(&s, v); sb_c(&s, '\n');
    } else { kfree(s.b); *err = -2; return 0; }
    return text_file(&s);
}
