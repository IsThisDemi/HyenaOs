/* seccomptest.c — seccomp-bpf filters and prctl.
 * Build: aarch64-linux-musl-gcc -static -O2 -pthread -o test/seccomptest test/seccomptest.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-50s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
#define NR(n) offsetof(struct seccomp_data, nr)
#define ARG0 offsetof(struct seccomp_data, args[0])

/* allow everything except `nr`, which gets `action` */
static int install_one(int nr, unsigned action, unsigned flags) {
    struct sock_filter f[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, NR(0)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned)nr, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, action),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog prog = { sizeof f / sizeof f[0], f };
    return (int)syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, flags, &prog);
}

static volatile int trapped_nr, trapped_arch, trapped_code;
static void on_sigsys(int s, siginfo_t *si, void *uc_) {
    (void)s;
    ucontext_t *uc = uc_;
    trapped_nr = si->si_syscall; trapped_arch = (int)si->si_arch; trapped_code = si->si_code;
    uc->uc_mcontext.regs[0] = 1234;                 /* the emulated result */
}
static void *thread_getuid(void *x) { (void)x; return (void *)(long)syscall(SYS_getuid); }

int main(void) {
    printf("HyenaOS seccomp test\n");
    struct sock_filter bad[] = { BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 3) };   /* misaligned, no ret */
    struct sock_fprog badp = { 1, bad };
    CHECK("an invalid program is refused (EINVAL)", syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &badp) == -1 && errno == EINVAL);

    pid_t c = fork();
    if (c == 0) {                                   /* unprivileged without no_new_privs: EACCES */
        setgid(65534); setuid(65534);
        _exit(install_one(SYS_getpid, SECCOMP_RET_ERRNO | EPERM, 0) == -1 && errno == EACCES ? 0 : 1);
    }
    int st; waitpid(c, &st, 0);
    CHECK("non-root needs no_new_privs (EACCES)", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    CHECK("PR_SET_NO_NEW_PRIVS / GET", prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    prctl(PR_SET_NAME, "sc-main", 0, 0, 0);
    char comm[32] = ""; char p[64]; snprintf(p, sizeof p, "/proc/self/task/%d/comm", (int)syscall(SYS_gettid));
    int fd = open(p, O_RDONLY); read(fd, comm, sizeof comm - 1); close(fd);
    char got[16]; prctl(PR_GET_NAME, got, 0, 0, 0);
    CHECK("PR_SET_NAME shows in PR_GET_NAME and /proc", !strcmp(got, "sc-main") && !strncmp(comm, "sc-main", 7));

    CHECK("filter: getpid fails with EPERM", install_one(SYS_getpid, SECCOMP_RET_ERRNO | EPERM, 0) == 0 &&
          syscall(SYS_getpid) == -1 && errno == EPERM);
    CHECK("PR_GET_SECCOMP reports filter mode", prctl(PR_GET_SECCOMP, 0, 0, 0, 0) == 2);

    struct sigaction sa = { 0 }; sa.sa_sigaction = on_sigsys; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, 0);
    install_one(SYS_getppid, SECCOMP_RET_TRAP | 7, 0);
    long r = syscall(SYS_getppid);
    CHECK("TRAP: SIGSYS with si_syscall and si_arch", trapped_nr == SYS_getppid && (unsigned)trapped_arch == AUDIT_ARCH_AARCH64 && trapped_code == 1);
    CHECK("TRAP: the handler supplies the result", r == 1234);

    struct sock_filter argf[] = {                   /* write(9, ...) fails, other fds work */
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, NR(0)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_write, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, ARG0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 9, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EBADF),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog argp = { 6, argf };
    syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0, &argp);
    int pp[2]; pipe(pp); dup2(pp[1], 9);
    CHECK("filters see arguments (write to fd 9 refused)", write(9, "x", 1) == -1 && errno == EBADF && write(pp[1], "y", 1) == 1);

    c = fork();
    if (c == 0) _exit(syscall(SYS_getpid) == -1 && errno == EPERM ? 0 : 1);
    waitpid(c, &st, 0);
    CHECK("children inherit the filters", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    c = fork();
    if (c == 0) { install_one(SYS_getuid, SECCOMP_RET_KILL_PROCESS, 0); syscall(SYS_getuid); _exit(0); }
    waitpid(c, &st, 0);
    CHECK("KILL_PROCESS: the process dies of SIGSYS", WIFSIGNALED(st) && WTERMSIG(st) == SIGSYS);

    c = fork();
    if (c == 0) {
        install_one(SYS_getuid, SECCOMP_RET_ERRNO | EACCES, SECCOMP_FILTER_FLAG_TSYNC);
        pthread_t t; void *res; pthread_create(&t, 0, thread_getuid, 0); pthread_join(t, &res);
        _exit((long)res == -1 ? 0 : 1);
    }
    waitpid(c, &st, 0);
    CHECK("new threads run under the filters", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    c = fork();
    if (c == 0) {
        prctl(PR_SET_SECCOMP, SECCOMP_MODE_STRICT, 0, 0, 0);
        write(1, "", 0);
        syscall(SYS_getuid);                        /* not allowed in strict mode */
        _exit(0);
    }
    waitpid(c, &st, 0);
    CHECK("strict mode: other calls kill (SIGKILL)", WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

    unsigned a = SECCOMP_RET_LOG;
    CHECK("SECCOMP_GET_ACTION_AVAIL", syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &a) == 0);
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
