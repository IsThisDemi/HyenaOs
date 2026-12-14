/* proc.h — processes, file objects and descriptor tables (ARM64 kernel). */
#pragma once
#include <stdint.h>

struct mm;
struct tty;

/* ── Files ─────────────────────────────────────────────────────────────── */
enum { F_NONE, F_REG, F_DIR, F_PIPE_R, F_PIPE_W, F_TTY, F_CONSOLE, F_NULL, F_ZERO,
       F_RANDOM, F_TCP, F_UDP, F_WM, F_TEXT,
       F_EPOLL, F_EVENTFD, F_TIMERFD, F_SIGNALFD, F_UNIX, F_SHM, F_PTM, F_CLIP, F_NETLINK, F_INOTIFY, F_BLKDEV };

/* poll(2) event bits (Linux values) */
#define POLLIN    0x001
#define POLLPRI   0x002
#define POLLOUT   0x004
#define POLLERR   0x008
#define POLLHUP   0x010
#define POLLNVAL  0x020
#define POLLRDHUP 0x2000

typedef struct pipe { uint8_t *buf; uint32_t head, tail, count; int readers, writers; uint32_t gen; } pipe_t;  /* gen: epoll ET */

typedef struct file {
    int      refs, kind, flags;
    uint64_t off;
    char     path[256];
    uint8_t *data; uint64_t size, cap; int dirty;     /* F_REG, F_DIR, F_TEXT */
    uint16_t mode;                                    /* st_mode for stat     */
    pipe_t  *pipe;
    struct tty *tty;
    int      conn; uint32_t dip; uint16_t dport;      /* sockets              */
    int      wm;                                      /* window id            */
    void    *priv;                                    /* epoll/eventfd/timerfd/signalfd/unix */
    struct vnode *vn;                                 /* F_REG: shared file contents */
} file_t;

/* The cached contents of a regular file, shared by every open of it so that
 * writes are visible to other readers at once (file.c).  Contents live in
 * 4 KB frames loaded from disk on first use: no large contiguous buffers,
 * so files of hundreds of MB are fine. */
typedef struct vnode {
    char     path[256];                 /* a name of it (FAT32: the key)                  */
    uint32_t ino;                       /* ext2 inode (the key), 0 on FAT32               */
    uint8_t **pages; uint64_t npages;   /* kernel VA of each 4 KB page, NULL = not loaded */
    uint64_t size;                      /* current length                                 */
    uint64_t backed;                    /* [0, backed) can still be read from the disk    */
    uint64_t lru;                       /* last close, for eviction                       */
    uint32_t mtime; int mtime_fixed;    /* modification time while dirty; set by utimens  */
    int      mapped;                    /* VMAs mapping its pages: frames must stay       */
    int      refs, dirty, deleted;
    uint32_t disk_blocks;               /* ext2 blocks the inode holds (data + indirect)  */
    uint32_t resv;                      /* blocks reserved for growth not yet written     */
    int      wb_err;                    /* last write-back error (-ENOSPC), for fsync     */
    struct vnode *next;
} vnode_t;
vnode_t *vnode_get(const char *path, uint64_t size);   /* +1 reference */
void     vnode_put(vnode_t *v);
long     vnode_read(vnode_t *v, uint64_t off, uint8_t *buf, uint64_t n);
uint32_t file_event_gen(file_t *f);
/* inotify.c: what file-system calls report (fsnotify) */
extern volatile int g_inotify_active;
void     fsnotify(const char *path, uint32_t ino, uint32_t mask, uint32_t cookie, int isdir, int gone);
uint32_t fsnotify_cookie(void);
#define FSN_ACCESS 0x1u
#define FSN_MODIFY 0x2u
#define FSN_ATTRIB 0x4u
#define FSN_CLOSE_WRITE 0x8u
#define FSN_CLOSE_NOWRITE 0x10u
#define FSN_OPEN 0x20u
#define FSN_MOVED_FROM 0x40u
#define FSN_MOVED_TO 0x80u
#define FSN_CREATE 0x100u
#define FSN_DELETE 0x200u                   /* per-object event counter (epoll ET) */
void     vnode_prepare_unlink(const char *path);        /* load it before the inode goes */
uint64_t file_size(file_t *f);
long     vnode_sync_path(const char *path);              /* write back if cached */
void     vnode_sync_all(void);
int      vnode_size(const char *path, uint64_t *size);   /* size of a cached file */
void     vnode_renamed(const char *from, const char *to);

