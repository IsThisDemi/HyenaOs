/* disk.c — disks, their GPT partitions, and which one is the root.
 *
 * Every virtio-blk device is a disk (vda, vdb…).  A disk with a GUID
 * partition table has partitions vda1, vda2…  The root file system is:
 *   - when the UEFI boot loader says which partition it was started from
 *     (boot information, boot/efi/hyenaboot.c), the root partition of that
 *     disk — so an installer stick and an installed disk can both be attached;
 *   - otherwise (QEMU -kernel) the first disk: its root partition if it has a
 *     GPT, else the whole disk (the old layout).
 * A root partition has the Discoverable Partitions type for an AArch64 root. */
#include <stdint.h>
#include "arm64.h"

#include "blkdev.h"
extern void *kmalloc(uint64_t);
extern void kfree(void *);

static void up(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }

#define MAX_DISKS 8
#define MAX_PARTS 16
typedef struct {
    uint8_t type[16], uid[16];
    uint64_t first, sectors;
} part_t;
typedef struct {
    int nparts;
    uint8_t guid[16];
    part_t part[MAX_PARTS];
} disk_t;
static disk_t g_disks[MAX_DISKS];

/* GPT type GUIDs, as stored on disk (mixed endian) */
static const uint8_t ROOT_TYPE[16] = { 0x45, 0xB0, 0x21, 0xB9, 0xF0, 0x1D, 0xC3, 0x41, 0xAF, 0x44, 0x4C, 0x6F, 0x28, 0x0D, 0x3F, 0xAE };
static const uint8_t ESP_TYPE[16]  = { 0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11, 0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B };

int g_root_disk = 0;                     /* what blk_shim.c (ext2) reads */
uint64_t g_root_base = 0, g_root_sectors = 0;
static int g_root_part = -1;             /* -1: the whole disk */

static int eq16(const uint8_t *a, const uint8_t *b) { for (int i = 0; i < 16; i++) if (a[i] != b[i]) return 0; return 1; }
static int zero16(const uint8_t *a) { for (int i = 0; i < 16; i++) if (a[i]) return 0; return 1; }

/* Reads disk d's GPT (the primary one; its CRCs are not checked). */
static void scan(int d) {
    disk_t *k = &g_disks[d];
    k->nparts = 0;
    uint8_t *b = kmalloc(512 * 33);
    if (!b) return;
    if (blk_read(d, 1, 33, b) == 0 && b[0] == 'E' && b[1] == 'F' && b[2] == 'I' && b[3] == ' ' &&
        b[4] == 'P' && b[5] == 'A' && b[6] == 'R' && b[7] == 'T') {
        for (int i = 0; i < 16; i++) k->guid[i] = b[56 + i];
        uint64_t elba = *(uint64_t *)(b + 72);
        uint32_t n = *(uint32_t *)(b + 80), esz = *(uint32_t *)(b + 84);
        if (elba == 2 && esz >= 128 && esz <= 512 && n) {
            for (uint32_t i = 0; i < n && k->nparts < MAX_PARTS; i++) {
                uint8_t *e = b + 512 + (uint64_t)i * esz;
                if ((uint64_t)(e - b) + 128 > 512 * 33) break;
                if (zero16(e)) continue;
                part_t *p = &k->part[k->nparts++];
                for (int j = 0; j < 16; j++) { p->type[j] = e[j]; p->uid[j] = e[16 + j]; }
                p->first = *(uint64_t *)(e + 32);
                p->sectors = *(uint64_t *)(e + 40) - p->first + 1;
            }
        }
    }
    kfree(b);
}

static void use_root(int d, int p) {
    g_root_disk = d; g_root_part = p;
    if (p < 0) { g_root_base = 0; g_root_sectors = blk_sectors(d); }
    else { g_root_base = g_disks[d].part[p].first; g_root_sectors = g_disks[d].part[p].sectors; }
    char nm[24]; blk_part_name(d, p, nm, sizeof nm);
    up("disk: root on "); up(nm); up("\n");
}
static int root_part_of(int d) {
    for (int p = 0; p < g_disks[d].nparts; p++) if (eq16(g_disks[d].part[p].type, ROOT_TYPE)) return p;
    return -1;
}

/* boot information from hyenaboot (x1 at entry), or 0 */
typedef struct { char magic[8]; uint8_t esp_guid[16]; uint32_t flags; } bootinfo_t;

void disk_init(uint64_t bootinfo_pa) {
    int n = blk_count();
    if (n > MAX_DISKS) n = MAX_DISKS;
    for (int d = 0; d < n; d++) scan(d);
    const bootinfo_t *bi = bootinfo_pa ? (const bootinfo_t *)P2V(bootinfo_pa) : 0;
    if (bi && bi->magic[0] == 'H' && bi->magic[1] == 'Y' && bi->magic[6] == '0' && bi->magic[7] >= '1' && bi->magic[7] <= '9' && !zero16(bi->esp_guid))
        for (int d = 0; d < n; d++)
            for (int p = 0; p < g_disks[d].nparts; p++)
                if (eq16(g_disks[d].part[p].uid, bi->esp_guid)) {
                    int r = root_part_of(d);
                    if (r >= 0) { up("disk: started from this disk's EFI partition\n"); use_root(d, r); return; }
                }
    if (n && g_disks[0].nparts) { int r = root_part_of(0); if (r >= 0) { use_root(0, r); return; } }
    use_root(0, -1);
}

/* For /dev and /proc/partitions: disk d's partition p (-1: the whole disk). */
int disk_count(void) { int n = blk_count(); return n > MAX_DISKS ? MAX_DISKS : n; }
int disk_nparts(int d) { return d >= 0 && d < disk_count() ? g_disks[d].nparts : 0; }
int disk_extent(int d, int p, uint64_t *first, uint64_t *sectors) {
    if (d < 0 || d >= disk_count()) return 0;
    if (p < 0) { *first = 0; *sectors = blk_sectors(d); return 1; }
    if (p >= g_disks[d].nparts) return 0;
    *first = g_disks[d].part[p].first; *sectors = g_disks[d].part[p].sectors;
    return 1;
}
int disk_is_esp(int d, int p) { return d >= 0 && d < disk_count() && p >= 0 && p < g_disks[d].nparts && eq16(g_disks[d].part[p].type, ESP_TYPE); }
void disk_rescan(int d) { if (d >= 0 && d < disk_count()) scan(d); }
/* The disk holding the root file system: the installer will not write to it. */
int disk_root(void) { return g_root_disk; }
int disk_root_part(void) { return g_root_part; }
