/* ns.c — namespaces, capabilities and chroot.
 *
 * What a sandbox (Firefox's, bubblewrap-style tools) needs from Linux:
 *
 *   user namespaces  clone/unshare(CLONE_NEWUSER) by anyone: inside, the
 *                    process holds every capability over its own namespace
 *                    and maps ids with /proc/<pid>/{uid_map,gid_map,setgroups};
 *                    file access is still checked against the real ids
 *   pid namespaces   the first process is pid 1 inside; getpid/gettid/getppid,
 *                    kill and wait use the ids of the caller's namespace
 *   net namespaces   no interfaces: IPv4 sockets cannot reach anything
 *   ipc, mnt, uts    distinct identities (no System V IPC, mounts or
 *                    host names to separate yet)
 *   capabilities     capget/capset (version 3): root has all, others none,
 *                    a new user namespace's creator all within it
 *   chroot           a new root for path resolution (file.c path_resolve),
 *                    shared with CLONE_FS siblings, as Firefox's chroot helper
 *                    relies on
 *
 * Namespaces of init are NULL pointers; /proc/<pid>/ns/<kind> shows them. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern proc_t *proc_iter(int);

#define CLONE_FS        0x00000200
#define CLONE_NEWNS     0x00020000
#define CLONE_NEWCGROUP 0x02000000
#define CLONE_NEWUTS    0x04000000
#define CLONE_NEWIPC    0x08000000
#define CLONE_NEWUSER   0x10000000
#define CLONE_NEWPID    0x20000000
#define CLONE_NEWNET    0x40000000
#define NS_FLAGS (CLONE_NEWNS | CLONE_NEWCGROUP | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWUSER | CLONE_NEWPID | CLONE_NEWNET)
#define CAP_ALL ((1ull << 41) - 1)
#define CAP_SYS_CHROOT 18
#define CAP_SYS_ADMIN  21
#define OVERFLOW_ID 65534u

static uint32_t g_ns_next = 4026532000u;          /* ids of new namespaces (init's are below) */
static uint32_t new_id(void) { return g_ns_next++; }

/* ── objects ─────────────────────────────────────────────────────────── */
userns_t *userns_new(userns_t *parent, uint32_t owner) {
    userns_t *u = kmalloc(sizeof *u);
    if (!u) return 0;
    uint8_t *z = (uint8_t *)u; for (uint64_t i = 0; i < sizeof *u; i++) z[i] = 0;
    u->refs = 1; u->id = new_id(); u->parent = parent; u->owner = owner;
    if (parent) parent->refs++;
    return u;
}
void userns_put(userns_t *u) { while (u && --u->refs == 0) { userns_t *p = u->parent; kfree(u); u = p; } }
static pidns_t *pidns_new(pidns_t *parent) {
    pidns_t *n = kmalloc(sizeof *n);
    if (!n) return 0;
    n->refs = 1; n->id = new_id(); n->parent = parent; n->next = 0;
    if (parent) parent->refs++;
    return n;
}
static void pidns_put(pidns_t *n) { while (n && --n->refs == 0) { pidns_t *p = n->parent; kfree(n); n = p; } }
static void get_u(userns_t *u) { if (u) u->refs++; }
static void get_p(pidns_t *n) { if (n) n->refs++; }

void ns_inherit(proc_t *c, proc_t *p) {
    c->ns = p->ns;
    get_u(c->ns.user); get_p(c->ns.pid); get_p(c->ns.pid_children);
    for (int i = 0; i < 256; i++) c->root[i] = p->root[i];
    c->cap_eff = p->cap_eff; c->cap_prm = p->cap_prm; c->cap_inh = p->cap_inh;
}
void ns_release(proc_t *p) {
    userns_put(p->ns.user); pidns_put(p->ns.pid); pidns_put(p->ns.pid_children);
    p->ns.user = 0; p->ns.pid = p->ns.pid_children = 0;
}
/* Kernel-started processes and root's exec: full capabilities for root. */
void caps_for_exec(proc_t *p) {
    if (p->ns.user) return;                         /* keeps what it has in its namespace */
    if (p->cred.euid == 0) p->cap_eff = p->cap_prm = CAP_ALL;
    else p->cap_eff = p->cap_prm = 0;
}
int ns_capable(proc_t *p, int cap) {
    if (!p) return 1;
    if (!p->ns.user) return p->cred.euid == 0;      /* the initial namespace: root */
    return (p->cap_eff >> cap) & 1;
}

