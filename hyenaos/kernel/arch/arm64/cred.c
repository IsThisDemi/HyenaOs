/* cred.c — users, groups and permission checks.
 *
 * Every process carries real, effective and saved user and group ids plus
 * supplementary groups (Linux semantics for the set*id calls).  File access
 * is checked against the effective ids: owner, group, then other bits; root
 * passes everything except executing a file nobody may execute.  Paths need
 * search (x) permission on every directory above them; creating or removing
 * a name needs write+search on its directory, and in a sticky directory
 * (/tmp) only the file's or the directory's owner may remove it.
 *
 * Kernel tasks (window server, built-in apps) run as root. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern int vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
static const cred_t g_root = { 0, 0, 0, 0, 0, 0, 0, { 0 } };

const cred_t *cred_cur(void) { proc_t *p = proc_current(); return p ? &p->cred : &g_root; }

static int in_group(const cred_t *c, uint32_t g) {
    if (c->egid == g) return 1;
    for (int i = 0; i < c->ngroups; i++) if (c->groups[i] == g) return 1;
    return 0;
}
int cred_may(const cred_t *c, uint32_t mode, uint32_t fuid, uint32_t fgid, int want) {
    if (c->euid == 0) {                                /* root: all but executing non-executables */
        if ((want & 1) && (mode & 0170000) != 0040000 && !(mode & 0111)) return 0;
        return 1;
    }
    uint32_t bits = c->euid == fuid ? (mode >> 6) : in_group(c, fgid) ? (mode >> 3) : mode;
    return ((bits & 7) & (uint32_t)want) == (uint32_t)want;
}
/* Every directory strictly above `abs` must be searchable. */
long cred_path_search(const char *abs) {
    const cred_t *c = cred_cur();
    if (c->euid == 0 || !abs || abs[0] != '/') return 0;
    if (abs[1] == 'p' && abs[2] == 'r' && abs[3] == 'o' && abs[4] == 'c' && (abs[5] == '/' || !abs[5])) return 0;
    if (abs[1] == 'd' && abs[2] == 'e' && abs[3] == 'v' && (abs[4] == '/' || !abs[4])) return 0;
    char pre[256]; int n = 0;
    for (int i = 0; abs[i] && i < 255; i++) {
        pre[n++] = abs[i];
        if (abs[i] != '/' || !abs[i + 1]) continue;
        pre[n] = 0;
        uint16_t m, u, g;
        if (!vfs2_stat_full(n == 1 ? "/" : pre, &m, &u, &g, 0)) return n == 1 ? 0 : -2;
        if ((m & 0170000) != 0040000) return -20;     /* -ENOTDIR */
        if (!cred_may(c, m, u, g, 1)) return -13;     /* -EACCES */
    }
    return 0;
}
static void parent_of(const char *abs, char *par) {
    int n = 0; while (abs[n] && n < 255) n++;
    while (n > 1 && abs[n - 1] == '/') n--;
    while (n > 0 && abs[n - 1] != '/') n--;
    if (n <= 1) { par[0] = '/'; par[1] = 0; return; }
    for (int i = 0; i < n - 1; i++) par[i] = abs[i];
    par[n - 1] = 0;
}
long cred_may_create(const char *abs) {
    const cred_t *c = cred_cur();
    long r = cred_path_search(abs); if (r) return r;
    if (c->euid == 0) return 0;
    char par[256]; parent_of(abs, par);
    uint16_t m, u, g;
    if (!vfs2_stat_full(par, &m, &u, &g, 0)) return 0;   /* not ours to judge (other fs) */
    return cred_may(c, m, u, g, 3) ? 0 : -13;
}
long cred_may_delete(const char *abs) {
    long r = cred_may_create(abs); if (r) return r;
    const cred_t *c = cred_cur();
    if (c->euid == 0) return 0;
    char par[256]; parent_of(abs, par);
    uint16_t pm, pu, pg, fm, fu, fg;
    if (vfs2_stat_full(par, &pm, &pu, &pg, 0) && (pm & 01000) &&             /* sticky */
        vfs2_stat_full(abs, &fm, &fu, &fg, 0) && fu != c->euid && pu != c->euid) return -1;   /* -EPERM */
    return 0;
}
long cred_may_open(const char *abs, uint32_t mode, uint32_t fuid, uint32_t fgid, int flags) {
    long r = cred_path_search(abs); if (r) return r;
    int acc = flags & 3, want = 0;
    if (acc == 0 || acc == 2) want |= 4;
    if (acc == 1 || acc == 2 || (flags & 01000)) want |= 2;          /* O_TRUNC needs write */
    if ((mode & 0170000) == 0040000 && (want & 2)) return -21;         /* -EISDIR */
    return cred_may(cred_cur(), mode, fuid, fgid, want) ? 0 : -13;
}

