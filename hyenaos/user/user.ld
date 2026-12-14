/* Linker script for HyenaOS user-space ELF64 programs.
 * Code is loaded at VMM_USER_ELF_BASE = 0x60000000 (1.5 GB), indirizzi bassi
 * standard → code model "small" (kernel higher-half → metà bassa tutta utente).
 * Stack a VMM_USER_STACK_BASE = 0x40000000 (1 GB). */

ENTRY(_start)

SECTIONS {
    . = 0x60000000;

    .text   : { *(.text*)   }
    .rodata : { *(.rodata*) }
    .data   : { *(.data*)   }
    .bss    : {
        *(COMMON)
        *(.bss*)
    }
}
