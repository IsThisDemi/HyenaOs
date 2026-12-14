/* blkdev.h — the registry of disks (blkdev.c). */
#pragma once
#include <stdint.h>

typedef int (*blk_rw_fn)(void *ctx, int write, uint64_t sector, uint32_t count, void *buf);   /* 0 = ok */
int blkdev_register(const char *name, blk_rw_fn rw, void *ctx, uint64_t sectors, int major);
int blk_count(void);
uint64_t blk_sectors(int d);
const char *blk_name(int d);
int blk_major(int d);
int blk_read(int d, uint64_t sector, uint32_t count, void *buf);
int blk_write(int d, uint64_t sector, uint32_t count, const void *buf);
void blk_part_name(int d, int p, char *out, int max);
int blk_lookup(const char *name, int *d, int *p);