/* New namespaces for `c` (a child being created, or the caller of unshare). */
long ns_create(proc_t *c, proc_t *by, long flags, int is_unshare) {
    if (!(flags & NS_FLAGS)) return 0;
    if (flags & CLONE_NEWUSER) {
        int depth = 0; for (userns_t *u = by->ns.user; u; u = u->parent) depth++;
        if (depth >= 32) return -87;                /* -EUSERS */
        userns_t *u = userns_new(by->ns.user, by->cred.euid);
        if (!u) return -12;
        userns_put(c->ns.user); c->ns.user = u;
        c->cap_eff = c->cap_prm = CAP_ALL;          /* all capabilities, within it */
    } else if ((flags & NS_FLAGS) && !ns_capable(by, CAP_SYS_ADMIN)) return -1;   /* -EPERM */
    if (flags & CLONE_NEWPID) {
        pidns_t *n = pidns_new(by->ns.pid);
        if (!n) return -12;
        pidns_put(c->ns.pid_children); c->ns.pid_children = n;
        if (!is_unshare) { pidns_put(c->ns.pid); c->ns.pid = n; get_p(n); }   /* the child is its init */
    }
    if (flags & CLONE_NEWNET) c->ns.net = new_id();
    if (flags & CLONE_NEWIPC) c->ns.ipc = new_id();
    if (flags & CLONE_NEWNS)  c->ns.mnt = new_id();
    if (flags & CLONE_NEWUTS) c->ns.uts = new_id();
    if (flags & CLONE_NEWCGROUP) c->ns.cgroup = new_id();
    return 0;
}
/* A new process's pid inside its pid namespace. */
void ns_assign_pid(proc_t *c) {
    c->nspid = c->ns.pid ? ++c->ns.pid->next : c->pid;
}
int ns_assign_tid(proc_t *p, int tid) { return p->ns.pid ? ++p->ns.pid->next : tid; }

/* ── pid translation ─────────────────────────────────────────────────── */
/* The id of `q` as seen from `viewer` (0: not visible from there). */
int ns_pid_of(proc_t *viewer, proc_t *q) {
    if (!q) return 0;
    if (!viewer || !viewer->ns.pid) return q->pid;  /* init's namespace sees real pids */
    for (pidns_t *n = q->ns.pid; n; n = n->parent) if (n == viewer->ns.pid) return n == q->ns.pid ? q->nspid : 0;
    return 0;
}
/* The process a caller means by `vpid`. */
proc_t *ns_find_pid(proc_t *viewer, int vpid) {
    if (!viewer || !viewer->ns.pid) return proc_by_pid(vpid);
    for (int i = 0; i < MAX_PROCS; i++) { proc_t *q = proc_iter(i); if (q && q->ns.pid == viewer->ns.pid && q->nspid == vpid) return q; }
    return 0;
}
int ns_getpid(proc_t *p) { return p->ns.pid ? p->nspid : p->pid; }
int ns_getppid(proc_t *p) {
    proc_t *pp = p->ppid ? proc_by_pid(p->ppid) : 0;
    return pp ? ns_pid_of(p, pp) : 0;
}

/* ── ids inside a user namespace ─────────────────────────────────────── */
uint32_t ns_uid_view(proc_t *p, uint32_t uid) {
    userns_t *u = p->ns.user;
    if (!u) return uid;
    if (!u->uid_set) return OVERFLOW_ID;
    return uid >= u->uid_out && uid - u->uid_out < u->uid_cnt ? u->uid_in + (uid - u->uid_out) : OVERFLOW_ID;
}
uint32_t ns_gid_view(proc_t *p, uint32_t gid) {
    userns_t *u = p->ns.user;
    if (!u) return gid;
    if (!u->gid_set) return OVERFLOW_ID;
    return gid >= u->gid_out && gid - u->gid_out < u->gid_cnt ? u->gid_in + (gid - u->gid_out) : OVERFLOW_ID;
}
/* /proc/<pid>/uid_map, gid_map: one extent, written once, mapping the
 * writer's own id (or anything, by root of the parent namespace). */
