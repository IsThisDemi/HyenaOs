#pragma once
#include <stdint.h>

void    *kmalloc(uint64_t size);  /* first-fit, 8-byte aligned            */
void     kfree(void *ptr);        /* mark block free, coalesce neighbours */

/* Heap statistics */
uint64_t kmalloc_bytes_used(void);
uint64_t kmalloc_bytes_free(void);
uint64_t kmalloc_nframes(void);

/* Large-alloc shim: uses pmm_alloc_frames for sizes > ~4080 bytes.
 * Used by stb_image and other subsystems needing multi-MB buffers.   */
void *krealloc_malloc(uint64_t sz);
void  krealloc_free(void *p);
void *krealloc(void *ptr, uint64_t newsize);
