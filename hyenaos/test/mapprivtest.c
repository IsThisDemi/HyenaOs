/* mapprivtest.c — MAP_PRIVATE of a memory object (memfd) follows Linux:
 * the mapping shares the object's pages until the process writes to one,
 * so it keeps seeing other writers' changes on the pages it has not written
 * (Wine relies on this for its server's shared session memory).
 * Build: aarch64-linux-musl-gcc -static -O2 -o test/mapprivtest test/mapprivtest.c */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-58s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)

int main(void) {
    printf("HyenaOS MAP_PRIVATE memory-object test\n");
    long pg = 4096, len = 4 * pg;
    int fd = memfd_create("mapprivtest", MFD_CLOEXEC);
    CHECK("memfd_create", fd >= 0);
    CHECK("ftruncate to 4 pages", ftruncate(fd, len) == 0);
    char *sh = mmap(0, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK("MAP_SHARED mapping", sh != MAP_FAILED);
    strcpy(sh, "v1"); strcpy(sh + pg, "page1-v1");

    char *ro = mmap(0, len, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK("read-only MAP_PRIVATE mapping", ro != MAP_FAILED && !strcmp(ro, "v1"));
    strcpy(sh, "v2");
    CHECK("it sees a later write through the shared mapping", !strcmp(ro, "v2"));

    char *pv = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK("writable MAP_PRIVATE mapping reads the object", pv != MAP_FAILED && !strcmp(pv + pg, "page1-v1"));
    strcpy(pv + pg, "mine");                        /* copy-on-write of page 1 only */
    CHECK("its write stays private", !strcmp(sh + pg, "page1-v1") && !strcmp(ro + pg, "page1-v1"));
    strcpy(sh, "v3"); strcpy(sh + pg, "page1-v2");
    CHECK("an unwritten page still follows the object", !strcmp(pv, "v3"));
    CHECK("the written page keeps the private copy", !strcmp(pv + pg, "mine"));

    char buf[8] = { 0 };
    CHECK("pwrite to the object shows in the private mapping", pwrite(fd, "v4", 3, 0) == 3 && !strcmp(ro, "v4"));
    CHECK("pread sees shared, not private, data", pread(fd, buf, 8, pg) == 8 && !strcmp(buf, "page1-v2"));

    pid_t c = fork();
    if (c == 0) {                                   /* the child inherits both kinds */
        strcpy(sh + 2 * pg, "from-child");
        strcpy(pv, "child-private");
        _exit(!strcmp(ro, "v4") ? 0 : 1);
    }
    int st; waitpid(c, &st, 0);
    CHECK("fork: child sees the object, shared writes come back", WIFEXITED(st) && !WEXITSTATUS(st) && !strcmp(ro + 2 * pg, "from-child"));
    CHECK("fork: the child's private write is not ours", !strcmp(pv, "v4"));

    CHECK("mprotect of the read-only private mapping to writable", mprotect(ro, len, PROT_READ | PROT_WRITE) == 0);
    strcpy(ro + 3 * pg, "late-cow");
    CHECK("then a write copies just that page", sh[3 * pg] == 0 && !strcmp(ro + 3 * pg, "late-cow"));
    strcpy(sh, "v5");
    CHECK("and the rest still follows the object", !strcmp(ro, "v5"));

    munmap(pv, len); munmap(ro, len); munmap(sh, len); close(fd);
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
