/* blkdev.c — the disks, whatever drives them: virtio-blk (vda, vdb…) and
 * NVMe namespaces (nvme0n1…).  Everything above (disk.c's partitions, /dev,
 * ext2) reads and writes 512-byte sectors through here. */
#include <stdint.h>
#include "blkdev.h"

#define MAX_BLK 8
typedef struct {
    char name[16];
    blk_rw_fn rw;
    void *ctx;
    uint64_t sectors;
    int major;
} blkdev_t;
static blkdev_t g_blk[MAX_BLK];
static int g_nblk;

int blkdev_register(const char *name, blk_rw_fn rw, void *ctx, uint64_t sectors, int major) {
    if (g_nblk >= MAX_BLK) return -1;
    blkdev_t *b = &g_blk[g_nblk];
    int i = 0; for (; name[i] && i < 15; i++) b->name[i] = name[i]; b->name[i] = 0;
    b->rw = rw; b->ctx = ctx; b->sectors = sectors; b->major = major;
    return g_nblk++;
}
int blk_count(void) { return g_nblk; }
uint64_t blk_sectors(int d) { return d >= 0 && d < g_nblk ? g_blk[d].sectors : 0; }
const char *blk_name(int d) { return d >= 0 && d < g_nblk ? g_blk[d].name : "?"; }
int blk_major(int d) { return d >= 0 && d < g_nblk ? g_blk[d].major : 0; }
int blk_read(int d, uint64_t sector, uint32_t count, void *buf) {
    if (d < 0 || d >= g_nblk || sector + count > g_blk[d].sectors) return -1;
    return g_blk[d].rw(g_blk[d].ctx, 0, sector, count, buf);
}
int blk_write(int d, uint64_t sector, uint32_t count, const void *buf) {
    if (d < 0 || d >= g_nblk || sector + count > g_blk[d].sectors) return -1;
    return g_blk[d].rw(g_blk[d].ctx, 1, sector, count, (void *)buf);
}

/* The name of disk d's partition p (-1: the disk): vda2, nvme0n1p2 (Linux's
 * rule: a "p" when the disk's name ends with a digit). */
void blk_part_name(int d, int p, char *out, int max) {
    const char *n = blk_name(d);
    int k = 0;
    while (n[k] && k < max - 1) { out[k] = n[k]; k++; }
    if (p >= 0 && k < max - 4) {
        if (k && n[k - 1] >= '0' && n[k - 1] <= '9') out[k++] = 'p';
        int v = p + 1; char t[4]; int tk = 0;
        do { t[tk++] = (char)('0' + v % 10); v /= 10; } while (v);
        while (tk) out[k++] = t[--tk];
    }
    out[k] = 0;
}
/* The inverse: "nvme0n1p2" → disk, partition (-1: the whole disk); 0 if unknown. */
int blk_lookup(const char *name, int *d, int *p) {
    for (int i = 0; i < g_nblk; i++) {
        const char *n = g_blk[i].name;
        int k = 0;
        while (n[k] && name[k] == n[k]) k++;
        if (n[k]) continue;
        const char *r = name + k;
        if (!*r) { *d = i; *p = -1; return 1; }
        if (n[k - 1] >= '0' && n[k - 1] <= '9') { if (*r != 'p') continue; r++; }
        int v = 0; if (!*r) continue;
        while (*r >= '0' && *r <= '9') v = v * 10 + (*r++ - '0');
        if (*r || v < 1) continue;
        *d = i; *p = v - 1; return 1;
    }
    return 0;
}