/* System limits, as Linux sizes them (docs/PLAN.md, "Limits"):
 *   tasks (threads, processes): RAM / (8 × kernel stack) — kernel stacks may
 *   take at most 1/8 of memory — within TASK_CEIL; computed at boot;
 *   pid_max 4194304 (the 64-bit maximum), pids wrap and skip those in use;
 *   open files: soft 1024 / hard 4096 per process (RLIMIT_NOFILE), at most
 *   NR_OPEN; the descriptor table grows on demand. */
#define TASK_CEIL 32768
extern int g_max_tasks;
#define MAX_PROCS   g_max_tasks
#define MAX_THREADS g_max_tasks
#define PID_MAX   4194304
#define NOFILE_SOFT 1024
#define NOFILE_HARD 4096
#define NR_OPEN   1048576
#define RLIM_INF  (~0ull)
#define NRLIM 16
typedef struct fdtab { file_t **f; uint8_t *cloexec; int cap; } fdtab_t;   /* grows by doubling */
int fdtab_reserve(fdtab_t *t, int fd);           /* room for descriptor `fd`: 0 or -EMFILE/-ENOMEM */

/* ── Processes and threads ─────────────────────────────────────────────── */
enum { P_FREE = 0, P_RUN, P_ZOMBIE, P_REAPED };   /* P_REAPED: claimed by one waiter, being freed */
#define NSIG 65
typedef struct { uint64_t handler, flags, restorer, mask; } ksigaction_t;
#define SIG_DFL 0
#define SIG_IGN 1
#define SA_SIGINFO   0x00000004
#define SA_ONSTACK   0x08000000
#define SA_RESTORER  0x04000000
#define SA_RESTART   0x10000000
#define SA_NODEFER   0x40000000
#define SA_RESETHAND 0x80000000
#define SIGBIT(s) (1ull << ((s) - 1))

struct proc;
typedef struct thread {
    int      tid, task;                  /* thread id, scheduler slot          */
    uint64_t ujb[14];                    /* syscall recovery point (kjmp_set)  */
    int      ujb_on;                     /* inside a syscall: EFAULT, not death */
    void    *dir_target; uint64_t dir_ino;   /* directory listing being built (file.c dir_cb) */
    uint64_t fault_far, fault_esr;           /* the abort being handled (ESR/FAR may change meanwhile) */
    struct proc *proc;
    uint64_t sigmask;                    /* blocked signals                    */
    uint64_t sig_pending;                /* thread-directed signals (tgkill)   */
    uint64_t saved_mask; int has_saved_mask;   /* sigsuspend/ppoll            */
    uint64_t clear_tid;                  /* CLONE_CHILD_CLEARTID address       */
    int      in_syscall; uint64_t sys_x0; long sys_nr;   /* for SA_RESTART     */
    uint64_t utime, stime;               /* CPU time in ticks (1/100 s)        */
    char     comm[16];                   /* PR_SET_NAME (empty: the process's)  */
    int      nstid;                      /* tid inside its pid namespace (0 = tid) */
    void    *seccomp;                    /* filter chain (seccomp.c), inherited */
    int      seccomp_strict, no_new_privs;
    struct { uint64_t addr; int nr, err, pending; } sigsys;   /* SECCOMP_RET_TRAP */
} thread_t;

/* Credentials (cred.c): real, effective and saved ids, supplementary groups. */
#define NGROUPS 16
typedef struct cred {
    uint32_t uid, euid, suid, gid, egid, sgid;
    int      ngroups; uint32_t groups[NGROUPS];
} cred_t;

