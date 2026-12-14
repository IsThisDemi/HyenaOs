/* mmu.c — kernel translation tables.
 *
 * The MMU is enabled by boot.S before any C code runs: TTBR1 holds boot_l1,
 * a level-1 table of 1 GB blocks mapping devices (0–1 GB) and RAM (1–5 GB)
 * at KOFF; TTBR0 holds empty_l1 for kernel tasks and each process' own table
 * otherwise (proc.c).  MAIR attr0 = normal write-back, attr1 = device-nGnRnE. */
#include <stdint.h>
#include "arm64.h"

extern uint64_t boot_l1[], empty_l1[];

uint64_t *mmu_kernel_l1(void)  { return boot_l1; }
uint64_t  mmu_empty_ttbr0(void) { return V2P(empty_l1); }
void      mmu_enable(void)      { }   /* done in boot.S */

/* Where the kernel runs: kernel VA = PA + g_pv_off for the image and RAM
 * (set by boot.S; KOFF when loaded where it is linked, at 0x4020_0000).  The
 * kernel half's slot s (1 GB) is the linear place of physical
 * [lin_base + s GB, +1 GB), lin_base = the GB below the kernel's own. */
uint64_t g_pv_off = KOFF;
static uint64_t lin_base(void) { return KOFF - g_pv_off; }
uint64_t kernel_pa(void) { extern char _kernel_start[]; return V2P(_kernel_start); }

#define LIN_SLOTS 496                                /* 496..511: windows (kmap) */
static const uint64_t DESC_RAM = 0x0040000000000701ull;   /* block, normal WB, inner shareable, UXN */
static const uint64_t DESC_DEV = 0x0060000000000405ull;   /* block, device nGnRnE, UXN, PXN */
static const uint64_t DESC_NC  = 0x0060000000000709ull;   /* block, normal non-cacheable (framebuffers), UXN, PXN */
static void tlb_sync(void) { __asm__ volatile("dsb ishst; tlbi vmalle1; dsb ish; isb" ::: "memory"); }
static uint64_t out_pa(uint64_t e) { return e & 0x0000ffffc0000000ull; }

/* RAM at its linear place (the boot map covers only the kernel's first 4 GB). */
void mmu_map_ram(uint64_t pa, uint64_t size) {
    if (!size || pa + size <= lin_base()) return;
    if (pa < lin_base()) { size -= lin_base() - pa; pa = lin_base(); }
    int changed = 0;
    for (uint64_t s = (pa - lin_base()) >> 30; s <= (pa + size - 1 - lin_base()) >> 30 && s < LIN_SLOTS; s++)
        if (!(boot_l1[s] & 1)) { boot_l1[s] = (lin_base() + (s << 30)) | DESC_RAM; changed = 1; }
    if (changed) tlb_sync();
}
/* Is physical [pa, pa+size) RAM the linear map reaches? */
int mmu_is_linear_ram(uint64_t pa, uint64_t size) {
    if (pa < lin_base() || !size) return 0;
    for (uint64_t s = (pa - lin_base()) >> 30; s <= (pa + size - 1 - lin_base()) >> 30; s++)
        if (s >= LIN_SLOTS || (boot_l1[s] & 0xfff) != (DESC_RAM & 0xfff)) return 0;
    return 1;
}

/* Physical [pa, pa+size) in the kernel half with the given block attributes:
 * at its linear place when that slot is free or already maps it the same way,
 * else in windows taken from the top of the kernel half (devices of machines
 * whose RAM is far from them, 64-bit PCIe BARs).  0 if out of windows. */
static void *kmap(uint64_t pa, uint64_t size, uint64_t desc) {
    if (!size) return 0;
    uint64_t first = pa >> 30, last = (pa + size - 1) >> 30, n = last - first + 1;
    if (pa >= lin_base() && ((pa + size - 1 - lin_base()) >> 30) < LIN_SLOTS) {
        uint64_t s0 = (pa - lin_base()) >> 30;
        int ok = 1;
        for (uint64_t k = 0; k < n; k++) {
            uint64_t e = boot_l1[s0 + k];
            if ((e & 1) && !(out_pa(e) == (first + k) << 30 && (e & 0xfff) == (desc & 0xfff))) ok = 0;
        }
        if (ok) {
            for (uint64_t k = 0; k < n; k++) if (!(boot_l1[s0 + k] & 1)) boot_l1[s0 + k] = ((first + k) << 30) | desc;
            tlb_sync();
            return P2V(pa);
        }
    }
    for (uint64_t s = LIN_SLOTS; s + n <= 512; s++) {         /* a window mapping it already */
        int ok = 1;
        for (uint64_t k = 0; k < n && ok; k++) {
            uint64_t e = boot_l1[s + k];
            if (!(e & 1) || out_pa(e) != (first + k) << 30 || (e & 0xfff) != (desc & 0xfff)) ok = 0;
        }
        if (ok) return (void *)(KOFF + (s << 30) + (pa & ((1ull << 30) - 1)));
    }
    for (uint64_t s = 512 - n; s >= LIN_SLOTS; s--) {          /* free windows, from the top */
        int ok = 1;
        for (uint64_t k = 0; k < n; k++) if (boot_l1[s + k] & 1) ok = 0;
        if (!ok) continue;
        for (uint64_t k = 0; k < n; k++) boot_l1[s + k] = ((first + k) << 30) | desc;
        tlb_sync();
        return (void *)(KOFF + (s << 30) + (pa & ((1ull << 30) - 1)));
    }
    return 0;
}
/* Device registers (PCIe configuration space, BARs, the GIC, the UART…). */
void *kmap_device(uint64_t pa, uint64_t size) { return kmap(pa, size, DESC_DEV); }
/* A framebuffer: RAM stays at its linear place, a video card's memory is
 * mapped write-combining (normal, non-cacheable). */
void *kmap_framebuffer(uint64_t pa, uint64_t size) {
    return mmu_is_linear_ram(pa, size) ? P2V(pa) : kmap(pa, size, DESC_NC);
}
/* Firmware tables in memory (ACPI): RAM, wherever it is. */
void *kmap_firmware(uint64_t pa, uint64_t size) {
    return mmu_is_linear_ram(pa, size) ? P2V(pa) : kmap(pa, size, DESC_RAM);
}
