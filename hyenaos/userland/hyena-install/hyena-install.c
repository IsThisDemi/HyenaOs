/* hyena-install — installs HyenaOS from the installation medium onto a disk.
 *
 *   hyena-install disks         one line per disk: NAME BYTES STATE
 *                               (STATE: "free", or "in-use" for the disk
 *                               the running system is on)
 *   hyena-install install vdb   erases vdb and installs HyenaOS on it
 *
 * The installation medium (tools/mkdisk.py installer) carries an EFI system
 * partition and the system image in a partition of its own.  Installing is
 * what image-based installers do: a new GPT (EFI system partition + a root
 * partition filling the disk), the EFI partition and the image copied block
 * for block, then the file system checked and grown to the whole partition
 * (e2fsck -f, resize2fs).
 *
 * Progress goes to stdout, one line per change, for the Installer window:
 *   STEP <percent> <what is happening>
 *   DONE | ERROR <message>
 *
 * Build: aarch64-linux-musl-gcc -static -O2 -o hyena-install hyena-install.c */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define SECTOR 512ull
#define MiB (1024ull * 1024)
#define ESP_SECTORS (64 * MiB / SECTOR)
#define BLKGETSIZE64 0x80081272
#define BLKRRPART 0x125f

/* GPT type GUIDs as stored on disk (mixed endian) */
static const uint8_t ESP_TYPE[16]   = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };
static const uint8_t ROOT_TYPE[16]  = { 0x45, 0xB0, 0x21, 0xB9, 0xF0, 0x1D, 0xC3, 0x41, 0xAF, 0x44, 0x4C, 0x6F, 0x28, 0x0D, 0x3F, 0xAE };
static const uint8_t IMAGE_TYPE[16] = { 0x5E, 0x0D, 0x6C, 0x8F, 0x1A, 0x3B, 0x7C, 0x4E, 0x9D, 0x2F, 0x68, 0x79, 0x65, 0x6E, 0x61, 0x4F };

static void step(int pct, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("STEP %d ", pct); vprintf(fmt, ap); printf("\n"); fflush(stdout);
    va_end(ap);
}
static int fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    printf("ERROR "); vprintf(fmt, ap); printf("\n"); fflush(stdout);
    va_end(ap);
    return 1;
}

static uint32_t crc32(const uint8_t *p, size_t n) {
    uint32_t c = 0xffffffffu;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xedb88320u : c >> 1; }
    return ~c;
}

/* A partition's disk: "vda2" → "vda", "nvme0n1p2" → "nvme0n1" (Linux's
 * names: a "p" before the number when the disk's name ends with a digit). */
static void disk_of(const char *part, char *out, size_t max) {
    snprintf(out, max, "%s", part);
    size_t n = strlen(out);
    while (n && out[n - 1] >= '0' && out[n - 1] <= '9') n--;
    if (n >= 2 && out[n - 1] == 'p' && out[n - 2] >= '0' && out[n - 2] <= '9') n--;
    out[n] = 0;
}
/* the name of a disk's partition n */
static void part_of(const char *disk, int n, char *out, size_t max) {
    size_t l = strlen(disk);
    snprintf(out, max, "%s%s%d", disk, l && disk[l - 1] >= '0' && disk[l - 1] <= '9' ? "p" : "", n);
}

/* the disk the running system is on */
static void root_disk(char *out, size_t max) {
    out[0] = 0;
    char part[64] = "";
    FILE *f = fopen("/proc/sys/kernel/hyena_root", "r");
    if (!f) return;
    if (fgets(part, sizeof part, f)) part[strcspn(part, "\n")] = 0;
    fclose(f);
    disk_of(part, out, max);
}

static uint64_t dev_size(const char *dev) {
    char path[64]; snprintf(path, sizeof path, "/dev/%s", dev);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    uint64_t sz = 0;
    if (ioctl(fd, BLKGETSIZE64, &sz) < 0) sz = 0;
    close(fd);
    return sz;
}

static int list_disks(void) {
    char rootd[32]; root_disk(rootd, sizeof rootd);
    FILE *f = fopen("/proc/partitions", "r");
    if (!f) return fail("no /proc/partitions");
    char line[256], names[32][32]; unsigned long long sizes[32]; int n = 0;
    while (fgets(line, sizeof line, f) && n < 32) {
        unsigned maj, min; unsigned long long blocks;
        if (sscanf(line, "%u %u %llu %31s", &maj, &min, &blocks, names[n]) != 4) continue;
        sizes[n++] = blocks;
    }
    fclose(f);
    for (int i = 0; i < n; i++) {                     /* disks: names that are no other name's partition */
        char d[32]; disk_of(names[i], d, sizeof d);
        int part = 0;
        if (strcmp(d, names[i])) for (int j = 0; j < n; j++) if (!strcmp(names[j], d)) part = 1;
        if (part) continue;
        printf("%s %llu %s\n", names[i], sizes[i] * 1024, strcmp(names[i], rootd) ? "free" : "in-use");
    }
    return 0;
}

typedef struct { uint8_t type[16]; uint64_t first, last; } gpt_part;

/* the partitions of a disk's GPT */
static int read_gpt(int fd, gpt_part *parts, int max) {
    uint8_t hdr[512];
    if (pread(fd, hdr, 512, SECTOR) != 512 || memcmp(hdr, "EFI PART", 8)) return -1;
    uint64_t elba; uint32_t n, esz;
    memcpy(&elba, hdr + 72, 8); memcpy(&n, hdr + 80, 4); memcpy(&esz, hdr + 84, 4);
    if (esz < 128 || n > 256) return -1;
    uint8_t *e = malloc((size_t)n * esz);
    if (!e || pread(fd, e, (size_t)n * esz, (off_t)(elba * SECTOR)) != (ssize_t)((size_t)n * esz)) { free(e); return -1; }
    int k = 0;
    for (uint32_t i = 0; i < n && k < max; i++) {
        uint8_t *x = e + (size_t)i * esz;
        int empty = 1; for (int j = 0; j < 16; j++) if (x[j]) empty = 0;
        if (empty) continue;
        memcpy(parts[k].type, x, 16); memcpy(&parts[k].first, x + 32, 8); memcpy(&parts[k].last, x + 40, 8);
        k++;
    }
    free(e);
    return k;
}

static void random_guid(uint8_t g[16]) {
    if (getrandom(g, 16, 0) != 16) for (int i = 0; i < 16; i++) g[i] = (uint8_t)rand();
    g[7] = (uint8_t)((g[7] & 0x0f) | 0x40);           /* version 4 (mixed-endian field) */
    g[8] = (uint8_t)((g[8] & 0x3f) | 0x80);
}

static void put_name(uint8_t *e, const char *name) {
    for (int i = 0; name[i] && i < 36; i++) { e[56 + 2 * i] = (uint8_t)name[i]; e[57 + 2 * i] = 0; }
}

