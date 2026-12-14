#pragma once
#include <stdint.h>

#define PMM_FRAME_SIZE  4096UL

void     pmm_init(void *mbi);
void     pmm_reserve(uint64_t base, uint64_t len); /* mark range as used */
void    *pmm_alloc_frame(void);
void     pmm_free_frame(void *addr);
void    *pmm_alloc_frames(uint32_t n);  /* n contiguous frames; NULL on OOM  */
void     pmm_free_frames(void *addr, uint32_t n); /* release n consecutive frames */
uint64_t pmm_get_total(void);   /* total usable frames */
uint64_t pmm_get_free(void);    /* currently free frames */
uint64_t pmm_max_phys(void);    /* highest available physical address (bytes) */