/* ── the id system calls ───────────────────────────────────────────────── */
static int set_ok(const cred_t *c, uint32_t id, uint32_t r, uint32_t e, uint32_t s) {
    return c->euid == 0 || id == r || id == e || id == s;
}
long cred_syscall(long nr, long a0, long a1, long a2) {
    proc_t *p = proc_current(); if (!p) return -1;
    cred_t *c = &p->cred;
    uint32_t x = (uint32_t)a0, y = (uint32_t)a1, z = (uint32_t)a2, none = 0xFFFFFFFFu;
    switch (nr) {
    case 174: return ns_uid_view(p, c->uid);             /* ids as the user namespace maps them */
    case 175: return ns_uid_view(p, c->euid);
    case 176: return ns_gid_view(p, c->gid);
    case 177: return ns_gid_view(p, c->egid);
    case 146:                                                           /* setuid */
        if (c->euid == 0) { c->uid = c->euid = c->suid = x; return 0; }
        if (x == c->uid || x == c->suid) { c->euid = x; return 0; }
        return -1;
    case 144:                                                           /* setgid */
        if (c->euid == 0) { c->gid = c->egid = c->sgid = x; return 0; }
        if (x == c->gid || x == c->sgid) { c->egid = x; return 0; }
        return -1;
    case 145: {                                                         /* setreuid */
        if (x != none && !(c->euid == 0 || x == c->uid || x == c->euid)) return -1;
        if (y != none && !set_ok(c, y, c->uid, c->euid, c->suid)) return -1;
        uint32_t ou = c->uid;
        if (x != none) c->uid = x;
        if (y != none) c->euid = y;
        if (x != none || (y != none && y != ou)) c->suid = c->euid;
        return 0;
    }
    case 143: {                                                         /* setregid */
        if (x != none && !(c->euid == 0 || x == c->gid || x == c->egid)) return -1;
        if (y != none && !(c->euid == 0 || y == c->gid || y == c->egid || y == c->sgid)) return -1;
        uint32_t og = c->gid;
        if (x != none) c->gid = x;
        if (y != none) c->egid = y;
        if (x != none || (y != none && y != og)) c->sgid = c->egid;
        return 0;
    }
    case 147:                                                           /* setresuid */
        if ((x != none && !set_ok(c, x, c->uid, c->euid, c->suid)) || (y != none && !set_ok(c, y, c->uid, c->euid, c->suid)) ||
            (z != none && !set_ok(c, z, c->uid, c->euid, c->suid))) return -1;
        if (x != none) c->uid = x;
        if (y != none) c->euid = y;
        if (z != none) c->suid = z;
        return 0;
    case 149:                                                           /* setresgid */
        if (c->euid != 0 && ((x != none && !set_ok(c, x, c->gid, c->egid, c->sgid)) ||
            (y != none && !set_ok(c, y, c->gid, c->egid, c->sgid)) || (z != none && !set_ok(c, z, c->gid, c->egid, c->sgid)))) return -1;
        if (x != none) c->gid = x;
        if (y != none) c->egid = y;
        if (z != none) c->sgid = z;
        return 0;
    case 148: if (a0) *(uint32_t *)a0 = ns_uid_view(p, c->uid); if (a1) *(uint32_t *)a1 = ns_uid_view(p, c->euid); if (a2) *(uint32_t *)a2 = ns_uid_view(p, c->suid); return 0;
    case 150: if (a0) *(uint32_t *)a0 = ns_gid_view(p, c->gid); if (a1) *(uint32_t *)a1 = ns_gid_view(p, c->egid); if (a2) *(uint32_t *)a2 = ns_gid_view(p, c->sgid); return 0;
    case 151: { uint32_t o = c->euid; if (c->euid == 0 || x == c->uid || x == c->euid || x == c->suid) c->euid = x; return o; }   /* setfsuid */
    case 152: { uint32_t o = c->egid; if (c->euid == 0 || in_group(c, x) || x == c->gid || x == c->sgid) c->egid = x; return o; }  /* setfsgid */
    case 158:                                                           /* getgroups */
        if (a0 == 0) return c->ngroups;
        if (a0 < c->ngroups) return -22;
        for (int i = 0; i < c->ngroups; i++) ((uint32_t *)a1)[i] = c->groups[i];
        return c->ngroups;
    case 159:                                                           /* setgroups */
        if (c->euid != 0) return -1;
        if (p->ns.user && p->ns.user->setgroups_deny) return -1;
        if (a0 < 0 || a0 > NGROUPS) return -22;
        c->ngroups = (int)a0;
        for (int i = 0; i < c->ngroups; i++) c->groups[i] = ((const uint32_t *)a1)[i];
        return 0;
    }
    return -38;
}
/* kill(): the sender must be root or share a user id with the target. */
int cred_may_signal(proc_t *to) {
    const cred_t *c = cred_cur();
    if (c->euid == 0 || !to) return 1;
    return c->uid == to->cred.uid || c->uid == to->cred.suid || c->euid == to->cred.uid || c->euid == to->cred.suid;
}
/* The session user (the window server's Terminal and services). */
void cred_session(cred_t *c) {
    *c = (cred_t){ 1000, 1000, 1000, 1000, 1000, 1000, 2, { 1000, 10 } };   /* hyena, wheel */
}
_Static_assert(sizeof(cred_t) <= 96, "kernel/wm/wm.c keeps a cred_t in 96 bytes");

/* ext2 timestamps: the wall clock. */
uint32_t ext2_hook_now(void) { extern uint64_t clock_realtime_s(void); return (uint32_t)clock_realtime_s(); }
