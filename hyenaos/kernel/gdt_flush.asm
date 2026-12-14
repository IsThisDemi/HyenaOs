; kernel/gdt_flush.asm
; void gdt_flush(gdtr_t *gdtr)   — SysV AMD64: arg1 in rdi
;
; 1. lgdt: carica il nuovo GDTR
; 2. Ricarica i registri di segmento dati (flush descriptor cache)
; 3. Ricarica CS via lretq (unico modo in 64-bit)

[BITS 64]
section .text
global gdt_flush

gdt_flush:
    lgdt [rdi]          ; carica il nuovo GDTR dalla struttura puntata da rdi

    ; Ricarica i segmenti dati con il nuovo kernel data selector (0x10)
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax

    ; Ricarica CS tramite far return sintetico.
    ; lretq legge dallo stack (ordine da basso a alto):
    ;   [rsp+0]  = nuovo RIP  (8 byte)
    ;   [rsp+8]  = nuovo CS   (8 byte, solo i 16 bit bassi usati)
    ;
    ; Alla chiamata, [rsp] contiene il return address.
    ; Togliamo il return address, spingiamo CS poi il return address,
    ; poi lretq li consuma entrambi: CS <- 0x08, RIP <- return address.

    pop  rax            ; rax = return address
    push qword 0x08     ; push nuovo CS (GDT_SEL_KERNEL_CODE)
    push rax            ; push return address
    o64 retf            ; far return 64-bit: CS <- 0x08, RIP <- return address
