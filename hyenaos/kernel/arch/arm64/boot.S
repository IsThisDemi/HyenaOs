/* boot.S — AArch64 entry point, wherever the kernel was loaded.
 *
 * The kernel is linked at KOFF + 0x4020_0000 (QEMU -kernel loads it at
 * physical 0x4020_0000); the UEFI loader may put it at any physical address
 * P with P ≡ 0x20_0000 (mod 1 GB) — as Linux's arm64 Image may sit anywhere
 * in RAM.  Entered with the MMU off at P, we:
 *   1. compute the offset between where we are linked and where we run
 *      (g_pv_off: kernel VA = PA + g_pv_off, for the image and all RAM),
 *   2. build the kernel half (1 GB blocks: the 4 GB of RAM from the one the
 *      kernel is in; on QEMU virt's layout the first GB of devices below it)
 *      and a temporary identity map of the GB we run in — 48-bit, since RAM
 *      may lie above 512 GB (sbsa-ref's starts at 1 TB),
 *   3. enable the MMU and caches and jump to the high half,
 *   4. switch the lower half to an empty 39-bit table (user processes) and
 *      call arm64_main(dtb_pa, bootinfo_pa). */

#define KOFF        0xFFFFFF8000000000
#define LINK_PA     0x40200000           /* the physical address the kernel is linked for */
#define DESC_DEV    0x0060000000000405   /* block | AF | AttrIdx1 | UXN | PXN */
#define DESC_RAM    0x0040000000000701   /* block | AF | SH inner | AttrIdx0 | UXN */
#define MAIR_VAL    0x4400FF             /* attr0 normal WB, attr1 device nGnRnE, attr2 normal non-cacheable */
/* TCR: T0SZ=16 (48-bit identity map while booting; 25 afterwards), T1SZ=25
 * (39-bit kernel half), 4 KB granules, WB/WA inner-shareable walks; the
 * physical address size (IPS) is the CPU's */
#define TCR_VAL     ((16) | (1 << 8) | (1 << 10) | (3 << 12) | (25 << 16) | (1 << 24) | (1 << 26) | (3 << 28) | (2 << 30))

.section ".text.boot", "ax"
.global _start
_start:
    msr     daifset, #0xf
    mrs     x9, CurrentEL
    cmp     x9, #(2 << 2)
    b.ne    in_el1
    /* Entered at EL2 (UEFI on machines with virtualization, e.g. sbsa-ref):
     * set EL1 up and drop to it, as Linux's init_kernel_el does. */
    mov     x9, #(1 << 31)               /* HCR_EL2.RW: EL1 is AArch64, nothing trapped */
    msr     hcr_el2, x9
    mrs     x9, cnthctl_el2
    orr     x9, x9, #3                   /* EL1PCTEN, EL1PCEN: EL1 may use the counter and timer */
    msr     cnthctl_el2, x9
    msr     cntvoff_el2, xzr
    mov     x9, #0x33ff                  /* CPTR_EL2: FP/SIMD not trapped */
    msr     cptr_el2, x9
    msr     hstr_el2, xzr
    msr     vttbr_el2, xzr
    mrs     x9, midr_el1                 /* what EL1 reads as its identity */
    msr     vpidr_el2, x9
    mrs     x9, mpidr_el1
    msr     vmpidr_el2, x9
    mrs     x9, id_aa64pfr0_el1          /* GICv3 system registers: let EL1 use them */
    ubfx    x9, x9, #24, #4
    cbz     x9, 1f
    mrs     x9, S3_4_C12_C9_5            /* ICC_SRE_EL2 */
    mov     x10, #0x9                    /* SRE, Enable */
    orr     x9, x9, x10
    msr     S3_4_C12_C9_5, x9
    isb
1:  ldr     x9, =0x30d00800              /* SCTLR_EL1: reserved-one bits, MMU and caches off */
    msr     sctlr_el1, x9
    mov     x9, #0x3c5                   /* EL1h, interrupts masked */
    msr     spsr_el2, x9
    adr     x9, in_el1
    msr     elr_el2, x9
    eret
in_el1:
    mov     x19, x0                      /* device tree (if QEMU passed one) */
    mov     x20, x1                      /* boot information (UEFI loader), or 0 */
    adr     x21, _start                  /* where we run (physical) */
    ldr     x22, =_start                 /* where we are linked (virtual) */
    sub     x22, x22, x21                /* g_pv_off */
    ldr     x3, =LINK_PA
    sub     x23, x21, x3                 /* physical address of the kernel half's slot 0 */

    adrp    x1, boot_l1                  /* kernel half */
    bl      zero_page
    cbnz    x23, 1f
    ldr     x3, =DESC_DEV
    str     x3, [x1]                     /* [0] QEMU virt: 0–1 GB devices */
