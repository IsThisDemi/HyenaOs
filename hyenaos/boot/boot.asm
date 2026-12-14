; boot/boot.asm — Multiboot2 + transizione a higher-half long mode.
;
; GRUB carica il kernel al FISICO 1 MB (LMA) e salta a _start in 32-bit protected
; mode senza paging.  Il codice di boot vive nella sezione .boot (identity, VMA
; basso).  Dopo aver impostato le page table e abilitato il paging, salta al
; kernel higher-half (VMA 0xFFFFFFFF80000000+).
;
; Mapping impostati qui (bootstrap):
;   • Low identity   PML4[0]   → pdpt_table → pdt_table (0–1 GB, huge pages)
;       Serve durante la transizione e come direct map (offset 0) della RAM;
;       esteso a tutta la RAM dopo pmm_init (vmm_extend_identity_map).
;   • Kernel higher-half  PML4[511] → pdpt_high → pdt_table (0xFFFFFFFF80000000
;       → fisico 0–1 GB): il kernel è linkato qui e ci gira.

KERNEL_VMA equ 0xFFFFFFFF80000000
PML4_HI    equ 511          ; (0xFFFFFFFF80000000 >> 39) & 0x1FF — kernel image
PDPT_HI    equ 510          ; (0xFFFFFFFF80000000 >> 30) & 0x1FF
PML4_DM    equ 256          ; (0xFFFF800000000000 >> 39) & 0x1FF — direct map RAM

; ─── Multiboot2 header ────────────────────────────────────────────────────────
MAGIC    equ 0xe85250d6
ARCH     equ 0
HDRLEN   equ (header_end - header_start)
CHECKSUM equ (-(MAGIC + ARCH + HDRLEN) & 0xFFFFFFFF)

section .multiboot2
align 8
header_start:
    dd MAGIC
    dd ARCH
    dd HDRLEN
    dd CHECKSUM
align 8
    dw 5        ; framebuffer tag
    dw 1        ; optional
    dd 20
    dd 0
    dd 0
    dd 32
align 8
    dw 0
    dw 0
    dd 8
header_end:

; ─── Boot (identity, 32-bit) ──────────────────────────────────────────────────
section .boot
[BITS 32]
global _start
extern higher_half_entry     ; simbolo nel .text higher-half

_start:
    cli
    mov esp, boot_stack_top

    ; --- Pulisci le 5 page table di boot ---
    mov edi, pml4_table
    xor eax, eax
    mov ecx, 5 * 4096 / 4        ; pml4 + pdpt_table + pdpt_high + pdpt_dm + pdt_table
    rep stosd

    ; --- Low identity: PML4[0] → pdpt_table → pdt_table (transizione + kernel) ---
    mov dword [pml4_table], pdpt_table + 0x7
    mov dword [pdpt_table], pdt_table + 0x7

    ; --- Kernel higher-half: PML4[511] → pdpt_high → pdt_table (stessa PDT) ---
    mov dword [pml4_table + PML4_HI*8], pdpt_high + 0x7
    mov dword [pdpt_high + PDPT_HI*8],  pdt_table + 0x7

    ; --- Direct map RAM: PML4[256] → pdpt_dm → pdt_table (0–1 GB bootstrap) ---
    mov dword [pml4_table + PML4_DM*8], pdpt_dm + 0x7
    mov dword [pdpt_dm], pdt_table + 0x7

    ; --- pdt_table: identity 0–1 GB (512 huge pages da 2 MB) ---
    mov edi, pdt_table
    mov eax, 0x000087           ; P|RW|U/S|PS, phys=0
    mov ecx, 512
.fill_pdt:
    mov [edi],   eax
    mov dword [edi+4], 0
    add eax, 0x200000
    add edi, 8
    loop .fill_pdt

    ; --- Carica CR3 ---
    mov eax, pml4_table
    mov cr3, eax

    ; --- PAE ---
    mov eax, cr4
    or  eax, (1 << 5)
    mov cr4, eax

    ; --- LME (EFER) ---
    mov ecx, 0xC0000080
    rdmsr
    or  eax, (1 << 8)
    wrmsr

    ; --- Paging + PM ---
    mov eax, cr0
    or  eax, (1 << 31) | 1
    mov cr0, eax

    ; --- Far jump al trampolino 64-bit (ancora basso, identity) ---
    lgdt [gdt64.pointer]
    jmp gdt64.code_selector : trampoline64

[BITS 64]
trampoline64:
    ; Siamo in long mode, RIP ancora basso (identity).  Salta all'entry
    ; higher-half caricando il suo VMA a 64 bit.
    mov rax, higher_half_entry
    jmp rax

; ─── GDT minimale per long mode (in .boot, basso) ─────────────────────────────
section .boot
align 8
gdt64:
    dq 0
.code_selector equ $ - gdt64
    dq (1 << 43) | (1 << 44) | (1 << 47) | (1 << 53)  ; code 64-bit
.pointer:
    dw $ - gdt64 - 1
    dq gdt64

; ─── Entry higher-half (nel .text alto) ───────────────────────────────────────
section .text
[BITS 64]
global higher_half_entry
extern kmain
higher_half_entry:
    ; Stack kernel higher-half
    mov rsp, kernel_stack_top

    xor rax, rax
    mov ss, ax
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax

    ; --- Abilita SSE/SSE2 (serve al software reale: musl/gcc usano XMM) ---
    ; CR0: MP=1, EM=0 (no emulazione x87)   CR4: OSFXSR=1, OSXMMEXCPT=1
    mov rax, cr0
    and rax, ~(1 << 2)          ; EM = 0
    or  rax, (1 << 1)           ; MP = 1
    mov cr0, rax
    mov rax, cr4
    or  rax, (1 << 9) | (1 << 10)   ; OSFXSR | OSXMMEXCPT
    mov cr4, rax

    ; mbi (fisico basso) passato da GRUB in ebx → rdi (accessibile via low identity)
    mov rdi, rbx
    call kmain

.hang:
    cli
    hlt
    jmp .hang

; ─── Page table di boot + stack (in .boot, basso — scritte in 32-bit) ─────────
section .boot.bss nobits
align 4096
global pml4_table
global pdpt_table
global pdpt_high
global pdpt_dm
global pdt_table
global pdt_fb_table
pml4_table:   resb 4096
pdpt_table:   resb 4096       ; low identity (transizione)
pdpt_high:    resb 4096       ; kernel image (PML4[511])
pdpt_dm:      resb 4096       ; direct map RAM (PML4[256])
pdt_table:    resb 4096
pdt_fb_table: resb 4096       ; PDT per framebuffer VESA (mappato da fb_init)

align 16
boot_stack_bottom: resb 4096  ; stack temporaneo 32-bit (boot)
boot_stack_top:

; ─── Stack kernel higher-half (nel .bss alto) ─────────────────────────────────
section .bss
align 16
kernel_stack_bottom: resb 16384
global kernel_stack_top
kernel_stack_top:
