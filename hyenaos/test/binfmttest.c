/* binfmttest.c — binfmt_misc (/proc/sys/fs/binfmt_misc), run as root.
 * Programs are matched by magic bytes or by extension and run through the
 * registered interpreter (here busybox's echo, so the rewritten argument
 * vector is what comes out).
 * Build: aarch64-linux-musl-gcc -static -O2 -o test/binfmttest test/binfmttest.c */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-58s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)
#define BM "/proc/sys/fs/binfmt_misc/"

static int put(const char *path, const char *s) {
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -errno;
    int r = (int)write(fd, s, strlen(s));
    int e = errno; close(fd);
    return r < 0 ? -e : 0;
}
static int get(const char *path, char *buf, int max) {
    int fd = open(path, O_RDONLY); if (fd < 0) return -1;
    int n = (int)read(fd, buf, max - 1); close(fd);
    buf[n > 0 ? n : 0] = 0; return n;
}
static void make(const char *path, const char *content) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    write(fd, content, strlen(content)); close(fd); chmod(path, 0755);
}
/* Runs argv, returns its stdout (or "exec:<errno>"). */
static const char *run(char *const argv[]) {
    static char out[512]; int p[2]; pipe(p);
    fflush(stdout);                                 /* or the child repeats our buffered output */
    pid_t c = fork();
    if (c == 0) {
        dup2(p[1], 1); close(p[0]);
        execv(argv[0], argv);
        printf("exec:%d", errno); fflush(stdout); _exit(127);
    }
    close(p[1]);
    int n = 0, r; while ((r = (int)read(p[0], out + n, sizeof out - 1 - n)) > 0) n += r;
    out[n] = 0; close(p[0]);
    int st; waitpid(c, &st, 0);
    while (n > 0 && out[n - 1] == '\n') out[--n] = 0;
    return out;
}

int main(void) {
    printf("HyenaOS binfmt_misc test\n");
    char buf[512];
    put(BM "hyt1", "-1"); put(BM "hyt2", "-1"); put(BM "hyt3", "-1");
    CHECK("status reads enabled", get(BM "status", buf, sizeof buf) > 0 && !strcmp(buf, "enabled\n"));
    CHECK("register a magic entry (\\x escapes, offset)", put(BM "register", ":hyt1:M:2:HY\\x42T::/bin/echo:") == 0);
    CHECK("its file describes it", get(BM "hyt1", buf, sizeof buf) > 0 &&
          strstr(buf, "enabled") && strstr(buf, "interpreter /bin/echo") && strstr(buf, "offset 2") && strstr(buf, "magic 48594254"));
    CHECK("registering the same name again: EEXIST", put(BM "register", ":hyt1:M::ZZ::/bin/echo:") == -EEXIST);
    CHECK("a malformed line: EINVAL", put(BM "register", ":bad:Q::x::/bin/echo:") == -EINVAL);

    make("/tmp/prog.hyb", "..HYBT payload\n");
    char *a1[] = { "/tmp/prog.hyb", "one", "two", 0 };
    CHECK("exec runs the interpreter with the path", !strcmp(run(a1), "/tmp/prog.hyb one two"));

    CHECK("register with P (preserve argv[0]) and a mask", put(BM "register", ":hyt2:M::\\x7fQQ:\\xff\\xdf\\xdf:/bin/echo:P") == 0);
    make("/tmp/prog2", "\x7fqQ rest\n");                        /* the mask ignores bit 5 (case) */
    char *a2[] = { "/tmp/prog2", "x", 0 };
    CHECK("mask matches, P keeps argv[0]", !strcmp(run(a2), "/tmp/prog2 /tmp/prog2 x"));

    CHECK("register an extension entry", put(BM "register", ":hyt3:E::hyx::/bin/echo:") == 0);
    make("/tmp/doc.hyx", "anything\n");
    char *a3[] = { "/tmp/doc.hyx", 0 };
    CHECK("a file with that extension runs through it", !strcmp(run(a3), "/tmp/doc.hyx"));
    CHECK("the directory lists the entries", get(BM "hyt3", buf, sizeof buf) > 0 && strstr(buf, "extension .hyx"));

    CHECK("disable one entry", put(BM "hyt1", "0") == 0 && get(BM "hyt1", buf, sizeof buf) > 0 && !strncmp(buf, "disabled", 8));
    CHECK("then that format is not executable (ENOEXEC)", !strcmp(run(a1), "exec:8"));
    put(BM "hyt1", "1");
    CHECK("re-enabled, it runs again", !strcmp(run(a1), "/tmp/prog.hyb one two"));
    CHECK("disable all with status 0", put(BM "status", "0") == 0 && !strcmp(run(a3), "exec:8"));
    put(BM "status", "1");

    fflush(stdout);
    pid_t c = fork();
    if (c == 0) { setgid(65534); setuid(65534); _exit(put(BM "register", ":hyt9:E::zz::/bin/echo:") == -EPERM ? 0 : 1); }
    int st; waitpid(c, &st, 0);
    CHECK("only root may register (EPERM)", WIFEXITED(st) && WEXITSTATUS(st) == 0);

    make("/tmp/prog3", "#!/tmp/prog.hyb scriptarg\n");      /* a script whose interpreter is a binfmt program */
    char *a4[] = { "/tmp/prog3", "z", 0 };
    CHECK("#! interpreter handled by binfmt in turn", !strcmp(run(a4), "/tmp/prog.hyb scriptarg /tmp/prog3 z"));

    CHECK("remove entries with -1", put(BM "hyt1", "-1") == 0 && put(BM "hyt2", "-1") == 0 && put(BM "hyt3", "-1") == 0 &&
          access(BM "hyt1", F_OK) == -1);
    unlink("/tmp/prog.hyb"); unlink("/tmp/prog2"); unlink("/tmp/doc.hyx"); unlink("/tmp/prog3");
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