long ns_write_map(proc_t *q, int gid, const uint8_t *buf, long n) {
    userns_t *u = q->ns.user;
    if (!u) return -1;                              /* the initial map is fixed */
    if (gid ? u->gid_set : u->uid_set) return -1;
    uint32_t v[3] = { 0, 0, 0 }; int k = 0; long i = 0;
    while (i < n && k < 3) {
        while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
        if (i >= n || buf[i] < '0' || buf[i] > '9') break;
        uint64_t x = 0; while (i < n && buf[i] >= '0' && buf[i] <= '9') x = x * 10 + (uint64_t)(buf[i++] - '0');
        v[k++] = (uint32_t)x;
    }
    if (k != 3 || !v[2]) return -22;
    const cred_t *c = cred_cur();
    if (c->euid != 0) {                             /* unprivileged: only one's own id, once */
        if (v[2] != 1 || v[1] != (gid ? c->egid : c->euid) || u->owner != c->euid) return -1;
        if (gid && !u->setgroups_deny) return -1;
    }
    if (gid) { u->gid_in = v[0]; u->gid_out = v[1]; u->gid_cnt = v[2]; u->gid_set = 1; }
    else     { u->uid_in = v[0]; u->uid_out = v[1]; u->uid_cnt = v[2]; u->uid_set = 1; }
    return n;
}
long ns_write_setgroups(proc_t *q, const uint8_t *buf, long n) {
    userns_t *u = q->ns.user;
    if (!u) return -1;
    if (n >= 4 && buf[0] == 'd' && buf[1] == 'e' && buf[2] == 'n' && buf[3] == 'y') { if (u->gid_set) return -1; u->setgroups_deny = 1; return n; }
    if (n >= 5 && buf[0] == 'a' && buf[1] == 'l' && buf[2] == 'l' && buf[3] == 'o' && buf[4] == 'w') return u->setgroups_deny ? -1 : n;
    return -22;
}

/* ── system calls ────────────────────────────────────────────────────── */
long sys_unshare(long flags) {
    proc_t *p = proc_current();
    if (flags & ~(NS_FLAGS | CLONE_FS | 0x400 /* FILES */ | 0x00000100 /* VM */ | 0x00080000 /* SYSVSEM */)) return -22;
    return ns_create(p, p, flags, 1);
}
/* capget/capset, _LINUX_CAPABILITY_VERSION_3: header {version, pid}, data[2]. */
long sys_capget(uint32_t *hdr, uint32_t *data) {
    if (!hdr) return -14;
    if (hdr[0] != 0x20080522 && hdr[0] != 0x20071026) { hdr[0] = 0x20080522; return data ? -22 : 0; }
    proc_t *p = hdr[1] ? ns_find_pid(proc_current(), (int)hdr[1]) : proc_current();
    if (!p) return -3;
    if (data) {
        data[0] = (uint32_t)p->cap_eff; data[1] = (uint32_t)p->cap_prm; data[2] = (uint32_t)p->cap_inh;
        data[3] = (uint32_t)(p->cap_eff >> 32); data[4] = (uint32_t)(p->cap_prm >> 32); data[5] = (uint32_t)(p->cap_inh >> 32);
    }
    return 0;
}
long sys_capset(uint32_t *hdr, const uint32_t *data) {
    if (!hdr || !data) return -14;
    if (hdr[0] != 0x20080522 && hdr[0] != 0x20071026) { hdr[0] = 0x20080522; return -22; }
    proc_t *p = proc_current();
    if (hdr[1] && (int)hdr[1] != ns_getpid(p)) return -1;
    uint64_t eff = data[0] | (uint64_t)data[3] << 32, prm = data[1] | (uint64_t)data[4] << 32, inh = data[2] | (uint64_t)data[5] << 32;
    if (prm & ~p->cap_prm) return -1;              /* permitted can only shrink */
    if (eff & ~prm) return -1;                     /* effective within permitted */
    p->cap_eff = eff & CAP_ALL; p->cap_prm = prm & CAP_ALL; p->cap_inh = inh & CAP_ALL;
    return 0;
}
/* chroot: needs CAP_SYS_CHROOT (root, or inside one's own user namespace).
 * Shared with the processes created with CLONE_FS, like the cwd. */