/* a new partition table: the EFI system partition, then the root to the end */
static int write_gpt(int fd, uint64_t nsec, uint64_t *root_first, uint64_t *root_last) {
    uint8_t *entries = calloc(128, 128);
    if (!entries) return -1;
    uint64_t esp_first = 2048, esp_last = esp_first + ESP_SECTORS - 1;
    uint64_t rfirst = esp_last + 1, rlast = ((nsec - 34) / 2048) * 2048 - 1;
    memcpy(entries, ESP_TYPE, 16); random_guid(entries + 16);
    memcpy(entries + 32, &esp_first, 8); memcpy(entries + 40, &esp_last, 8); put_name(entries, "EFI system partition");
    uint8_t *e = entries + 128;
    memcpy(e, ROOT_TYPE, 16); random_guid(e + 16);
    memcpy(e + 32, &rfirst, 8); memcpy(e + 40, &rlast, 8); put_name(e, "HyenaOS");
    uint32_t ecrc = crc32(entries, 128 * 128);
    uint8_t disk_guid[16]; random_guid(disk_guid);

    uint8_t hdr[2][512];
    for (int b = 0; b < 2; b++) {
        uint8_t *h = hdr[b]; memset(h, 0, 512);
        uint64_t my = b ? nsec - 1 : 1, alt = b ? 1 : nsec - 1, elba = b ? nsec - 33 : 2;
        uint64_t first = 34, last = nsec - 34;
        uint32_t rev = 0x10000, size = 92, n = 128, esz = 128;
        memcpy(h, "EFI PART", 8); memcpy(h + 8, &rev, 4); memcpy(h + 12, &size, 4);
        memcpy(h + 24, &my, 8); memcpy(h + 32, &alt, 8); memcpy(h + 40, &first, 8); memcpy(h + 48, &last, 8);
        memcpy(h + 56, disk_guid, 16); memcpy(h + 72, &elba, 8); memcpy(h + 80, &n, 4); memcpy(h + 84, &esz, 4);
        memcpy(h + 88, &ecrc, 4);
        uint32_t c = crc32(h, 92); memcpy(h + 16, &c, 4);
    }
    uint8_t mbr[512]; memset(mbr, 0, 512);
    uint32_t mbr_start = 1, mbr_len = nsec - 1 > 0xffffffffull ? 0xffffffffu : (uint32_t)(nsec - 1);
    mbr[446 + 1] = 0; mbr[446 + 2] = 2; mbr[446 + 4] = 0xEE; mbr[446 + 5] = 0xFF; mbr[446 + 6] = 0xFF; mbr[446 + 7] = 0xFF;
    memcpy(mbr + 446 + 8, &mbr_start, 4); memcpy(mbr + 446 + 12, &mbr_len, 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    int ok = pwrite(fd, mbr, 512, 0) == 512 &&
             pwrite(fd, hdr[0], 512, SECTOR) == 512 &&
             pwrite(fd, entries, 128 * 128, 2 * SECTOR) == 128 * 128 &&
             pwrite(fd, entries, 128 * 128, (off_t)((nsec - 33) * SECTOR)) == 128 * 128 &&
             pwrite(fd, hdr[1], 512, (off_t)((nsec - 1) * SECTOR)) == 512;
    free(entries);
    *root_first = rfirst; *root_last = rlast;
    return ok ? 0 : -1;
}

/* copies `bytes` from src at soff to dst at doff, reporting progress between pct0 and pct1 */
static int copy_blocks(int src, uint64_t soff, int dst, uint64_t doff, uint64_t bytes, int pct0, int pct1, const char *what) {
    enum { CHUNK = 4 * 1024 * 1024 };
    uint8_t *buf = malloc(CHUNK);
    if (!buf) return -1;
    int last = -1;
    for (uint64_t done = 0; done < bytes;) {
        size_t n = bytes - done > CHUNK ? CHUNK : (size_t)(bytes - done);
        if (pread(src, buf, n, (off_t)(soff + done)) != (ssize_t)n) { free(buf); return -1; }
        if (pwrite(dst, buf, n, (off_t)(doff + done)) != (ssize_t)n) { free(buf); return -1; }
        done += n;
        int pct = pct0 + (int)((pct1 - pct0) * done / bytes);
        if (pct != last) { step(pct, "%s (%llu of %llu MB)", what, (unsigned long long)(done / MiB), (unsigned long long)(bytes / MiB)); last = pct; }
    }
    free(buf);
    return 0;
}

/* runs a program, its output thrown away; returns its exit status (-1: not run) */
static int run(const char *const argv[]) {
    if (access(argv[0], X_OK)) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }
    int st;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static const char *find_tool(const char *name, char *path, size_t max) {
    const char *dirs[] = { "/sbin", "/usr/sbin", "/bin", "/usr/bin" };
    for (unsigned i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        snprintf(path, max, "%s/%s", dirs[i], name);
        if (!access(path, X_OK)) return path;
    }
    return 0;
}

static int install(const char *target) {
    char rootd[32]; root_disk(rootd, sizeof rootd);
    if (!rootd[0]) return fail("cannot tell which disk the system runs from");
    if (!strcmp(target, rootd)) return fail("%s holds the running system", target);
    if (strchr(target, '/') || strlen(target) > 24 || !dev_size(target)) return fail("%s is not a disk", target);

    char path[64];
    snprintf(path, sizeof path, "/dev/%s", rootd);
    int src = open(path, O_RDONLY);
    if (src < 0) return fail("cannot read the installation disk: %s", strerror(errno));
    gpt_part parts[16];
    int n = read_gpt(src, parts, 16);
    int esp = -1, img = -1;
    for (int i = 0; i < n; i++) {
        if (!memcmp(parts[i].type, ESP_TYPE, 16) && esp < 0) esp = i;
        if (!memcmp(parts[i].type, IMAGE_TYPE, 16) && img < 0) img = i;
    }
    if (esp < 0 || img < 0) return fail("this is not an installation disk (no system image)");
    uint64_t esp_bytes = (parts[esp].last - parts[esp].first + 1) * SECTOR;
    uint64_t img_bytes = (parts[img].last - parts[img].first + 1) * SECTOR;
    if (esp_bytes > ESP_SECTORS * SECTOR) esp_bytes = ESP_SECTORS * SECTOR;

    uint64_t tsize = dev_size(target);
    uint64_t need = 2048 * SECTOR + ESP_SECTORS * SECTOR + img_bytes + 4 * MiB;
    if (tsize < need) return fail("%s is too small: %llu MB needed", target, (unsigned long long)(need / MiB));

    step(1, "Preparing %s", target);
    snprintf(path, sizeof path, "/dev/%s", target);
    int dst = open(path, O_RDWR);
    if (dst < 0) return fail("cannot open %s: %s", target, strerror(errno));
    uint64_t rfirst, rlast;
    if (write_gpt(dst, tsize / SECTOR, &rfirst, &rlast)) return fail("cannot write the partition table");
    fsync(dst);
    ioctl(dst, BLKRRPART, 0);

    if (copy_blocks(src, parts[esp].first * SECTOR, dst, 2048 * SECTOR, esp_bytes, 2, 5, "Copying the boot loader"))
        return fail("cannot copy the EFI system partition");
    if (copy_blocks(src, parts[img].first * SECTOR, dst, rfirst * SECTOR, img_bytes, 5, 85, "Copying HyenaOS"))
        return fail("cannot copy the system");
    fsync(dst); close(dst); close(src);

    char rootp[48]; part_of(target, 2, rootp, sizeof rootp);
    snprintf(path, sizeof path, "/dev/%s", rootp);
    char fbuf[64], rbuf[64];
    const char *fsck = find_tool("e2fsck", fbuf, sizeof fbuf), *resize = find_tool("resize2fs", rbuf, sizeof rbuf);
    if (fsck && resize) {
        step(88, "Checking the file system");
        const char *a1[] = { fsck, "-f", "-y", path, 0 };
        int st = run(a1);
        if (st < 0 || st > 1) return fail("the copied file system has errors (e2fsck %d)", st);
        step(93, "Making room on the whole disk");
        const char *a2[] = { resize, path, 0 };
        if (run(a2) != 0) return fail("cannot grow the file system");
    } else {
        step(93, "Keeping the file system at %llu MB (no resize2fs)", (unsigned long long)(img_bytes / MiB));
    }
    sync();
    step(100, "HyenaOS is installed on %s", target);
    printf("DONE\n"); fflush(stdout);
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "disks")) return list_disks();
    if (argc >= 3 && !strcmp(argv[1], "install")) {
        if (geteuid() != 0) return fail("the installer runs as root");
        return install(argv[2]);
    }
    fprintf(stderr, "usage: hyena-install disks | install DISK\n");
    return 2;
}
