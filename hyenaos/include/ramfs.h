#pragma once
#include <stdint.h>

/* Simple writable in-memory filesystem backed by kmalloc.
 * Files are stored as a singly-linked list of (name, data) nodes.       */

int         ramfs_write(const char *name, const char *data, uint64_t len);
const char *ramfs_read(const char *name, uint64_t *size_out);
void        ramfs_ls(void (*cb)(const char *name));

/* ramfs_readdir: copies the name of the idx-th file into buf.
 * Returns name length (>0) on success, 0 if idx is out of range.         */
uint32_t ramfs_readdir(uint32_t idx, char *buf, uint64_t buflen);

/* ramfs_remove: delete the named file.
 * Returns 0 on success, -1 if not found.                                  */
int ramfs_remove(const char *name);

/* ramfs_append: append data to a file, creating it if it doesn't exist.
 * Returns 0 on success, -1 on OOM.                                         */
int ramfs_append(const char *name, const char *data, uint64_t len);
