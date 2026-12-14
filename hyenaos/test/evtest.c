/* evtest.c — kernel conformance test for event descriptors and AF_UNIX
 * sockets (static musl).  One line per check; exit status = failures. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-46s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)

static long ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static int send_fd(int s, int fd, const char *msg) {
    char cbuf[CMSG_SPACE(sizeof(int))]; memset(cbuf, 0, sizeof cbuf);
    struct iovec iov = { (void *)msg, strlen(msg) };
    struct msghdr m = { 0 };
    m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    return (int)sendmsg(s, &m, 0);
}
static int recv_fd(int s, char *buf, int len, int *fd_out) {
    char cbuf[CMSG_SPACE(sizeof(int))];
    struct iovec iov = { buf, (size_t)len };
    struct msghdr m = { 0 };
    m.msg_iov = &iov; m.msg_iovlen = 1; m.msg_control = cbuf; m.msg_controllen = sizeof cbuf;
    int n = (int)recvmsg(s, &m, 0);
    *fd_out = -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(fd_out, CMSG_DATA(c), sizeof(int));
    return n;
}

int main(void) {
    printf("HyenaOS event & local-socket test\n");
    signal(SIGPIPE, SIG_IGN);

    /* eventfd */
    int efd = eventfd(3, EFD_NONBLOCK);
    uint64_t v = 0;
    int r1 = (int)read(efd, &v, 8);
    uint64_t one = 5; write(efd, &one, 8);
    uint64_t v2 = 0; read(efd, &v2, 8);
    int r3 = (int)read(efd, &v, 8); int e3 = errno;
    CHECK("eventfd counter, EAGAIN when zero", r1 == 8 && v2 == 5 && r3 == -1 && e3 == EAGAIN);

    /* epoll on a pipe */
    int p[2]; pipe(p);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event ev = { .events = EPOLLIN, .data.u64 = 0xABCD };
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    struct epoll_event out[4];
    int n0 = epoll_wait(ep, out, 4, 0);
    write(p[1], "x", 1);
    int n1 = epoll_wait(ep, out, 4, 1000);
    CHECK("epoll: empty, then readable pipe", n0 == 0 && n1 == 1 && out[0].data.u64 == 0xABCD && (out[0].events & EPOLLIN));
    long t0 = ms_now(); int n2 = epoll_wait(ep, out, 4, 1000); char c; read(p[0], &c, 1);
    int n3 = epoll_wait(ep, out, 4, 50); long t1 = ms_now();
    CHECK("epoll: level-triggered, timeout honoured", n2 == 1 && n3 == 0 && t1 - t0 >= 40 && t1 - t0 < 500);

    /* timerfd */
    int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
    struct itimerspec its = { .it_value = { 0, 60 * 1000000 } };
    t0 = ms_now(); timerfd_settime(tfd, 0, &its, 0);
    uint64_t exp = 0; read(tfd, &exp, 8); t1 = ms_now();
    CHECK("timerfd one-shot fires after ~60 ms", exp == 1 && t1 - t0 >= 50 && t1 - t0 < 300);
    its.it_interval.tv_nsec = 20 * 1000000; its.it_value.tv_nsec = 20 * 1000000;
    timerfd_settime(tfd, 0, &its, 0); usleep(110000); read(tfd, &exp, 8);
    CHECK("timerfd interval counts expirations", exp >= 4 && exp <= 7);
    ev.events = EPOLLIN; ev.data.u64 = 7; epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev);
    int n4 = epoll_wait(ep, out, 4, 200);
    CHECK("timerfd readable through epoll", n4 >= 1 && out[0].data.u64 == 7);
    its.it_interval.tv_nsec = 0; its.it_value.tv_nsec = 0; timerfd_settime(tfd, 0, &its, 0);
    epoll_ctl(ep, EPOLL_CTL_DEL, tfd, 0);

    /* edge-triggered: every write is a new event, even if still readable
     * (message pumps wake a thread with an eventfd they do not drain) */
    {
        int ep2 = epoll_create1(0), efd = eventfd(0, EFD_NONBLOCK);
        struct epoll_event e2 = { .events = EPOLLIN | EPOLLET, .data.u64 = 9 }, o2[2];
        epoll_ctl(ep2, EPOLL_CTL_ADD, efd, &e2);
        uint64_t one = 1;
        write(efd, &one, 8);
        int a1 = epoll_wait(ep2, o2, 2, 100), a2 = epoll_wait(ep2, o2, 2, 0);
        write(efd, &one, 8);
        int a3 = epoll_wait(ep2, o2, 2, 100);
        CHECK("epoll ET: a second write is a new event", a1 == 1 && a2 == 0 && a3 == 1);
        close(efd); close(ep2);
    }

    /* signalfd */
    sigset_t ss; sigemptyset(&ss); sigaddset(&ss, SIGUSR1);
    sigprocmask(SIG_BLOCK, &ss, 0);
    int sfd = signalfd(-1, &ss, SFD_NONBLOCK);
    kill(getpid(), SIGUSR1);
    struct signalfd_siginfo si; int sr = (int)read(sfd, &si, sizeof si);
    CHECK("signalfd receives a blocked signal", sr == (int)sizeof si && si.ssi_signo == SIGUSR1);

    /* socketpair */
    int sv[2]; socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    write(sv[0], "ping", 4); char b[16] = { 0 }; int k = (int)read(sv[1], b, sizeof b);
    close(sv[0]); int eof = (int)read(sv[1], b, sizeof b);
    int wr = (int)write(sv[1], "x", 1); int we = errno;
    CHECK("socketpair: data, EOF, EPIPE", k == 4 && !memcmp(b, "ping", 4) && eof == 0 && wr == -1 && we == EPIPE);
    close(sv[1]);
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    write(sv[0], "abc", 3); write(sv[0], "defgh", 5);
    int m1 = (int)read(sv[1], b, sizeof b), m2 = (int)read(sv[1], b, sizeof b);
    CHECK("seqpacket keeps message boundaries", m1 == 3 && m2 == 5);
    close(sv[0]); close(sv[1]);

    /* listen / connect / accept on a path, with SCM_RIGHTS and SO_PEERCRED */
    unlink("/tmp/evtest.sock");
    int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un a = { .sun_family = AF_UNIX }; strcpy(a.sun_path, "/tmp/evtest.sock");
    int bd = bind(ls, (struct sockaddr *)&a, sizeof a);
    listen(ls, 4);
    struct stat;
    int again = bind(socket(AF_UNIX, SOCK_STREAM, 0), (struct sockaddr *)&a, sizeof a); int ae = errno;
    CHECK("bind, EADDRINUSE on a bound path", bd == 0 && again == -1 && ae == EADDRINUSE);
    ev.events = EPOLLIN; ev.data.u64 = 99; epoll_ctl(ep, EPOLL_CTL_ADD, ls, &ev);
    pid_t child = fork();
    if (child == 0) {
        int s = socket(AF_UNIX, SOCK_STREAM, 0);
        if (connect(s, (struct sockaddr *)&a, sizeof a)) _exit(1);
        int q[2]; pipe(q); write(q[1], "via-fd", 6); close(q[1]);
        send_fd(s, q[0], "hello");
        char z; read(s, &z, 1);                     /* wait for the parent */
        _exit(0);
    }
    int nl = epoll_wait(ep, out, 4, 2000);
    int cs = accept4(ls, 0, 0, SOCK_CLOEXEC);
    struct ucred cr; socklen_t crl = sizeof cr;
    getsockopt(cs, SOL_SOCKET, SO_PEERCRED, &cr, &crl);
    int pfd = -1; memset(b, 0, sizeof b);
    int got = recv_fd(cs, b, sizeof b, &pfd);
    char via[16] = { 0 }; int vn = pfd >= 0 ? (int)read(pfd, via, sizeof via) : -1;
    CHECK("listener readable in epoll on connect", nl >= 1 && out[0].data.u64 == 99);
    CHECK("accept + SO_PEERCRED is the client", cs >= 0 && cr.pid == child);
    CHECK("SCM_RIGHTS passes a working descriptor", got == 5 && !memcmp(b, "hello", 5) && vn == 6 && !memcmp(via, "via-fd", 6));
    write(cs, "k", 1);
    int st; waitpid(child, &st, 0);
    close(cs); close(ls);
    int ul = unlink("/tmp/evtest.sock");
    CHECK("unlink removes the socket name", ul == 0);

    /* abstract namespace */
    int as = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un aa = { .sun_family = AF_UNIX }; memcpy(aa.sun_path, "\0hyena-abstract", 15);
    socklen_t alen = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 15);
    bind(as, (struct sockaddr *)&aa, alen); listen(as, 1);
    int ac = socket(AF_UNIX, SOCK_STREAM, 0);
    int cr2 = connect(ac, (struct sockaddr *)&aa, alen);
    int ax = accept(as, 0, 0);
    CHECK("abstract-namespace connect", cr2 == 0 && ax >= 0);
    close(ac); close(ax); close(as);

    /* wake-up latency: 200 pipe round trips between two processes */
    int to[2], from[2]; pipe(to); pipe(from);
    pid_t echo = fork();
    if (echo == 0) { close(to[1]); close(from[0]); char x; while (read(to[0], &x, 1) == 1) write(from[1], &x, 1); _exit(0); }
    close(to[0]); close(from[1]);
    t0 = ms_now();
    for (int i = 0; i < 200; i++) { char x = 'a'; write(to[1], &x, 1); read(from[0], &x, 1); }
    t1 = ms_now();
    close(to[1]); waitpid(echo, &st, 0);
    printf("  (200 pipe round trips: %ld ms)\n", t1 - t0);
    CHECK("pipe round trip well under a tick", t1 - t0 < 400);

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails;
}
