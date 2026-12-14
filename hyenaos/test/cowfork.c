/* cowfork.c — copy-on-write fork conformance test (static musl). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-46s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
static long free_mb(void) { struct sysinfo si; sysinfo(&si); return (long)(si.freeram * si.mem_unit >> 20); }
static long us_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000 + t.tv_nsec / 1000; }

int main(void) {
    printf("HyenaOS copy-on-write test\n");
    size_t sz = 64u << 20;
    unsigned char *big = malloc(sz);
    for (size_t i = 0; i < sz; i += 4096) big[i] = (unsigned char)(i >> 12);
    long before = free_mb();
    int p[2]; pipe(p);
    long t0 = us_now();
    pid_t c = fork();
    if (c == 0) {
        long after = free_mb();
        big[0] = 0xEE; big[sz - 4096] = 0xDD;                        /* user writes */
        char msg[8] = { 0 }; read(p[0], msg, 5);                    /* kernel writes… */
        memcpy(big + 8192, msg, 5);
        int ok = big[4096] == 1 && big[0] == 0xEE && !memcmp(big + 8192, "hello", 5);
        _exit((ok ? 0 : 1) | ((before - after < 16) ? 0 : 2));
    }
    long fork_us = us_now() - t0;
    write(p[1], "hello", 5);
    int st; waitpid(c, &st, 0);
    CHECK("fork of a 64 MB process shares the pages", WIFEXITED(st) && !(WEXITSTATUS(st) & 2));
    CHECK("child sees its own writes", WIFEXITED(st) && !(WEXITSTATUS(st) & 1));
    CHECK("parent memory untouched by the child", big[0] == 0 && big[sz - 4096] == (unsigned char)((sz - 4096) >> 12) && big[8192] == 2);
    printf("  (fork of 64 MB: %ld us)\n", fork_us);

    /* the parent writes after fork; the child must keep the old value */
    big[4096 * 3] = 3;
    c = fork();
    if (c == 0) { usleep(50000); _exit(big[4096 * 3] == 3 ? 0 : 1); }
    big[4096 * 3] = 0x77;
    waitpid(c, &st, 0);
    CHECK("parent writes do not leak into the child", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    /* kernel writing into a shared page inside a syscall (read into it) */
    c = fork();
    if (c == 0) _exit(0);
    write(p[1], "abc", 3); read(p[0], big + 4096 * 5, 3);
    waitpid(c, &st, 0);
    CHECK("syscall write into a COW page", !memcmp(big + 4096 * 5, "abc", 3));

    /* no leaks: 100 fork/exit cycles */
    long base = free_mb();
    for (int i = 0; i < 100; i++) {
        pid_t k = fork();
        if (k == 0) { big[i * 4096] ^= 1; _exit(0); }
        waitpid(k, &st, 0);
    }
    long end = free_mb();
    printf("  (free before %ld MB, after 100 forks %ld MB)\n", base, end);
    CHECK("100 forks return all their memory", base - end < 4);
    free(big);
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails;
}
