/* randtest.c — getrandom, /dev/urandom, AT_RANDOM.
 * Build: aarch64-linux-musl-gcc -static -O2 -o test/randtest test/randtest.c */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-58s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)

int main(int argc, char **argv) {
    if (argc > 1) {                                 /* child: print AT_RANDOM */
        const unsigned char *r = (const unsigned char *)getauxval(AT_RANDOM);
        for (int i = 0; i < 16; i++) printf("%02x", r[i]);
        return 0;
    }
    printf("HyenaOS random number generator test\n");
    static unsigned char a[1 << 20], b[1 << 20];
    CHECK("getrandom 1 MB", getrandom(a, sizeof a, 0) == (ssize_t)sizeof a);
    CHECK("a second call differs", getrandom(b, sizeof b, 0) == (ssize_t)sizeof b && memcmp(a, b, sizeof a));
    /* byte frequencies: chi-square over 256 bins, 1 MB → expected 4096 each */
    long cnt[256] = { 0 }; for (size_t i = 0; i < sizeof a; i++) cnt[a[i]]++;
    double chi = 0; for (int i = 0; i < 256; i++) { double d = cnt[i] - 4096.0; chi += d * d / 4096.0; }
    printf("  (chi-square %.1f, 255 degrees of freedom)\n", chi);
    CHECK("bytes look uniform (chi-square 180..340)", chi > 180 && chi < 340);
    long bits = 0; for (size_t i = 0; i < sizeof a; i++) bits += __builtin_popcount(a[i]);
    CHECK("half the bits are set (±0.2%)", bits > 4186000 && bits < 4202000);
    int fd = open("/dev/urandom", O_RDONLY);
    CHECK("/dev/urandom reads", fd >= 0 && read(fd, b, 4096) == 4096 && memcmp(a, b, 4096));
    CHECK("/dev/urandom accepts writes (mixed in)", write(fd, "seed", 4) == 4);
    close(fd);
    CHECK("getrandom flags GRND_NONBLOCK|GRND_RANDOM", getrandom(a, 64, GRND_NONBLOCK | GRND_RANDOM) == 64);
    CHECK("an unknown flag: EINVAL", getrandom(a, 64, 0x100) == -1 && errno == EINVAL);
    char r1[40] = "", r2[40] = "";
    for (int k = 0; k < 2; k++) {
        int p[2]; pipe(p); fflush(stdout);
        if (!fork()) { dup2(p[1], 1); execl("/proc/self/exe", "randtest", "child", (char *)0); _exit(1); }
        close(p[1]); char *dst = k ? r2 : r1; int n = (int)read(p[0], dst, 39); dst[n > 0 ? n : 0] = 0; close(p[0]); wait(0);
    }
    CHECK("AT_RANDOM differs between two execs", strlen(r1) == 32 && strlen(r2) == 32 && strcmp(r1, r2));
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
