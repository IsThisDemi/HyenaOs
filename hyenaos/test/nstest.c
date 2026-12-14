/* nstest.c — namespaces, capabilities and chroot, as an unprivileged user
 * (run it as a normal user).  Build: aarch64-linux-musl-gcc -static -O2 -o test/nstest test/nstest.c */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/capability.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-52s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
static int wput(const char *path, const char *s) {
    int fd = open(path, O_WRONLY); if (fd < 0) return -1;
    int r = (int)write(fd, s, strlen(s)); close(fd); return r;
}
static int has_cap(int cap) {
    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct d[2];
    if (syscall(SYS_capget, &h, d)) return -1;
    return (d[cap / 32].effective >> (cap % 32)) & 1;
}
static int child_status(pid_t c) { int st; waitpid(c, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + WTERMSIG(st); }

int main(void) {
    printf("HyenaOS namespace test (uid %d)\n", getuid());
    CHECK("/proc/self/ns/{user,pid,net,ipc} exist", !access("/proc/self/ns/user", F_OK) && !access("/proc/self/ns/pid", F_OK) &&
          !access("/proc/self/ns/net", F_OK) && !access("/proc/self/ns/ipc", F_OK));
    CHECK("unprivileged unshare(CLONE_NEWNET) alone: EPERM", unshare(CLONE_NEWNET) == -1 && errno == EPERM);
    CHECK("no capabilities outside a namespace", has_cap(CAP_SYS_CHROOT) == 0);

    /* Firefox's probe (SandboxInfo): clone(CLONE_NEWUSER), then unshare(CLONE_NEWPID) in the child */
    pid_t c = (pid_t)syscall(SYS_clone, SIGCHLD | CLONE_NEWUSER, 0, 0, 0, 0);
    if (c == 0) _exit(unshare(CLONE_NEWPID) ? 1 : 0);
    CHECK("clone(CLONE_NEWUSER) + unshare(CLONE_NEWPID)", c > 0 && child_status(c) == 0);

    uid_t uid = getuid(); gid_t gid = getgid();
    c = (pid_t)syscall(SYS_clone, SIGCHLD | CLONE_NEWUSER | CLONE_NEWIPC | CLONE_NEWNET, 0, 0, 0, 0);
    if (c == 0) {
        int r = 0;
        if (getuid() != 65534) r |= 1;                           /* unmapped: the overflow id */
        char m[64];
        snprintf(m, sizeof m, "%d %d 1", uid, uid); if (wput("/proc/self/uid_map", m) < 0) r |= 2;
        if (wput("/proc/self/setgroups", "deny") < 0) r |= 4;
        snprintf(m, sizeof m, "%d %d 1", gid, gid); if (wput("/proc/self/gid_map", m) < 0) r |= 8;
        if (getuid() != uid || getgid() != gid) r |= 16;
        if (has_cap(CAP_SYS_CHROOT) != 1) r |= 32;
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = { AF_INET, htons(80), { htonl(0x7f000001) } };
        if (!(connect(s, (void *)&a, sizeof a) == -1 && errno == ENETUNREACH)) r |= 64;
        char u1[64] = "", u2[64] = "";
        readlink("/proc/self/ns/user", u1, sizeof u1); readlink("/proc/1/ns/user", u2, sizeof u2);
        if (!strcmp(u1, u2) || strncmp(u1, "user:[", 6)) r |= 128;
        /* Firefox's chroot helper: CLONE_FS, chroot into an empty directory */
        pid_t h = (pid_t)syscall(SYS_clone, SIGCHLD | CLONE_FS, 0, 0, 0, 0);
        if (h == 0) _exit(chroot("/proc/self/fdinfo") || chdir("/") ? 1 : 0);
        if (child_status(h) != 0) r |= 256;
        if (open("/etc/passwd", O_RDONLY) >= 0) r |= 512;      /* the shared root changed */
        char cwd[64]; if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) r |= 1024;
        _exit(r);
    }
    int r = child_status(c);
    CHECK("new user namespace: overflow id until mapped", c > 0 && !(r & 1));
    CHECK("uid_map, setgroups=deny, gid_map: identity", c > 0 && !(r & (2 | 4 | 8 | 16)));
    CHECK("CAP_SYS_CHROOT inside one's user namespace", c > 0 && !(r & 32));
    CHECK("net namespace: no route (ENETUNREACH)", c > 0 && !(r & 64));
    CHECK("/proc/self/ns/user differs from init's", c > 0 && !(r & 128));
    CHECK("CLONE_FS helper chroots: the sibling is confined", c > 0 && !(r & (256 | 512 | 1024)));
    if (r && c > 0) printf("    (child status %d)\n", r);

    c = (pid_t)syscall(SYS_clone, SIGCHLD | CLONE_NEWUSER | CLONE_NEWPID, 0, 0, 0, 0);
    if (c == 0) {
        int rr = getpid() == 1 ? 0 : 1;
        pid_t g = fork();
        if (g == 0) _exit(getppid() == 1 && getpid() == 2 ? 0 : 1);
        int st; pid_t w = waitpid(g, &st, 0);
        if (w != 2 || !WIFEXITED(st) || WEXITSTATUS(st)) rr |= 2;
        _exit(rr);
    }
    r = child_status(c);
    CHECK("pid namespace: pid 1 inside, real pid outside", c > 1 && !(r & 1));
    CHECK("...children numbered inside, wait and getppid", c > 1 && !(r & 2));
    CHECK("the network still works outside", ({ int s = socket(AF_INET, SOCK_DGRAM, 0); s >= 0; }));
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
