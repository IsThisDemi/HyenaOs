/* user_blob.S — embedda l'ELF del programma utente nell'immagine del kernel,
 * così l'ELF loader può caricarlo dalla memoria (non abbiamo ancora un FS). */
.section .rodata
.balign 8
.global user_elf_start
user_elf_start:
.incbin "kernel/arch/arm64/user_hello.elf"
.global user_elf_end
user_elf_end:
