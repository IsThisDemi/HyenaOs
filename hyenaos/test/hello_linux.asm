; test/hello_linux.asm — minimal Linux x86-64 ELF, pure syscalls (no libc)
;
; Build:
;   nasm -f elf64 hello_linux.asm -o hello_linux.o
;   x86_64-elf-ld -static -m elf_x86_64 hello_linux.o -o hello_linux
;   (binary loads at 0x400000, below HyenaOS's 0x60000000 → detected as Linux ELF)
;
; Run on HyenaOS:  exec hello_linux

BITS 64

section .data
msg     db "Hello from Linux ELF on HyenaOS!", 10
msglen  equ $ - msg
pid_msg db "My PID: "
pid_len equ $ - pid_msg
nl      db 10

section .text
global _start

; ── helper: print decimal uint64 in rdx, len bytes ─────────────────────────
print_dec:
    ; rdi = number to print
    push rbp
    mov  rbp, rsp
    sub  rsp, 32
    lea  rsi, [rbp - 24]          ; buffer top
    mov  byte [rsi], 10           ; newline at end
    mov  rcx, 1                   ; count = 1 (newline)
    test rdi, rdi
    jnz  .digits
    mov  byte [rsi - 1], '0'
    dec  rsi
    inc  rcx
    jmp  .print
.digits:
    mov  rax, rdi
    mov  r10, 10
.loop:
    xor  rdx, rdx
    div  r10
    add  dl, '0'
    dec  rsi
    mov  [rsi], dl
    inc  rcx
    test rax, rax
    jnz  .loop
.print:
    ; sys_write(1, rsi, rcx)
    mov  rax, 1
    mov  rdi, 1
    mov  rdx, rcx
    syscall
    add  rsp, 32
    pop  rbp
    ret

_start:
    ; sys_write(1, msg, msglen)
    mov  rax, 1
    mov  rdi, 1
    mov  rsi, msg
    mov  rdx, msglen
    syscall

    ; sys_write(1, pid_msg, pid_len)
    mov  rax, 1
    mov  rdi, 1
    mov  rsi, pid_msg
    mov  rdx, pid_len
    syscall

    ; sys_getpid() → rax
    mov  rax, 39
    syscall
    mov  rdi, rax
    call print_dec

    ; sys_exit(0)
    mov  rax, 60
    xor  rdi, rdi
    syscall
