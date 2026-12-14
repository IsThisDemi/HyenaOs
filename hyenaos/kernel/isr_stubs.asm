; kernel/isr_stubs.asm
; Stub di ingresso/uscita per eccezioni e IRQ hardware.
;
; In 64-bit, alla chiamata di un interrupt/eccezione la CPU fa push di:
;   [rsp+0]  RIP
;   [rsp+8]  CS
;   [rsp+16] RFLAGS
;   [rsp+24] RSP  (solo se cambio privilegio)
;   [rsp+32] SS   (idem)
;
; Le eccezioni con error code (DF=8, GP=13, PF=14) pushano anche l'error
; code PRIMA di RIP — quindi è già sullo stack quando entriamo nello stub.

[BITS 64]

; ── Macro: salva / ripristina tutti i registri general-purpose ─────────────
%macro PUSHALL 0
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
%endmacro

%macro POPALL 0
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
%endmacro

; ── Handler C dichiarati in idt.c / syscall.c ──────────────────────────────
extern isr_exception_handler
extern irq0_c_handler
extern irq1_c_handler
extern irq12_c_handler
extern syscall_c_handler

; ── Globals per SYS_FORK / SYS_EXEC (definiti in syscall.c) ───────────────
extern g_syscall_user_rip
extern g_syscall_user_rflags
extern g_syscall_user_rsp
extern g_syscall_iret_frame

; ── Stub unificati per eccezioni CPU 0..31 ────────────────────────────────
; Ogni stub normalizza lo stack a un frame comune e chiama
; isr_exception_handler(rdi = &frame).  I vettori senza error code pushano un
; error code fittizio (0) così il layout del frame è identico per tutti.
%macro ISR_NOERR 1       ; %1 = numero vettore
global isr%1
isr%1:
    push 0               ; error code fittizio
    push %1              ; numero vettore
    jmp isr_common
%endmacro