long sys_chroot(const char *abs) {
    proc_t *p = proc_current();
    if (!ns_capable(p, CAP_SYS_CHROOT)) return -1;
    long r = cred_path_search(abs); if (r) return r;
    extern int  is_directory(const char *);
    if (!is_directory(abs)) return -20;
    char nr[256]; int k = 0;
    const char *src = abs;
    if (src[0] == '/' && src[1] == 'p' && src[2] == 'r' && src[3] == 'o' && src[4] == 'c' && src[5] == '/' &&
        src[6] == 's' && src[7] == 'e' && src[8] == 'l' && src[9] == 'f' && (src[10] == '/' || !src[10])) {
        const char *pre = "/proc/"; while (*pre) nr[k++] = *pre++;        /* "self" means us, fixed now */
        char d[12]; int m = 0, v = p->pid; do { d[m++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (m) nr[k++] = d[--m];
        src += 10;
    }
    for (; *src && k < 255; src++) nr[k++] = *src;
    nr[k] = 0;
    if (k == 1 && nr[0] == '/') nr[0] = 0;          /* chroot("/") of the real root: none */
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = proc_iter(i);
        if (!q || (q != p && (!p->fs_group || q->fs_group != p->fs_group))) continue;
        for (int j = 0; j < 256; j++) q->root[j] = nr[j];
    }
    return 0;
}
/* chdir/umask by a process sharing its fs information (CLONE_FS). */
void ns_fs_propagate(proc_t *p) {
    if (!p->fs_group) return;
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *q = proc_iter(i);
        if (!q || q == p || q->fs_group != p->fs_group) continue;
        for (int j = 0; j < 256; j++) { q->cwd[j] = p->cwd[j]; q->root[j] = p->root[j]; }
        q->umask = p->umask;
    }
}

/* /proc/<pid>/ns/<kind> → "kind:[id]" */
int ns_link(proc_t *q, const char *kind, char *out, int max) {
    static const struct { const char *k; uint32_t base; } kinds[] = {
        { "user", 4026531837u }, { "pid", 4026531836u }, { "pid_for_children", 4026531836u }, { "net", 4026531840u },
        { "ipc", 4026531839u }, { "mnt", 4026531841u }, { "uts", 4026531838u }, { "cgroup", 4026531835u }, { 0, 0 } };
    for (int i = 0; kinds[i].k; i++) {
        const char *a = kinds[i].k, *b = kind; while (*a && *a == *b) { a++; b++; }
        if (*a || *b) continue;
        uint32_t id = kinds[i].base;
        switch (i) {
        case 0: if (q->ns.user) id = q->ns.user->id; break;
        case 1: if (q->ns.pid) id = q->ns.pid->id; break;
        case 2: if (q->ns.pid_children) id = q->ns.pid_children->id; else if (q->ns.pid) id = q->ns.pid->id; break;
        case 3: if (q->ns.net) id = q->ns.net; break;
        case 4: if (q->ns.ipc) id = q->ns.ipc; break;
        case 5: if (q->ns.mnt) id = q->ns.mnt; break;
        case 6: if (q->ns.uts) id = q->ns.uts; break;
        case 7: if (q->ns.cgroup) id = q->ns.cgroup; break;
        }
        char t[64]; int n = 0;
        for (const char *s = kinds[i].k; *s; s++) t[n++] = *s;
        t[n++] = ':'; t[n++] = '[';
        char d[12]; int m = 0; do { d[m++] = (char)('0' + id % 10); id /= 10; } while (id);
        while (m) t[n++] = d[--m];
        t[n++] = ']';
        if (n > max) n = max;
        for (int j = 0; j < n; j++) out[j] = t[j];
        return n;
    }
    return -2;
}
const char *const ns_kinds[] = { "cgroup", "ipc", "mnt", "net", "pid", "pid_for_children", "user", "uts", 0 };
