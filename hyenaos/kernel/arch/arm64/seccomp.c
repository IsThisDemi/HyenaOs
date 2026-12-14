/* seccomp.c — system call filtering (seccomp-bpf) and prctl.
 *
 * A thread may install classic-BPF filters (seccomp(2), prctl
 * PR_SET_SECCOMP) that every later system call of it — and of the threads
 * and processes it creates — runs through before it executes.  A filter
 * sees struct seccomp_data (number, architecture, PC, six arguments) and
 * returns an action: ALLOW, ERRNO (the call fails with that error), TRAP
 * (SIGSYS with si_syscall/si_arch/si_call_addr, so a handler can emulate
 * the call — Firefox's sandbox brokers file access this way), LOG, or KILL
 * the thread or the process.  With several filters the most restrictive
 * action wins, as on Linux.  Installing one needs no_new_privs (or root),
 * which also stops setuid programs from raising privileges.
 *
 * Programs are validated when installed (known opcodes, aligned loads inside
 * seccomp_data, forward jumps in range, a final return), so the interpreter
 * needs no checks of its own. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern int   thread_kill(int tid, int sig);
extern void  proc_exit(int code, const char *why);
extern void  thread_exit(int code);

typedef struct { uint16_t code; uint8_t jt, jf; uint32_t k; } sock_filter_t;
typedef struct sfilter {
    int refs, len, log;
    struct sfilter *prev;
    sock_filter_t insn[];
} sfilter_t;

#define AUDIT_ARCH_AARCH64 0xC00000B7u
#define MAX_INSNS 4096
#define RET_KILL_PROCESS 0x80000000u
#define RET_KILL_THREAD  0x00000000u
#define RET_TRAP         0x00030000u
#define RET_ERRNO        0x00050000u
#define RET_USER_NOTIF   0x7fc00000u
#define RET_TRACE        0x7ff00000u
#define RET_LOG          0x7ffc0000u
#define RET_ALLOW        0x7fff0000u
#define ACTION(r)        ((r) & 0xffff0000u)

/* BPF opcodes */
#define CLS(c) ((c) & 7)
enum { LD = 0, LDX = 1, ST = 2, STX = 3, ALU = 4, JMP = 5, RET = 6, MISC = 7 };

static inline uint64_t irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }
static void get(sfilter_t *f) { if (f) { uint64_t d = irqsave(); f->refs++; irqrest(d); } }
static void put(sfilter_t *f) {                     /* a chain: dropping the last link frees its tail too */
    while (f) {
        uint64_t d = irqsave(); int last = --f->refs == 0; irqrest(d);
        if (!last) return;
        sfilter_t *p = f->prev; kfree(f); f = p;
    }
}
void seccomp_inherit(thread_t *to, const thread_t *from) {
    to->seccomp = from->seccomp; get(to->seccomp);
    to->seccomp_strict = from->seccomp_strict; to->no_new_privs = from->no_new_privs;
}
void seccomp_release(thread_t *t) { put(t->seccomp); t->seccomp = 0; }

static int valid(const sock_filter_t *p, int n) {
    if (n <= 0 || n > MAX_INSNS) return 0;
    for (int i = 0; i < n; i++) {
        uint16_t c = p[i].code; uint32_t k = p[i].k;
        switch (CLS(c)) {
        case LD: case LDX:
            switch (c) {
            case 0x20: if (k & 3 || k >= 64) return 0; break;      /* ld [k]  (W, ABS) */
            case 0x00: case 0x01: case 0x80: case 0x81: break;     /* ld/ldx #k, ld/ldx len */
            case 0x60: case 0x61: if (k >= 16) return 0; break;    /* ld/ldx M[k] */
            default: return 0;
            }
            break;
        case ST: case STX: if (c != 0x02 && c != 0x03) return 0; if (k >= 16) return 0; break;
        case ALU: {
            uint16_t op = c & 0xf0;
            if (op > 0xa0) return 0;
            if ((op == 0x30 || op == 0x90) && !(c & 8) && k == 0) return 0;   /* division by #0 */
            break;
        }
        case JMP: {
            uint16_t op = c & 0xf0;
            if (op == 0x00) { if (c != 0x05 || k >= (uint32_t)(n - i - 1)) return 0; }   /* ja */
            else if (op > 0x40 || i + 1 + p[i].jt >= n || i + 1 + p[i].jf >= n) return 0;
            break;
        }
        case RET: if (c != 0x06 && c != 0x16) return 0; break;      /* ret #k, ret a */
        case MISC: if (c != 0x07 && c != 0x87) return 0; break;     /* tax, txa */
        }
    }
    return CLS(p[n - 1].code) == RET;
}
static uint32_t run(const sfilter_t *f, const uint8_t *data) {
    uint32_t A = 0, X = 0, M[16] = { 0 };
    for (int pc = 0; pc < f->len; pc++) {
        const sock_filter_t *in = &f->insn[pc];
        uint16_t c = in->code; uint32_t k = in->k;
        switch (CLS(c)) {
        case LD:
            if (c == 0x20) A = *(const uint32_t *)(data + k);
            else if (c == 0x00) A = k;
            else if (c == 0x80) A = 64;
            else A = M[k];
            break;
        case LDX: X = c == 0x01 ? k : c == 0x81 ? 64 : M[k]; break;
        case ST: M[k] = A; break;
        case STX: M[k] = X; break;
        case ALU: {
            uint32_t v = (c & 8) ? X : k;
            switch (c & 0xf0) {
            case 0x00: A += v; break;  case 0x10: A -= v; break;  case 0x20: A *= v; break;
            case 0x30: A = v ? A / v : 0; break;  case 0x40: A |= v; break;  case 0x50: A &= v; break;
            case 0x60: A = v < 32 ? A << v : 0; break;  case 0x70: A = v < 32 ? A >> v : 0; break;
            case 0x80: A = -A; break;  case 0x90: A = v ? A % v : 0; break;  case 0xa0: A ^= v; break;
            }
            break;
        }
        case JMP: {
            uint32_t v = (c & 8) ? X : k; int t;
            switch (c & 0xf0) {
            case 0x00: pc += (int)k; continue;
            case 0x10: t = A == v; break;
            case 0x20: t = A > v; break;
            case 0x30: t = A >= v; break;
            default:   t = (A & v) != 0; break;
            }
            pc += t ? in->jt : in->jf;
            break;
        }
        case RET: return c == 0x16 ? A : k;
        case MISC: if (c == 0x07) X = A; else A = X; break;
        }
    }
    return RET_KILL_PROCESS;
}

