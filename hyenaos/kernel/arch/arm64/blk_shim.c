/* blk_shim.c — adapts the block interface expected by the existing C
 * subsystems (ata_read/ata_write and the *_slave variants, 512-byte sectors)
 * to the ARM64 virtio-blk driver: kernel/ext2.c and kernel/fat32.c see the
 * root partition (disk.c) as their whole disk. */
#include <stdint.h>

#include "blkdev.h"
extern int g_root_disk;
extern uint64_t g_root_base, g_root_sectors;

/* ext2.c / fat32.c convention: 1 = success, 0 = error. */
int ata_read_slave(uint32_t lba, uint32_t count, void *buf) {
    if (g_root_sectors && (uint64_t)lba + count > g_root_sectors) return 0;
    return blk_read(g_root_disk, g_root_base + lba, count, buf) == 0;
}
int ata_write_slave(uint32_t lba, uint32_t count, const void *buf) {
    if (g_root_sectors && (uint64_t)lba + count > g_root_sectors) return 0;
    return blk_write(g_root_disk, g_root_base + lba, count, buf) == 0;
}
int ata_ready_slave(void) { return 1; }

int ata_read(uint32_t lba, uint32_t count, void *buf)        { return ata_read_slave(lba, count, buf); }
int ata_write(uint32_t lba, uint32_t count, const void *buf) { return ata_write_slave(lba, count, buf); }
int ata_flush(void) { return 1; }
int ata_ready(void) { return 1; }
