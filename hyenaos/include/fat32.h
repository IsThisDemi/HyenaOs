#pragma once
#include <stdint.h>

int      fat32_init(void);
int      fat32_ready(void);
void     fat32_sync(void);         /* barriera di durabilità (flush disco)    */

/* List directory (path relative to /mnt, "" = root).
 * cb(name, size_bytes, is_dir). Returns 1 if path found. */
int      fat32_ls(const char *path,
                  void (*cb)(const char *name, uint32_t size, int is_dir));

/* Stream file content chunk by chunk; cb called per sector read.
 * Returns 1 if file found, 0 if not. */
int      fat32_cat(const char *path,
                   void (*cb)(const uint8_t *data, uint32_t len));

/* Read file into buf (up to *size_inout bytes). Sets *size_inout to actual
 * bytes read. Returns 1 on success. */
int      fat32_read(const char *path, uint8_t *buf, uint32_t *size_inout);

/* Write/create file (creates parent dirs are NOT supported; file only).
 * Returns 1 on success. */
int      fat32_write(const char *path, const uint8_t *data, uint32_t size);

/* Remove a file. Returns 1 on success. */
int      fat32_remove(const char *path);

/* Stat a path. Returns 1 if found. */
int      fat32_stat(const char *path, uint32_t *size_out, int *is_dir_out);

/* Create a directory (parent must exist; one level at a time).
 * Returns 1 on success.                                                   */
int      fat32_mkdir(const char *path);

/* Enumerate directory by index (0-based, skipping . and ..).
 * Returns 1 if entry found (name→name_buf, *is_dir_out set),
 *         0 if idx is past end,
 *        -1 if path is not found or not a directory.             */
int      fat32_readdir_idx(const char *path, uint32_t idx,
                           char *name_buf, uint32_t namelen, int *is_dir_out);

uint32_t fat32_free_kb(void);
uint32_t fat32_total_kb(void);