/* Namespaces (ns.c).  NULL / 0 = the initial ones. */
typedef struct userns {
    int refs; uint32_t id, owner;
    struct userns *parent;
    uint32_t uid_in, uid_out, uid_cnt, gid_in, gid_out, gid_cnt;
    int uid_set, gid_set, setgroups_deny;
} userns_t;
typedef struct pidns { int refs; uint32_t id; int next; struct pidns *parent; } pidns_t;

typedef struct proc {
    int      state, pid, ppid, pgid, sid;
    cred_t   cred;
    struct { userns_t *user; pidns_t *pid, *pid_children; uint32_t net, ipc, mnt, uts, cgroup; } ns;
    int      nspid;                      /* pid inside its pid namespace       */
    int      fs_group;                   /* CLONE_FS: shares root, cwd, umask  */
    char     root[256];                  /* chroot ("" = the real root)        */
    uint64_t cap_eff, cap_prm, cap_inh;  /* capabilities                       */
    int      status;                     /* wait() status once a zombie        */
    int      nthreads;
    int      group_exit; int exit_code;  /* exit_group in progress            */
    int      faults_logged;              /* kernel-log lines about its faults  */
    int      death_reported;             /* "[Segmentation fault]" printed     */
    struct mm *mm;
    fdtab_t *fds;
    struct tty *tty;                     /* controlling terminal               */
    char     cwd[256];
    char     name[32];
    ksigaction_t sigact[NSIG];
    uint64_t sig_pending;                /* process-directed signals           */
    uint32_t umask;
    int      nice;                       /* setpriority (not used by the scheduler yet) */
    int      nodump, pdeathsig;           /* prctl: not dumpable, parent-death signal */
    uint32_t persona;                    /* personality(2): PER_LINUX + flags        */
    uint64_t rlim[NRLIM][2];             /* resource limits: soft, hard              */
    uint64_t utime, stime;               /* CPU time of threads that exited    */
    uint64_t cutime, cstime;             /* CPU time of waited-for children    */
    uint64_t start_tick;
    char     exe[256];                   /* /proc/<pid>/exe                    */
    char     cmdline[512]; int cmdline_len;   /* argv, NUL-separated          */
} proc_t;

/* What execve finally loaded: after "#!" and binfmt_misc this is the
 * interpreter (/proc/<pid>/exe) and the rewritten argument vector. */
typedef struct { char exe[256]; char cmdline[512]; int cmdline_len; } exec_info_t;
void proc_set_exec_info(proc_t *p, const exec_info_t *ei);
proc_t   *proc_current(void);
thread_t *thread_current(void);
proc_t   *proc_by_pid(int pid);
/* ns.c */
int  proc_claim_zombie(proc_t *z);
void ns_inherit(proc_t *c, proc_t *p);
void ns_release(proc_t *p);
long ns_create(proc_t *c, proc_t *by, long flags, int is_unshare);
void ns_assign_pid(proc_t *c);
int  ns_assign_tid(proc_t *p, int tid);
int  ns_pid_of(proc_t *viewer, proc_t *q);
proc_t *ns_find_pid(proc_t *viewer, int vpid);
int  ns_getpid(proc_t *p), ns_getppid(proc_t *p);
uint32_t ns_uid_view(proc_t *p, uint32_t uid), ns_gid_view(proc_t *p, uint32_t gid);
void caps_for_exec(proc_t *p);
void ns_fs_propagate(proc_t *p);
/* cred.c */
const cred_t *cred_cur(void);                 /* the caller's (root for kernel tasks) */
int  cred_may(const cred_t *c, uint32_t mode, uint32_t fuid, uint32_t fgid, int want);   /* want: 4 r, 2 w, 1 x */
long cred_path_search(const char *abs);       /* -EACCES unless every ancestor is searchable */
long cred_may_create(const char *abs);        /* parent writable and searchable */
long cred_may_delete(const char *abs);        /* + the sticky-bit rule */
long cred_may_open(const char *abs, uint32_t mode, uint32_t fuid, uint32_t fgid, int flags);
proc_t   *proc_alloc(proc_t *parent);
thread_t *thread_alloc(proc_t *p);
void      proc_free(proc_t *p);
void      proc_signal_group(int pgid, int sig);
int       proc_kill(int pid, int sig);
int       thread_kill(int tid, int sig);
int       signal_pending(void);          /* deliverable signal or group exit   */
void      proc_exit(int code, const char *why);     /* exit_group            */
void      thread_exit(int code);                     /* exit (one thread)     */
struct mm *proc_mm(proc_t *p);
thread_t *thread_iter(int idx);
void      proc_times(proc_t *p, uint64_t *ut, uint64_t *st);