1:  ldr     x3, =DESC_RAM
    mov     x4, #1
2:  lsl     x5, x4, #30
    add     x5, x5, x23
    orr     x5, x5, x3
    str     x5, [x1, x4, lsl #3]         /* [1..4] the kernel's GB and the 3 after it */
    add     x4, x4, #1
    cmp     x4, #5
    b.lt    2b

    adrp    x6, idmap_l0                 /* identity map: level 0 → level 1 → our GB */
    mov     x8, x1
    mov     x1, x6
    bl      zero_page
    adrp    x7, idmap_l1
    mov     x1, x7
    bl      zero_page
    mov     x1, x8
    lsr     x8, x21, #39
    and     x8, x8, #511
    orr     x9, x7, #3                   /* table descriptor */
    str     x9, [x6, x8, lsl #3]
    lsr     x8, x21, #30
    and     x8, x8, #511
    lsr     x9, x21, #30
    lsl     x9, x9, #30
    ldr     x3, =DESC_RAM
    orr     x9, x9, x3
    str     x9, [x7, x8, lsl #3]

    ldr     x3, =MAIR_VAL
    msr     mair_el1, x3
    ldr     x3, =TCR_VAL
    mrs     x4, id_aa64mmfr0_el1
    and     x5, x4, #0xf                 /* PARange → IPS (at most 48 bits) */
    cmp     x5, #5
    b.ls    5f
    mov     x5, #5
5:  orr     x3, x3, x5, lsl #32
    ubfx    x4, x4, #4, #4               /* 16-bit ASIDs when the CPU has them: */
    cmp     x4, #2                       /* ASIDBits == 2 → TCR_EL1.AS */
    b.ne    3f
    orr     x3, x3, #(1 << 36)
3:  msr     tcr_el1, x3
    msr     ttbr0_el1, x6
    msr     ttbr1_el1, x1
    dsb     ish
    isb
    tlbi    vmalle1
    dsb     ish
    isb
    mrs     x3, sctlr_el1
    orr     x3, x3, #(1 << 0)            /* M: MMU   */
    orr     x3, x3, #(1 << 2)            /* C: dcache */
    orr     x3, x3, #(1 << 12)           /* I: icache */
    /* What Linux lets user programs do without trapping: */
    orr     x3, x3, #(1 << 14)           /* DZE: dc zva (memset)                */
    orr     x3, x3, #(1 << 15)           /* UCT: read ctr_el0 (cache line size) */
    orr     x3, x3, #(1 << 16)           /* nTWI: wfi                           */
    orr     x3, x3, #(1 << 18)           /* nTWE: wfe (user spin locks)         */
    orr     x3, x3, #(1 << 26)           /* UCI: dc cvau / ic ivau (JIT code)   */
    msr     sctlr_el1, x3
    mov     x3, #(1 << 1)                /* CNTKCTL.EL0VCTEN: read cntvct_el0   */
    msr     cntkctl_el1, x3
    isb

    ldr     x3, =high_entry              /* absolute high-half address */
    br      x3

/* zeroes the page at x1 (MMU off: physical) */
zero_page:
    mov     x2, #0
1:  str     xzr, [x1, x2]
    add     x2, x2, #8
    cmp     x2, #4096
    b.lt    1b
    ret

high_entry:
    ldr     x0, =_stack_top
    mov     sp, x0
    ldr     x1, =__bss_start
    ldr     x2, =__bss_end
3:  cmp     x1, x2
    b.ge    4f
    stp     xzr, xzr, [x1], #16
    b       3b
4:  ldr     x1, =g_pv_off
    str     x22, [x1]
    ldr     x0, =empty_l1                /* lower half: no mappings yet, 39-bit like the processes' */
    sub     x0, x0, x22
    msr     ttbr0_el1, x0
    mrs     x3, tcr_el1
    bic     x3, x3, #0x3f
    mov     x4, #25
    orr     x3, x3, x4
    msr     tcr_el1, x3
    isb
    tlbi    vmalle1
    dsb     ish
    isb
    mov     x0, x19
    mov     x1, x20
    bl      arm64_main
5:  wfe
    b       5b

.section ".pgtables", "aw", %nobits
.balign 4096
.global boot_l1
boot_l1:    .skip 4096
idmap_l0:   .skip 4096
idmap_l1:   .skip 4096

.section ".bss"
.balign 4096
.global empty_l1
empty_l1:   .skip 4096
