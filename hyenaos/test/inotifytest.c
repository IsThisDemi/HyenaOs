/* inotifytest.c — inotify(7): events, cookies, self events, flags, limits.
 * Build: aarch64-linux-musl-gcc -static -O2 -o test/inotifytest test/inotifytest.c */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-58s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
#define D "/tmp/inotest"

typedef struct { int wd; unsigned mask, cookie; char name[64]; } ev_t;
static ev_t evs[64]; static int nev;
static int drain(int fd) {                            /* reads everything queued */
    char buf[4096] __attribute__((aligned(8))); nev = 0;
    for (;;) {
        int n = (int)read(fd, buf, sizeof buf);
        if (n <= 0) break;
        for (int o = 0; o < n && nev < 64; ) {
            struct inotify_event *e = (struct inotify_event *)(buf + o);
            evs[nev].wd = e->wd; evs[nev].mask = e->mask; evs[nev].cookie = e->cookie;
            snprintf(evs[nev].name, sizeof evs[nev].name, "%s", e->len ? e->name : "");
            nev++; o += sizeof *e + e->len;
        }
    }
    return nev;
}
static int has(int wd, unsigned mask, const char *name) {
    for (int i = 0; i < nev; i++) if (evs[i].wd == wd && (evs[i].mask & mask) == mask && (!name || !strcmp(evs[i].name, name))) return i + 1;
    return 0;
}
static int count(unsigned mask) { int c = 0; for (int i = 0; i < nev; i++) if (evs[i].mask & mask) c++; return c; }

