/* user.ld — il programma utente è linkato a 0x8000_0000 (blocco 2–3 GB, che la
 * MMU del kernel mappa come Normal + accessibile da EL0). */
ENTRY(_start)
SECTIONS {
    . = 0x80000000;
    .text : { *(.text*) }
    .rodata : { *(.rodata*) }
    .data : { *(.data*) }
    .bss : { *(.bss*) *(COMMON) }
}
