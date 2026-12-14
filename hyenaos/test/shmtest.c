/* shmtest.c — shared memory conformance test: memfd, MAP_SHARED, /dev/shm,
 * descriptor passing of memory (the Wayland wl_shm pattern).  Static musl. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-46s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
static long free_mb(void) { struct sysinfo si; sysinfo(&si); return (long)(si.freeram * si.mem_unit >> 20); }

static void send_fd(int s, int fd) {
    char c = 'F', cbuf[CMSG_SPACE(sizeof(int))] = { 0 };
    struct iovec iov = { &c, 1 }; struct msghdr m = { 0 };
    m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(h), &fd, sizeof fd);
    sendmsg(s, &m, 0);
}
static int recv_fd(int s) {
    char c, cbuf[CMSG_SPACE(sizeof(int))]; int fd = -1;
    struct iovec iov = { &c, 1 }; struct msghdr m = { 0 };
    m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
    if (recvmsg(s, &m, 0) != 1) return -1;
    struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    if (h && h->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(h), sizeof fd);
    return fd;
}

int main(void) {
    printf("HyenaOS shared-memory test\n");
    int st;

    int fd = memfd_create("test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    ftruncate(fd, 1 << 20);
    fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK);
    struct stat sb; fstat(fd, &sb);
    char *a = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *b = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    strcpy(a + 4096 * 7, "same frames");
    CHECK("memfd: two mappings share the frames", a != MAP_FAILED && b != MAP_FAILED && !strcmp(b + 4096 * 7, "same frames"));
    CHECK("memfd: ftruncate + fstat size", sb.st_size == (1 << 20));
    pwrite(fd, "via write", 9, 100);
    char rb[16] = { 0 }; pread(fd, rb, 11, 4096 * 7);
    CHECK("write() and mmap see the same data", !memcmp(a + 100, "via write", 9) && !strcmp(rb, "same frames"));

    pid_t c = fork();
    if (c == 0) { strcpy(a + 200, "from the child"); _exit(0); }
    waitpid(c, &st, 0);
    CHECK("MAP_SHARED survives fork", !strcmp(a + 200, "from the child"));

    int *counter = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    *counter = 0;
    for (int i = 0; i < 4; i++) if (fork() == 0) { __atomic_add_fetch(counter, 1, __ATOMIC_SEQ_CST); _exit(0); }
    for (int i = 0; i < 4; i++) wait(&st);
    CHECK("shared anonymous memory across 4 children", *counter == 4);

    /* the wl_shm pattern: client creates a buffer, passes the fd, server maps it */
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    c = fork();
    if (c == 0) {
        int rfd = recv_fd(sv[1]);
        unsigned *px = mmap(0, 64 * 64 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0);
        int ok = px != MAP_FAILED && px[0] == 0xFF336699u && px[64 * 64 - 1] == 0xFF112233u;
        if (ok) px[1] = 0xCAFEBABEu;                                /* reply through the buffer */
        _exit(ok ? 0 : 1);
    }
    int pool = memfd_create("wl_shm", MFD_CLOEXEC);
    ftruncate(pool, 64 * 64 * 4);
    unsigned *px = mmap(0, 64 * 64 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, pool, 0);
    px[0] = 0xFF336699u; px[64 * 64 - 1] = 0xFF112233u;
    send_fd(sv[0], pool);
    waitpid(c, &st, 0);
    CHECK("memfd passed over a socket, mapped by peer", WIFEXITED(st) && WEXITSTATUS(st) == 0 && px[1] == 0xCAFEBABEu);

    int s1 = shm_open("/hyena-shm", O_CREAT | O_RDWR | O_EXCL, 0600);
    ftruncate(s1, 8192);
    char *sp = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, s1, 0);
    c = fork();
    if (c == 0) {
        int s2 = shm_open("/hyena-shm", O_RDWR, 0);
        char *q = mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, s2, 0);
        strcpy(q + 5000, "named shm");
        _exit(0);
    }
    waitpid(c, &st, 0);
    struct stat ds; int listed = stat("/dev/shm/hyena-shm", &ds) == 0;
    shm_unlink("/hyena-shm");
    int gone = shm_open("/hyena-shm", O_RDWR, 0) < 0;
    CHECK("shm_open by name in two processes", !strcmp(sp + 5000, "named shm") && listed);
    CHECK("shm_unlink removes the name", gone);

    /* wl_shm_pool.resize: the compositor grows its view with mremap */
    int pf = memfd_create("pool", MFD_CLOEXEC);
    ftruncate(pf, 2304);
    char *pv = mmap(0, 2304, PROT_READ | PROT_WRITE, MAP_SHARED, pf, 0);
    strcpy(pv, "pool");
    ftruncate(pf, 3 * 65536);
    char *nv = mremap(pv, 2304, 3 * 65536, MREMAP_MAYMOVE);
    int mr_ok = nv != MAP_FAILED && !strcmp(nv, "pool");
    if (mr_ok) { nv[3 * 65536 - 1] = 7; char last = 0; pread(pf, &last, 1, 3 * 65536 - 1); mr_ok = last == 7; }
    if (nv == MAP_FAILED) printf("  (mremap errno %d)\n", errno);
    CHECK("mremap grows a shared mapping (wl_shm pool)", mr_ok);

    long before = free_mb();
    int big = memfd_create("big", 0); ftruncate(big, 64 << 20);
    char *bp = mmap(0, 64 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, big, 0);
    for (long i = 0; i < (64 << 20); i += 4096) bp[i] = 1;
    long used = free_mb();
    munmap(bp, 64 << 20); close(big);
    long after = free_mb();
    printf("  (free %ld MB, with 64 MB memfd %ld MB, released %ld MB)\n", before, used, after);
    CHECK("memfd frames freed on last unmap/close", before - used >= 60 && before - after < 4);

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails;
}
