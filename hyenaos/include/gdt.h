#pragma once
#include <stdint.h>

/* Segment selectors */
#define GDT_SEL_NULL        0x00
#define GDT_SEL_KERNEL_CODE 0x08
#define GDT_SEL_KERNEL_DATA 0x10
#define GDT_SEL_USER_CODE   0x1B   /* 0x18 | RPL=3 */
#define GDT_SEL_USER_DATA   0x23   /* 0x20 | RPL=3 */
#define GDT_SEL_TSS         0x28

void gdt_init(void);

/* Update TSS RSP0 — called by the scheduler when switching to a user task
 * so that the next ring-3 → ring-0 transition uses the correct kernel stack. */
void tss_set_rsp0(uint64_t rsp0);
