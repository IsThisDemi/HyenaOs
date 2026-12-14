/* mprottest.c — memory protection and file mappings.
 * Build: aarch64-linux-musl-gcc -static -O1 -o test/mprottest test/mprottest.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-50s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
static sigjmp_buf jb;
static volatile int faulted;
static void on_fault(int s) { (void)s; faulted = 1; siglongjmp(jb, 1); }
/* 1 if the access made by `op` faults */
#define FAULTS(op) ({ faulted = 0; if (!sigsetjmp(jb, 1)) { op; } faulted; })

__attribute__((noinline)) int answer(void) { return 7; }

int main(void) {
    printf("HyenaOS memory protection test\n");
    struct sigaction sa = { 0 }; sa.sa_handler = on_fault; sa.sa_flags = SA_NODEFER;
    sigaction(SIGSEGV, &sa, 0); sigaction(SIGBUS, &sa, 0);
    long pg = 4096;
    volatile char *m = mmap(0, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    m[0] = 1; m[pg] = 2; m[2 * pg] = 3;
    mprotect((void *)(m + pg), pg, PROT_READ);
    CHECK("write to a read-only page faults", FAULTS(m[pg] = 9) && m[pg] == 2);
    CHECK("the pages around it stay writable", !FAULTS(m[0] = 4) && !FAULTS(m[2 * pg] = 5));
    mprotect((void *)(m + pg), pg, PROT_NONE);
    CHECK("PROT_NONE: even reading faults", FAULTS((void)m[pg]));
    mprotect((void *)(m + pg), pg, PROT_READ | PROT_WRITE);
    CHECK("restored: readable and writable again", !FAULTS(m[pg] = 6) && m[pg] == 6);

    /* JIT: write code, then make it executable */
    uint32_t *code = mmap(0, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    code[0] = 0x52800540;   /* mov w0, #42 */
    code[1] = 0xd65f03c0;   /* ret */
    int (*fn)(void) = (int (*)(void))code;
    CHECK("executing a writable, non-exec page faults", FAULTS(fn()));
    mprotect(code, pg, PROT_READ | PROT_EXEC);
    CHECK("W^X: after mprotect(PROT_EXEC) the code runs", fn() == 42);
    CHECK("...and can no longer be written", FAULTS(code[0] = 0));
    CHECK("program text is not writable", FAULTS(*(volatile uint32_t *)(uintptr_t)answer = 0) && answer() == 7);

    /* fork: mprotect in the child does not reach the parent's pages */
    volatile int *shared_flag = mmap(0, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *shared_flag = 1;
    mprotect((void *)shared_flag, pg, PROT_READ);
    pid_t c = fork();
    if (c == 0) { mprotect((void *)shared_flag, pg, PROT_READ | PROT_WRITE); *shared_flag = 99; _exit(0); }
    waitpid(c, 0, 0);
    CHECK("fork: a child's writes stay in the child", *shared_flag == 1);

    /* files */
    const char *path = "/tmp/mprot.dat";
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char buf[2 * 4096]; memset(buf, 'a', sizeof buf); write(fd, buf, sizeof buf);
    char *sh = mmap(0, 2 * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    c = fork();
    if (c == 0) { sh[100] = 'Z'; sh[4096 + 5] = 'Y'; _exit(0); }
    waitpid(c, 0, 0);
    CHECK("MAP_SHARED: the child's writes are seen", sh[100] == 'Z' && sh[4096 + 5] == 'Y');
    msync(sh, 2 * pg, MS_SYNC);
    char rb[8]; pread(fd, rb, 1, 100);
    CHECK("...and reach the file (msync, read)", rb[0] == 'Z');
    char *pv = mmap(0, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    pv[200] = 'P';
    pread(fd, rb, 1, 200);
    CHECK("MAP_PRIVATE: writes do not reach the file", rb[0] == 'a' && sh[200] == 'a' && pv[200] == 'P');
    CHECK("MAP_PRIVATE sees the file's contents", pv[100] == 'Z');
    munmap(sh, 2 * pg); munmap(pv, pg); close(fd);
    fd = open(path, O_RDONLY);
    pread(fd, rb, 1, 4096 + 5);
    CHECK("after munmap and close the data is in the file", rb[0] == 'Y');
    void *bad = mmap(0, pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK("shared writable mapping of an O_RDONLY fd: EACCES", bad == MAP_FAILED && errno == EACCES);
    char *ro = mmap(0, pg, PROT_READ, MAP_SHARED, fd, 0);
    CHECK("a read-only file mapping cannot be written", ro != MAP_FAILED && FAULTS(ro[0] = 'x'));
    close(fd); unlink(path);
    {   /* the kernel writing into a read-only buffer: EFAULT, the process lives on */
        char *ro = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        int f = open("/etc/passwd", O_RDONLY);
        errno = 0;
        CHECK("read() into a read-only buffer: EFAULT", read(f, ro, 64) == -1 && errno == EFAULT);
        int d = open("/etc", O_RDONLY | O_DIRECTORY);
        errno = 0;
        CHECK("getdents64 into a read-only buffer: EFAULT", syscall(SYS_getdents64, d, ro, 4096) == -1 && errno == EFAULT);
        char ok[64];
        CHECK("the filesystem still works afterwards", pread(f, ok, 4, 0) == 4 && !memcmp(ok, "root", 4));
        close(f); close(d);
    }
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