int main(void) {
    printf("HyenaOS inotify test\n");
    system("rm -rf " D); mkdir(D, 0755);
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    CHECK("inotify_init1", fd >= 0);
    int wd = inotify_add_watch(fd, D, IN_ALL_EVENTS);
    CHECK("watch a directory", wd > 0);
    CHECK("nothing queued: EAGAIN", read(fd, (char[64]){0}, 64) == -1 && errno == EAGAIN);

    int f = open(D "/a.txt", O_CREAT | O_WRONLY, 0644);
    write(f, "hello", 5); write(f, " world", 6);
    close(f);
    int q = 0; ioctl(fd, FIONREAD, &q);
    CHECK("FIONREAD counts the queued bytes", q > 0);
    struct pollfd p = { fd, POLLIN, 0 };
    CHECK("poll: readable", poll(&p, 1, 0) == 1 && (p.revents & POLLIN));
    drain(fd);
    CHECK("IN_CREATE with the name", has(wd, IN_CREATE, "a.txt"));
    CHECK("IN_MODIFY (two writes merged into one)", has(wd, IN_MODIFY, "a.txt") && count(IN_MODIFY) == 1);
    CHECK("IN_CLOSE_WRITE", has(wd, IN_CLOSE_WRITE, "a.txt"));

    chmod(D "/a.txt", 0600); drain(fd);
    CHECK("chmod: IN_ATTRIB", has(wd, IN_ATTRIB, "a.txt"));
    f = open(D "/a.txt", O_RDONLY); char c; read(f, &c, 1); close(f); drain(fd);
    CHECK("open/read/close: IN_OPEN IN_ACCESS IN_CLOSE_NOWRITE", has(wd, IN_OPEN, "a.txt") && has(wd, IN_ACCESS, "a.txt") && has(wd, IN_CLOSE_NOWRITE, "a.txt"));

    int fw = inotify_add_watch(fd, D "/a.txt", IN_MODIFY | IN_MOVE_SELF | IN_DELETE_SELF);
    rename(D "/a.txt", D "/b.txt"); drain(fd);
    int i1 = has(wd, IN_MOVED_FROM, "a.txt"), i2 = has(wd, IN_MOVED_TO, "b.txt");
    CHECK("rename: IN_MOVED_FROM / IN_MOVED_TO", i1 && i2);
    CHECK("... with the same cookie", i1 && i2 && evs[i1 - 1].cookie && evs[i1 - 1].cookie == evs[i2 - 1].cookie);
    CHECK("... and IN_MOVE_SELF on the file's own watch", has(fw, IN_MOVE_SELF, ""));
    f = open(D "/b.txt", O_WRONLY | O_APPEND); write(f, "!", 1); close(f); drain(fd);
    CHECK("the watch follows the file (inode) after the rename", has(fw, IN_MODIFY, ""));

    unlink(D "/b.txt"); drain(fd);
    CHECK("unlink: IN_DELETE", has(wd, IN_DELETE, "b.txt"));
    CHECK("... IN_DELETE_SELF then IN_IGNORED", has(fw, IN_DELETE_SELF, "") && has(fw, IN_IGNORED, ""));

    mkdir(D "/sub", 0755); rmdir(D "/sub"); drain(fd);
    CHECK("mkdir / rmdir: IN_ISDIR", has(wd, IN_CREATE | IN_ISDIR, "sub") && has(wd, IN_DELETE | IN_ISDIR, "sub"));

    int wo = inotify_add_watch(fd, D, IN_CREATE | IN_ONESHOT);
    CHECK("a second add on the same inode returns the same wd", wo == wd);
    close(open(D "/x", O_CREAT | O_WRONLY, 0644)); close(open(D "/y", O_CREAT | O_WRONLY, 0644)); drain(fd);
    CHECK("IN_ONESHOT: one event, then IN_IGNORED", has(wd, IN_CREATE, "x") && !has(wd, IN_CREATE, "y") && has(wd, IN_IGNORED, ""));

    wd = inotify_add_watch(fd, D, IN_DELETE);
    CHECK("IN_MASK_ADD extends a mask", inotify_add_watch(fd, D, IN_CREATE | IN_MASK_ADD) == wd);
    close(open(D "/z", O_CREAT | O_WRONLY, 0644)); unlink(D "/x"); drain(fd);
    CHECK("... both events arrive", has(wd, IN_CREATE, "z") && has(wd, IN_DELETE, "x"));
    CHECK("IN_MASK_CREATE on a watched inode: EEXIST", inotify_add_watch(fd, D, IN_CREATE | IN_MASK_CREATE) == -1 && errno == EEXIST);
    CHECK("IN_ONLYDIR on a file: ENOTDIR", inotify_add_watch(fd, D "/z", IN_MODIFY | IN_ONLYDIR) == -1 && errno == ENOTDIR);
    CHECK("a missing path: ENOENT", inotify_add_watch(fd, D "/none", IN_MODIFY) == -1 && errno == ENOENT);

    close(open(D "/w", O_CREAT | O_WRONLY, 0644));
    char small[8];
    CHECK("a buffer too small for one event: EINVAL", read(fd, small, sizeof small) == -1 && errno == EINVAL);
    drain(fd);
    int ep = epoll_create1(0); struct epoll_event ee = { .events = EPOLLIN }; epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ee);
    unlink(D "/w");
    CHECK("epoll reports the descriptor", epoll_wait(ep, &ee, 1, 1000) == 1);
    drain(fd);
    CHECK("inotify_rm_watch: IN_IGNORED", inotify_rm_watch(fd, wd) == 0 && drain(fd) && has(wd, IN_IGNORED, ""));
    CHECK("... and no more events", (close(open(D "/v", O_CREAT | O_WRONLY, 0644)), drain(fd) == 0));
    CHECK("rm_watch of an unknown wd: EINVAL", inotify_rm_watch(fd, 9999) == -1 && errno == EINVAL);
    char lim[32] = ""; int lf = open("/proc/sys/fs/inotify/max_user_watches", O_RDONLY);
    CHECK("/proc/sys/fs/inotify limits", lf >= 0 && read(lf, lim, sizeof lim - 1) > 0 && atoi(lim) >= 8192);
    close(fd); close(ep); system("rm -rf " D);
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