%macro ISR_ERR 1         ; %1 = numero vettore (la CPU ha già pushato l'errcode)
global isr%1
isr%1:
    push %1              ; numero vettore
    jmp isr_common
%endmacro

; ── Stub generico per IRQ (nessun error code) ─────────────────────────────
%macro IRQ_STUB 2        ; %1 = nome stub, %2 = handler C
global %1
%1:
    PUSHALL
    call %2
    POPALL
    iretq
%endmacro

section .text

; ── Eccezioni CPU 0..31 ───────────────────────────────────────────────────
; Punto d'ingresso comune: salva i registri, passa il frame al dispatcher C.
isr_common:
    PUSHALL
    cld                  ; DF=0 per il codice C (string ops)
    mov  rdi, rsp        ; arg1 = &frame (r15 in cima)
    call isr_exception_handler
    POPALL
    add  rsp, 16         ; scarta vettore + error code
    iretq

; Vettori CON error code: 8,10,11,12,13,14,17,21 — gli altri senza.
ISR_NOERR 0
ISR_NOERR 1
ISR_NOERR 2
ISR_NOERR 3
ISR_NOERR 4
ISR_NOERR 5
ISR_NOERR 6
ISR_NOERR 7
ISR_ERR   8
ISR_NOERR 9
ISR_ERR   10
ISR_ERR   11
ISR_ERR   12
ISR_ERR   13
ISR_ERR   14
ISR_NOERR 15
ISR_NOERR 16
ISR_ERR   17
ISR_NOERR 18
ISR_NOERR 19
ISR_NOERR 20
ISR_ERR   21
ISR_NOERR 22
ISR_NOERR 23
ISR_NOERR 24
ISR_NOERR 25
ISR_NOERR 26
ISR_NOERR 27
ISR_NOERR 28
ISR_NOERR 29
ISR_NOERR 30
ISR_NOERR 31

; ── IRQ0 — timer preemptivo ────────────────────────────────────────────────
; Chiama irq0_schedule(old_rsp) che:
;   1. Salva old_rsp nel task corrente
;   2. Invia EOI al PIC
;   3. Sceglie il prossimo task (round-robin)
;   4. Ritorna il nuovo RSP
; Poi carica il nuovo RSP e ripristina il contesto del nuovo task.
extern irq0_schedule
global irq0_handler
irq0_handler:
    PUSHALL
    mov  rdi, rsp           ; arg1 = old RSP (punta al primo reg salvato)
    call irq0_schedule      ; rax = nuovo RSP
    mov  rsp, rax           ; switch allo stack del nuovo task
    POPALL
    iretq

; ── IRQ1 — tastiera ────────────────────────────────────────────────────────
IRQ_STUB irq1_handler, irq1_c_handler

; ── IRQ12 — mouse PS/2 (PIC2, INT 44) ─────────────────────────────────────
IRQ_STUB irq12_handler, irq12_c_handler

; ── INT 0x80 — syscall interface (DPL=3, usabile da ring 3) ────────────────
; Convenzione di chiamata per l'utente:
;   rax = numero syscall
;   rdi = arg1,  rsi = arg2,  rdx = arg3
; Il CPU fa il ring-switch usando TSS.RSP0 come stack kernel, e poi pusha:
;   SS(user), RSP(user), RFLAGS, CS(user), RIP(user)
; L'handler riorganizza i parametri per la SysV ABI C e chiama
; syscall_c_handler(nr, arg1, arg2, arg3).
; Il valore di ritorno (rax) viene restituito in rax al chiamante ring-3.
global int80_handler
int80_handler:
    ; Salva i caller-saved che syscall_c_handler (funzione C) può modificare
    ; e che GCC utente potrebbe tenere in questi registri attraverso syscall.
    ; (r8-r11 non sono nei clobber delle inline-asm → GCC li crede preservati)
    push r8
    push r9
    push r10
    push r11

    ; ── Salva contesto utente per SYS_FORK / SYS_EXEC ─────────────────────
    ; Stack layout dopo i 4 push:
    ;   [rsp+32] = user RIP,  [rsp+48] = user RFLAGS,  [rsp+56] = user RSP
    ; r8 è libero: il valore originale è già salvato nello stack a [rsp+24].
    mov  r8, [rsp+32]
    mov  [rel g_syscall_user_rip],    r8
    mov  r8, [rsp+48]
    mov  [rel g_syscall_user_rflags], r8
    mov  r8, [rsp+56]
    mov  [rel g_syscall_user_rsp],    r8
    lea  r8, [rsp+32]
    mov  [rel g_syscall_iret_frame],  r8

    ; Remappa args prima di toccare lo stack callee-saved.
    ; All'ingresso: rax=nr, rdi=a1, rsi=a2, rdx=a3 (tutti ancora intatti).
    mov  r10, rdx           ; salva a3 in r10
    mov  rdx, rsi           ; rdx = a2
    mov  rsi, rdi           ; rsi = a1
    mov  rdi, rax           ; rdi = nr
    mov  rcx, r10           ; rcx = a3

    ; Salva i registri callee-saved (rbx, rbp, r12-r15)
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15

    call syscall_c_handler  ; rax = valore di ritorno

    pop  r15
    pop  r14
    pop  r13
    pop  r12
    pop  rbx
    pop  rbp

    ; Ripristina i caller-saved salvati all'ingresso
    pop  r11
    pop  r10
    pop  r9
    pop  r8

    iretq                   ; ripristina RIP/CS/RFLAGS/RSP(user)/SS(user)

; ── Linux syscall entry (via SYSCALL instruction / MSR_LSTAR) ─────────────
; CPU at entry: rcx=user RIP, r11=user RFLAGS, RSP=user RSP.
; Linux ABI:    rax=nr, rdi=a1, rsi=a2, rdx=a3, r10=a4, r8=a5, r9=a6.
; We switch to a dedicated kernel stack, call the C handler, sysretq back.

extern linux_syscall_c_handler
extern lx_signal_dispatch

global linux_syscall_user_rsp
global linux_syscall_kstack_top
global linux_syscall_user_rip
global linux_syscall_user_rflags
global lx_saved_regs

section .bss
linux_syscall_user_rsp:  resq 1
linux_syscall_kstack_top: resq 1
linux_syscall_user_rip:   resq 1
linux_syscall_user_rflags: resq 1
; Stato completo dei registri utente al momento della syscall, in ordine POPALL
; (r15,r14,r13,r12,r11,r10,r9,r8,rbp,rdi,rsi,rdx,rcx,rbx,rax) — per fork Linux.
lx_saved_regs:            resq 15

section .text
global linux_syscall_entry
linux_syscall_entry:
    ; save user RSP, load kernel RSP
    mov [rel linux_syscall_user_rsp], rsp
    mov rsp, [rel linux_syscall_kstack_top]

    ; Salva lo user RSP sul kernel stack PER-TASK (non nel global): con la
    ; futex sti;hlt una syscall è preemptibile, e un altro task sovrascriverebbe
    ; il global → al ritorno l'iretq userebbe lo stack utente sbagliato.
    push qword [rel linux_syscall_user_rsp]

    ; Esponi RIP/RFLAGS utente al C (per fork/clone: il figlio riprende qui). */
    mov [rel linux_syscall_user_rip], rcx
    mov [rel linux_syscall_user_rflags], r11

    ; Salva lo stato completo dei registri utente (ordine POPALL) per fork Linux.
    mov [rel lx_saved_regs + 0],  r15
    mov [rel lx_saved_regs + 8],  r14
    mov [rel lx_saved_regs + 16], r13
    mov [rel lx_saved_regs + 24], r12
    mov [rel lx_saved_regs + 32], r11
    mov [rel lx_saved_regs + 40], r10
    mov [rel lx_saved_regs + 48], r9
    mov [rel lx_saved_regs + 56], r8
    mov [rel lx_saved_regs + 64], rbp
    mov [rel lx_saved_regs + 72], rdi
    mov [rel lx_saved_regs + 80], rsi
    mov [rel lx_saved_regs + 88], rdx
    mov [rel lx_saved_regs + 96], rcx
    mov [rel lx_saved_regs + 104], rbx
    mov [rel lx_saved_regs + 112], rax

    ; save user RIP and RFLAGS (clobbered by call)
    push rcx            ; user RIP  (for iretq)
    push r11            ; user RFLAGS (for iretq)

    ; save callee-saved registers that GCC may use
    push rbx
    push rbp
    push r12
    push r13
    push r14
    push r15

    ; ── Linux ABI: TUTTI i registri tranne rax/rcx/r11 sono PRESERVATI. ──
    ; Salviamo i registri argomento (rdi/rsi/rdx/r10/r8/r9), altrimenti il
    ; remapping li clobbera e il programma utente vede valori corrotti dopo
    ; la syscall (es. un FILE* tenuto in r8).
    push rdi
    push rsi
    push rdx
    push r10
    push r8
    push r9

    ; Build C call: linux_syscall_c_handler(nr, a1, a2, a3, a4, a5, a6)
    ; SysV AMD64 ABI: rdi,rsi,rdx,rcx,r8,r9, poi stack per il 7°.
    ; Ingresso: rax=nr, rdi=a1, rsi=a2, rdx=a3, r10=a4, r8=a5, r9=a6.
    push r9             ; a6 → 7° arg (sullo stack)
    mov  r9,  r8        ; a5 → r9
    mov  r8,  r10       ; a4 → r8
    mov  rcx, rdx       ; a3 → rcx
    mov  rdx, rsi       ; a2 → rdx
    mov  rsi, rdi       ; a1 → rsi
    mov  rdi, rax       ; nr → rdi

    call linux_syscall_c_handler
    ; rax = valore di ritorno

    add  rsp, 8         ; scarta la copia di a6

    ; ── Consegna segnali: costruisce il rt_sigframe e reindirizza all'handler.
    ; rsp punta ora al frame dei registri utente (r9 … user_rsp).  rbx è
    ; callee-saved (il C lo preserva) → lo usiamo per salvare rax.
    mov  rbx, rax
    mov  rdi, rsp      ; arg1 = lx_sframe_t*
    mov  rsi, rax      ; arg2 = valore di ritorno della syscall
    sub  rsp, 8        ; allinea a 16 per la call
    call lx_signal_dispatch
    add  rsp, 8
    mov  rax, rbx      ; ripristina il valore di ritorno

    ; Ripristina i registri argomento utente (LIFO)
    pop  r9
    pop  r8
    pop  r10
    pop  rdx
    pop  rsi
    pop  rdi

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbp
    pop rbx

    pop r11             ; user RFLAGS
    pop rcx             ; user RIP
    ; [rsp] = user RSP salvato PER-TASK sul kernel stack all'ingresso.

    ; Use iretq instead of sysretq: sysretq would set CS = STAR[63:48]+16 = 0x2B
    ; which is not a valid GDT entry in HyenaOS (user code is 0x1B, index 3).
    ; iretq pops RIP/CS/RFLAGS/RSP/SS from the kernel stack — no STAR dependence.
    push 0x23                               ; SS  = user data (RPL=3)
    push qword [rsp+8]                      ; RSP = user stack (per-task, da [rsp+8])
    push r11                                ; RFLAGS
    push 0x1B                               ; CS  = user code (RPL=3)
    push rcx                                ; RIP = address after syscall insn
    iretq

; ── idt_flush ──────────────────────────────────────────────────────────────
; void idt_flush(idtr_t *idtr)  — SysV AMD64: arg in rdi
global idt_flush
idt_flush:
    lidt [rdi]
    ret
