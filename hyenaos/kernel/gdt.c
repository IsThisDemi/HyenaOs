#include "../include/gdt.h"
#include <stdint.h>

/*
 * GDT descriptor encoding (64-bit long mode):
 *
 *  bits 63-56  base[31:24]
 *  bits 55-52  flags:  G | DB | L | AVL
 *  bits 51-48  limit[19:16]
 *  bits 47-40  access: P | DPL[1:0] | S | E | DC | RW | A
 *  bits 39-32  base[23:16]
 *  bits 31-16  base[15:0]
 *  bits 15-0   limit[15:0]
 *
 * In long mode the CPU ignores base/limit for code & data segments,
 * but the fields must be valid. We use base=0, limit=0xFFFFF.
 */

/* Kernel code: P=1 DPL=0 S=1 E=1 RW=1 | G=1 L=1 DB=0 */
#define DESC_KERNEL_CODE  UINT64_C(0x00AF9A000000FFFF)
/* Kernel data: P=1 DPL=0 S=1 E=0 RW=1 | G=1 DB=1     */
#define DESC_KERNEL_DATA  UINT64_C(0x00CF92000000FFFF)
/* User code:   P=1 DPL=3 S=1 E=1 RW=1 | G=1 L=1 DB=0 */
#define DESC_USER_CODE    UINT64_C(0x00AFFA000000FFFF)
/* User data:   P=1 DPL=3 S=1 E=0 RW=1 | G=1 DB=1     */
#define DESC_USER_DATA    UINT64_C(0x00CFF2000000FFFF)

/*
 * 64-bit TSS (Task State Segment) — used solely to provide RSP0:
 * the kernel-stack pointer loaded by the CPU on every ring-3 → ring-0
 * privilege transition (timer interrupt from user task, int 0x80, …).
 */
typedef struct {
    uint32_t reserved0;
    uint64_t rsp0;          /* ring-0 stack loaded on ring switch */
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];        /* interrupt stack table (unused) */
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;    /* offset past end of struct = no I/O map */
} __attribute__((packed)) tss_t;

static tss_t tss __attribute__((aligned(16)));

/* Default kernel stack for int 0x80 / initial ring-0 tasks */
static uint8_t kstack_default[4096] __attribute__((aligned(16)));

void tss_set_rsp0(uint64_t rsp0) {
    tss.rsp0 = rsp0;
}

/*
 * GDT: 7 entries
 *  [0] 0x00  null
 *  [1] 0x08  kernel code  ring 0
 *  [2] 0x10  kernel data  ring 0
 *  [3] 0x18  user code    ring 3  (selector 0x1B with RPL=3)
 *  [4] 0x20  user data    ring 3  (selector 0x23 with RPL=3)
 *  [5] 0x28  TSS low  (16-byte system descriptor occupies [5..6])
 *  [6] 0x30  TSS high
 */
static uint64_t gdt[7] __attribute__((aligned(8)));

typedef struct {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed)) gdtr_t;

extern void gdt_flush(gdtr_t *gdtr);   /* kernel/gdt_flush.asm */

void gdt_init(void) {
    gdt[0] = 0;
    gdt[1] = DESC_KERNEL_CODE;
    gdt[2] = DESC_KERNEL_DATA;
    gdt[3] = DESC_USER_CODE;
    gdt[4] = DESC_USER_DATA;

    /* Build the 64-bit TSS descriptor (16 bytes = 2 GDT slots).
     * Access byte 0x89 = P=1 DPL=0 S=0 Type=9 (64-bit TSS available). */
    tss.iomap_base = (uint16_t)sizeof(tss_t);
    tss.rsp0 = (uint64_t)(kstack_default + sizeof(kstack_default));

    uint64_t base  = (uint64_t)&tss;
    uint32_t lim   = (uint32_t)(sizeof(tss_t) - 1);
    gdt[5] =   (uint64_t)(lim  & 0xFFFF)
             | ((uint64_t)(base & 0xFFFF)        << 16)
             | ((uint64_t)((base >> 16) & 0xFF)  << 32)
             | ((uint64_t)0x89                   << 40)   /* type=9, P=1 */
             | ((uint64_t)((lim  >> 16) & 0xF)   << 48)
             | ((uint64_t)((base >> 24) & 0xFF)  << 56);
    gdt[6] = (uint64_t)(base >> 32);                      /* base[63:32] */

    gdtr_t gdtr = {
        .limit = (uint16_t)(sizeof(gdt) - 1),
        .base  = (uint64_t)gdt,
    };
    gdt_flush(&gdtr);

    /* Load TSS: selector 0x28 (index 5, RPL=0, TI=0) */
    uint16_t tss_sel = GDT_SEL_TSS;
    __asm__ volatile("ltr %0" :: "r"(tss_sel));
}