/* Runs the caller's filters for the system call in frame `f`.  Returns 0 to
 * let it execute, 1 with *ret set when it must not. */
int seccomp_check(uint64_t *f, long *ret) {
    thread_t *t = thread_current();
    if (!t) return 0;
    long nr = (long)f[8];
    if (t->seccomp_strict) {                                  /* SECCOMP_MODE_STRICT */
        if (nr == 63 || nr == 64 || nr == 93 || nr == 139) return 0;
        proc_exit((int)(0x80000000u | 9u), 0);
        *ret = -1; return 1;
    }
    sfilter_t *fl = t->seccomp;
    if (!fl) return 0;
    uint8_t data[64];
    *(int32_t *)(data + 0) = (int32_t)nr;
    *(uint32_t *)(data + 4) = AUDIT_ARCH_AARCH64;
    *(uint64_t *)(data + 8) = f[32];                          /* the PC after the svc */
    for (int i = 0; i < 6; i++) *(uint64_t *)(data + 16 + i * 8) = f[i];
    uint32_t r = RET_ALLOW;
    for (; fl; fl = fl->prev) {                               /* the most restrictive action wins */
        uint32_t x = run(fl, data);
        if ((int32_t)ACTION(x) < (int32_t)ACTION(r)) r = x;
    }
    switch (ACTION(r)) {
    case RET_ALLOW: case RET_LOG: return 0;
    case RET_ERRNO: { uint32_t e = r & 0xffff; if (e > 4095) e = 4095; *ret = -(long)e; return 1; }
    case RET_TRAP:
        t->sigsys.addr = f[32]; t->sigsys.nr = (int)nr; t->sigsys.err = (int)(r & 0xffff); t->sigsys.pending = 1;
        thread_kill(t->tid, 31);                              /* SIGSYS, delivered on return */
        *ret = (long)f[0];                                    /* registers as they were */
        return 1;
    case RET_TRACE: case RET_USER_NOTIF: *ret = -38; return 1;   /* no tracer, no listener */
    case RET_KILL_THREAD:
        thread_exit((int)(0x80000000u | 31u | 0x80u));
        *ret = -1; return 1;
    default:                                                  /* KILL_PROCESS */
        proc_exit((int)(0x80000000u | 31u | 0x80u), "Bad system call");
        *ret = -1; return 1;
    }
}

/* SIGSYS frames: fill the seccomp part of siginfo (si_code SYS_SECCOMP). */
void seccomp_siginfo(thread_t *t, uint8_t *si) {
    if (!t->sigsys.pending) return;
    *(int32_t *)(si + 4) = t->sigsys.err;                     /* si_errno */
    *(int32_t *)(si + 8) = 1;                                 /* si_code: SYS_SECCOMP */
    *(uint64_t *)(si + 16) = t->sigsys.addr;                  /* si_call_addr */
    *(int32_t *)(si + 24) = t->sigsys.nr;                     /* si_syscall */
    *(uint32_t *)(si + 28) = AUDIT_ARCH_AARCH64;              /* si_arch */
    t->sigsys.pending = 0;
}

