/* HyenaOS — higher-half kernel linker script.
 *
 * Il kernel è LINKATO in higher-half (VMA 0xFFFFFFFF80000000 + 1 MB) ma
 * CARICATO da GRUB al fisico 1 MB (LMA).  Il codice di boot (.boot) resta
 * identity (VMA=LMA basso) perché GRUB salta a _start in 32-bit senza paging;
 * dopo aver abilitato il paging e mappato l'higher-half, il boot salta in alto.
 *
 * Direct map di tutta la RAM fisica: 0xFFFF800000000000 (P2V(p)=p+base).
 * Metà bassa dello spazio virtuale = spazio utente (indirizzi standard).      */

KERNEL_VMA = 0xFFFFFFFF80000000;

ENTRY(_start)

SECTIONS {
    . = 1M;
    kernel_phys_start = .;

    /* ── Boot: identity (VMA=LMA basso) — trampolino 32→64 bit + page table ── */
    .boot ALIGN(4K) : {
        *(.multiboot2)
        *(.boot)
        *(.boot.bss)
    }

    /* ── Kernel higher-half: VMA alto, LMA (AT) = VMA - KERNEL_VMA (fisico) ── */
    . += KERNEL_VMA;

    .text ALIGN(4K) : AT(ADDR(.text) - KERNEL_VMA) {
        *(.text*)
    }
    .rodata ALIGN(4K) : AT(ADDR(.rodata) - KERNEL_VMA) {
        *(.rodata*)
    }
    .data ALIGN(4K) : AT(ADDR(.data) - KERNEL_VMA) {
        *(.data*)
    }
    .bss ALIGN(4K) : AT(ADDR(.bss) - KERNEL_VMA) {
        *(COMMON)
        *(.bss*)
    }

    kernel_phys_end = . - KERNEL_VMA;
}