/* file layer (file.c) */
fdtab_t *fdtab_new(void);
fdtab_t *fdtab_dup(fdtab_t *src);
void     fdtab_free(fdtab_t *t);
void     fdtab_cloexec(fdtab_t *t);
int      fd_install(proc_t *p, file_t *f, int min, int cloexec);
file_t  *fd_get(int fd);
file_t  *file_new(int kind);
void     file_put(file_t *f);
file_t  *file_get(file_t *f);
file_t  *file_open_path(const char *abspath, int flags, int mode, long *err);
int      path_resolve(const char *cwd, const char *in, char *out, int outsz);
long     file_read(file_t *f, uint8_t *buf, long n);
long     file_write(file_t *f, const uint8_t *buf, long n);
int      file_poll(file_t *f);                       /* POLLIN | POLLOUT | …  */
void     task_wait_event(uint64_t max_ticks);
void     task_wake_events(void);

/* evfd.c — epoll, eventfd, timerfd, signalfd */
long evfd_read(file_t *f, uint8_t *buf, long n);
long evfd_write(file_t *f, const uint8_t *buf, long n);
int  evfd_poll(file_t *f);
void evfd_release(file_t *f);
long evfd_syscall(long nr, long a0, long a1, long a2, long a3, long a4, long a5);

/* shm.c — memory objects (memfd, /dev/shm, MAP_SHARED) */
void    *mobj_new(uint64_t size);
void     mobj_get(void *obj);
void     mobj_put(void *obj);
uint64_t mobj_size(void *obj);
long     mobj_resize(void *obj, uint64_t size);
uint64_t mobj_page(void *obj, uint64_t idx, int alloc);
long     shm_read(file_t *f, uint8_t *buf, long n);
long     shm_write(file_t *f, const uint8_t *buf, long n);
void     shm_release(file_t *f);
long     shm_memfd(const char *name, long flags);
file_t  *shm_open_path(const char *name, int flags, int mode, long *err);
int      shm_unlink_path(const char *name);

/* pty.c — pseudo-terminals */
file_t *pty_open_master(int flags, long *err);
file_t *pts_open(int n, int flags, long *err);
long    ptm_read(file_t *f, uint8_t *buf, long n);
long    ptm_write(file_t *f, const uint8_t *buf, long n);
int     ptm_poll(file_t *f);
long    ptm_ioctl(file_t *f, unsigned long req, void *arg);
void    ptm_release(file_t *f);
void    pts_release(file_t *f);
int     tty_pts(struct tty *t);
void    tty_file_path(file_t *f);

/* clip.c — system clipboard */
file_t  *clip_open(int flags, long *err);
long     clip_read(file_t *f, uint8_t *buf, long n);
long     clip_write(file_t *f, const uint8_t *buf, long n);
void     clip_release(file_t *f);
long     clip_ioctl(file_t *f, unsigned long req, void *arg);
void     clip_set(const char *data, uint32_t len);
char    *clip_get(uint32_t *len);

/* sock.c — AF_UNIX sockets and the socket system calls */
long unix_read(file_t *f, uint8_t *buf, long n);
long unix_write(file_t *f, const uint8_t *buf, long n);
int  unix_poll(file_t *f);
void unix_release(file_t *f);
int  unix_path_bound(const char *path);
int  unix_unbind_path(const char *path);