static long install(unsigned flags, const void *uprog) {
    thread_t *t = thread_current();
    if (!t || !uprog) return -14;
    if (flags & ~(1u | 2u | 4u | 16u)) return -22;            /* TSYNC LOG SPEC_ALLOW TSYNC_ESRCH; no listener */
    if (!t->no_new_privs && cred_cur()->euid != 0) return -13;
    uint16_t len = *(const uint16_t *)uprog;
    const sock_filter_t *ins = *(const sock_filter_t *const *)((const uint8_t *)uprog + 8);
    if (!ins || !valid(ins, len)) return -22;
    sfilter_t *f = kmalloc(sizeof(sfilter_t) + (uint64_t)len * sizeof(sock_filter_t));
    if (!f) return -12;
    f->refs = 1; f->len = len; f->log = (flags & 2) != 0;
    for (int i = 0; i < len; i++) f->insn[i] = ins[i];
    f->prev = t->seccomp;                                     /* the chain takes our reference */
    t->seccomp = f;
    if (flags & 1) {                                          /* TSYNC: every thread of the process */
        for (int i = 0; i < MAX_THREADS; i++) {
            thread_t *o = thread_iter(i);
            if (!o || o == t || o->proc != t->proc) continue;
            put(o->seccomp); get(f); o->seccomp = f;
            o->no_new_privs = 1;
        }
    }
    return 0;
}
long seccomp_syscall(long op, long flags, const void *args) {
    switch (op) {
    case 0:                                                   /* SECCOMP_SET_MODE_STRICT */
        if (flags || args) return -22;
        thread_current()->seccomp_strict = 1; return 0;
    case 1: return install((unsigned)flags, args);            /* SECCOMP_SET_MODE_FILTER */
    case 2: {                                                 /* SECCOMP_GET_ACTION_AVAIL */
        if (flags || !args) return -22;
        uint32_t a = *(const uint32_t *)args;
        if (a == RET_KILL_PROCESS || a == RET_KILL_THREAD || a == RET_TRAP || a == RET_ERRNO ||
            a == RET_TRACE || a == RET_LOG || a == RET_ALLOW) return 0;
        return -95;                                           /* EOPNOTSUPP (USER_NOTIF) */
    }
    case 3:                                                   /* SECCOMP_GET_NOTIF_SIZES */
        if (flags || !args) return -22;
        ((uint16_t *)(uintptr_t)args)[0] = 80; ((uint16_t *)(uintptr_t)args)[1] = 24; ((uint16_t *)(uintptr_t)args)[2] = 64;
        return 0;
    }
    return -22;
}

/* prctl: the options programs use. */
long prctl_syscall(long op, long a1, long a2, long a3, long a4) {
    thread_t *t = thread_current(); proc_t *p = proc_current();
    (void)a3; (void)a4;
    switch (op) {
    case 1: if (a1 < 0 || a1 > 64) return -22; p->pdeathsig = (int)a1; return 0;        /* PR_SET_PDEATHSIG */
    case 2: if (a1) *(int *)a1 = p->pdeathsig; return 0;                                  /* PR_GET_PDEATHSIG */
    case 3: return p->nodump ? 0 : 1;                                                      /* PR_GET_DUMPABLE */
    case 4: if (a1 != 0 && a1 != 1) return -22; p->nodump = !a1; return 0;                /* PR_SET_DUMPABLE */
    case 15: {                                                                             /* PR_SET_NAME */
        const char *n = (const char *)a1; int i = 0;
        for (; n && n[i] && i < 15; i++) t->comm[i] = n[i];
        t->comm[i] = 0;
        if (t->tid == p->pid) { for (int k = 0; k <= i && k < 31; k++) p->name[k] = t->comm[k]; }
        return 0;
    }
    case 16: {                                                                             /* PR_GET_NAME */
        char *o = (char *)a1; const char *n = t->comm[0] ? t->comm : p->name;
        int i = 0; for (; n[i] && i < 15; i++) o[i] = n[i];
        o[i] = 0; return 0;
    }
    case 21: return t->seccomp_strict ? 1 : t->seccomp ? 2 : 0;                           /* PR_GET_SECCOMP */
    case 22:                                                                               /* PR_SET_SECCOMP */
        if (a1 == 1) return seccomp_syscall(0, 0, 0);
        if (a1 == 2) return seccomp_syscall(1, 0, (const void *)a2);
        return -22;
    case 23: return a1 >= 0 && a1 <= 40 ? (cred_cur()->euid == 0) : -22;                  /* PR_CAPBSET_READ */
    case 24: return 0;                                                                     /* PR_CAPBSET_DROP */
    case 36: case 37: return 0;                                                            /* child subreaper */
    case 38:                                                                               /* PR_SET_NO_NEW_PRIVS */
        if (a1 != 1 || a2 || a3 || a4) return -22;
        t->no_new_privs = 1; return 0;
    case 39: return t->no_new_privs;                                                       /* PR_GET_NO_NEW_PRIVS */
    case 8: case 7: case 47: case 41: case 42: case 59: case 0x53564d41: return 0;        /* KEEPCAPS, THP, timer slack, VMA names */
    }
    return -22;
}
