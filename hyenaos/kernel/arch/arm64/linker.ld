/* linker.ld — ARM64 kernel linked in the upper half (VA = PA + KOFF) and
 * loaded by QEMU at physical 0x4020_0000 (the first 2 MB of RAM keep the
 * device tree QEMU places at the start of RAM). */
KOFF = 0xFFFFFF8000000000;
ENTRY(_start_pa)
SECTIONS {
    . = KOFF + 0x40200000;
    _kernel_start = .;
    .text : AT(ADDR(.text) - KOFF) {
        KEEP(*(.text.boot))
        *(.text*)
    }
    .rodata : AT(ADDR(.rodata) - KOFF) { *(.rodata*) }
    .data   : AT(ADDR(.data) - KOFF)   { *(.data*) }

    . = ALIGN(4096);
    .pgtables (NOLOAD) : AT(ADDR(.pgtables) - KOFF) { *(.pgtables) }

    . = ALIGN(16);
    __bss_start = .;
    .bss (NOLOAD) : AT(ADDR(.bss) - KOFF) { *(.bss*) *(COMMON) }
    . = ALIGN(16);
    __bss_end = .;

    /* boot stack */
    . = ALIGN(16);
    . = . + 0x10000;
    _stack_top = .;
    . = ALIGN(4096);
    _kernel_end = .;
}
_start_pa = _start - KOFF;
