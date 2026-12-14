/* vectors.S — tabella dei vettori di eccezione AArch64 (VBAR_EL1).
 *
 * 16 entry da 128 byte: 4 gruppi (Current EL SP0, Current EL SPx, Lower EL
 * AArch64, Lower EL AArch32) × 4 tipi (Sync, IRQ, FIQ, SError).
 * Giriamo a EL1 con SP_EL1 → gli IRQ arrivano all'entry "Current EL SPx / IRQ".
 * Ogni handler salva x0-x30, chiama il C, ripristina e fa `eret`. */

.macro SAVE_GP
    sub     sp, sp, #256
    stp     x0,  x1,  [sp, #16*0]
    stp     x2,  x3,  [sp, #16*1]
    stp     x4,  x5,  [sp, #16*2]
    stp     x6,  x7,  [sp, #16*3]
    stp     x8,  x9,  [sp, #16*4]
    stp     x10, x11, [sp, #16*5]
    stp     x12, x13, [sp, #16*6]
    stp     x14, x15, [sp, #16*7]
    stp     x16, x17, [sp, #16*8]
    stp     x18, x19, [sp, #16*9]
    stp     x20, x21, [sp, #16*10]
    stp     x22, x23, [sp, #16*11]
    stp     x24, x25, [sp, #16*12]
    stp     x26, x27, [sp, #16*13]
    stp     x28, x29, [sp, #16*14]
    str     x30,      [sp, #16*15]
.endm

.macro RESTORE_GP
    ldp     x0,  x1,  [sp, #16*0]
    ldp     x2,  x3,  [sp, #16*1]
    ldp     x4,  x5,  [sp, #16*2]
    ldp     x6,  x7,  [sp, #16*3]
    ldp     x8,  x9,  [sp, #16*4]
    ldp     x10, x11, [sp, #16*5]
    ldp     x12, x13, [sp, #16*6]
    ldp     x14, x15, [sp, #16*7]
    ldp     x16, x17, [sp, #16*8]
    ldp     x18, x19, [sp, #16*9]
    ldp     x20, x21, [sp, #16*10]
    ldp     x22, x23, [sp, #16*11]
    ldp     x24, x25, [sp, #16*12]
    ldp     x26, x27, [sp, #16*13]
    ldp     x28, x29, [sp, #16*14]
    ldr     x30,      [sp, #16*15]
    add     sp, sp, #256
.endm

/* Frame COMPLETO per gli IRQ: x0-x30 + ELR_EL1 + SPSR_EL1 (272 byte, 34 slot).
 * Serve al context switch preemptivo: lo scheduler può ripartire da un altro
 * task cambiando SP, e l'eret ripristina PC/stato dal frame del nuovo task. */
.macro SAVE_FRAME
    sub     sp, sp, #816                  /* x0-x30, SP_EL0, ELR, SPSR, q0-q31, fpsr/fpcr, TPIDR_EL0 */
    stp     x0,  x1,  [sp, #16*0]
    stp     x2,  x3,  [sp, #16*1]
    stp     x4,  x5,  [sp, #16*2]
    stp     x6,  x7,  [sp, #16*3]
    stp     x8,  x9,  [sp, #16*4]
    stp     x10, x11, [sp, #16*5]
    stp     x12, x13, [sp, #16*6]
    stp     x14, x15, [sp, #16*7]
    stp     x16, x17, [sp, #16*8]
    stp     x18, x19, [sp, #16*9]
    stp     x20, x21, [sp, #16*10]
    stp     x22, x23, [sp, #16*11]
    stp     x24, x25, [sp, #16*12]
    stp     x26, x27, [sp, #16*13]
    stp     x28, x29, [sp, #16*14]
    mrs     x9,  sp_el0
    stp     x30, x9,  [sp, #16*15]   /* slot 30 = x30, slot 31 = SP_EL0 */
    mrs     x9,  elr_el1
    mrs     x10, spsr_el1
    stp     x9,  x10, [sp, #16*16]   /* slot 32,33 = ELR, SPSR */
    stp     q0,  q1, [sp, #272+32*0]
    stp     q2,  q3, [sp, #272+32*1]
    stp     q4,  q5, [sp, #272+32*2]
    stp     q6,  q7, [sp, #272+32*3]
    stp     q8,  q9, [sp, #272+32*4]
    stp     q10,  q11, [sp, #272+32*5]
    stp     q12,  q13, [sp, #272+32*6]
    stp     q14,  q15, [sp, #272+32*7]
    stp     q16,  q17, [sp, #272+32*8]
    stp     q18,  q19, [sp, #272+32*9]
    stp     q20,  q21, [sp, #272+32*10]
    stp     q22,  q23, [sp, #272+32*11]
    stp     q24,  q25, [sp, #272+32*12]
    stp     q26,  q27, [sp, #272+32*13]
    stp     q28,  q29, [sp, #272+32*14]
    stp     q30,  q31, [sp, #272+32*15]
    mrs     x9,  fpsr
    mrs     x10, fpcr
    add     x11, sp, #784
    stp     x9,  x10, [x11]
    mrs     x9,  tpidr_el0                /* user thread pointer (TLS) is per task */
    str     x9,  [sp, #800]
.endm

.macro RESTORE_FRAME
    ldp     x9,  x10, [sp, #16*16]
    msr     elr_el1,  x9
    msr     spsr_el1, x10
    ldr     x9,  [sp, #16*15+8]      /* SP_EL0 del task (userspace) */
    msr     sp_el0, x9
    ldr     x9,  [sp, #800]
    msr     tpidr_el0, x9
    add     x11, sp, #784
    ldp     x9,  x10, [x11]
    msr     fpsr, x9
    msr     fpcr, x10
    ldp     q0,  q1, [sp, #272+32*0]
    ldp     q2,  q3, [sp, #272+32*1]
    ldp     q4,  q5, [sp, #272+32*2]
    ldp     q6,  q7, [sp, #272+32*3]
    ldp     q8,  q9, [sp, #272+32*4]
    ldp     q10,  q11, [sp, #272+32*5]
    ldp     q12,  q13, [sp, #272+32*6]
    ldp     q14,  q15, [sp, #272+32*7]
    ldp     q16,  q17, [sp, #272+32*8]
    ldp     q18,  q19, [sp, #272+32*9]
    ldp     q20,  q21, [sp, #272+32*10]
    ldp     q22,  q23, [sp, #272+32*11]
    ldp     q24,  q25, [sp, #272+32*12]
    ldp     q26,  q27, [sp, #272+32*13]
    ldp     q28,  q29, [sp, #272+32*14]
    ldp     q30,  q31, [sp, #272+32*15]
    ldp     x0,  x1,  [sp, #16*0]
    ldp     x2,  x3,  [sp, #16*1]
    ldp     x4,  x5,  [sp, #16*2]
    ldp     x6,  x7,  [sp, #16*3]
    ldp     x8,  x9,  [sp, #16*4]
    ldp     x10, x11, [sp, #16*5]
    ldp     x12, x13, [sp, #16*6]
    ldp     x14, x15, [sp, #16*7]
    ldp     x16, x17, [sp, #16*8]
    ldp     x18, x19, [sp, #16*9]
    ldp     x20, x21, [sp, #16*10]
    ldp     x22, x23, [sp, #16*11]
    ldp     x24, x25, [sp, #16*12]
    ldp     x26, x27, [sp, #16*13]
    ldp     x28, x29, [sp, #16*14]
    ldr     x30,      [sp, #16*15]
    add     sp, sp, #816
.endm

/* Un'entry del vettore: allineata a 128 byte, salta al trampolino. */
.macro VENTRY handler
    .align 7
    b       \handler
.endm

.section ".text"
.align 11                      /* la tabella dev'essere allineata a 2 KB */
.global arm64_vectors
arm64_vectors:
    /* Current EL with SP0 */
    VENTRY  vec_sync            /* 0x000 */
    VENTRY  vec_irq             /* 0x080 */
    VENTRY  vec_fiq             /* 0x100 */
    VENTRY  vec_serr            /* 0x180 */
    /* Current EL with SPx  (qui giriamo noi) */
    VENTRY  vec_sync            /* 0x200 */
    VENTRY  vec_irq             /* 0x280 */
    VENTRY  vec_fiq             /* 0x300 */
    VENTRY  vec_serr            /* 0x380 */
    /* Lower EL, AArch64 (userspace, in futuro) */
    VENTRY  vec_sync            /* 0x400 */
    VENTRY  vec_irq             /* 0x480 */
    VENTRY  vec_fiq             /* 0x500 */
    VENTRY  vec_serr            /* 0x580 */
    /* Lower EL, AArch32 (non usato) */
    VENTRY  vec_sync            /* 0x600 */
    VENTRY  vec_irq             /* 0x680 */
    VENTRY  vec_fiq             /* 0x700 */
    VENTRY  vec_serr            /* 0x780 */

/* IRQ: salva il frame completo, passa SP al dispatcher (che può ritornare lo SP
 * di un ALTRO task → context switch), ripristina dal nuovo SP e eret. */
vec_irq:
    SAVE_FRAME
    mov     x0, sp
    bl      arm64_irq_dispatch
    mov     sp, x0
    RESTORE_FRAME
    eret

/* Avvio del primo task: carica il suo SP e "ritorna" nel task via eret.
 * x0 = sp del frame iniziale del task.  Non ritorna mai. */
.global arm64_ctx_first
arm64_ctx_first:
    mov     sp, x0
    RESTORE_FRAME
    eret

/* SYNC: frame completo (per leggere/scrivere i registri sulle syscall svc).
 * L'handler riceve SP e ritorna SP (immutato per le svc; per i fault non torna). */
vec_sync:
    SAVE_FRAME
    mov     x0, sp
    bl      arm64_sync_handler
    /* Syscalls run with IRQs re-enabled (network code relies on ticks).  The
     * restore sequence MUST run masked: an IRQ taken after ELR_EL1/SPSR_EL1
     * are reloaded would overwrite them and the eret would resume garbage. */
    msr     daifset, #3
    mov     sp, x0
    RESTORE_FRAME
    eret

/* Entra in userspace (EL0): x0 = entry point, x1 = cima dello stack utente. */
.global arm64_enter_user
arm64_enter_user:
    msr     sp_el0, x1
    msr     elr_el1, x0
    mov     x2, xzr           /* SPSR = 0 → EL0t, DAIF=0 (interrupt on) */
    msr     spsr_el1, x2
    isb
    eret

/* FIQ: GICv3 group-0 interrupts arrive here (machines without secure
 * firmware, QEMU among them, start every interrupt in group 0): the same path
 * as an IRQ, context switch included. */
vec_fiq:
    SAVE_FRAME
    mov     x0, sp
    bl      arm64_fiq_dispatch
    mov     sp, x0
    RESTORE_FRAME
    eret

vec_serr:
    SAVE_GP
    bl      arm64_serr_handler
    RESTORE_GP
    eret

/* ── uaccess recovery (syscall.c, irq.c) ─────────────────────────────────
 * kjmp_set(jb) saves the callee-saved registers, sp and the interrupt mask
 * and returns 0; kjmp_long(jb) resumes there with kjmp_set returning 1.  A
 * syscall that touches a bad user address returns -EFAULT this way instead
 * of the process being killed inside the kernel. */
    .global kjmp_set
kjmp_set:
    stp x19, x20, [x0, #0]
    stp x21, x22, [x0, #16]
    stp x23, x24, [x0, #32]
    stp x25, x26, [x0, #48]
    stp x27, x28, [x0, #64]
    stp x29, x30, [x0, #80]
    mov x1, sp
    str x1, [x0, #96]
    mrs x1, daif
    str x1, [x0, #104]
    mov x0, #0
    ret
    .global kjmp_long
kjmp_long:
    ldp x19, x20, [x0, #0]
    ldp x21, x22, [x0, #16]
    ldp x23, x24, [x0, #32]
    ldp x25, x26, [x0, #48]
    ldp x27, x28, [x0, #64]
    ldp x29, x30, [x0, #80]
    ldr x1, [x0, #96]
    mov sp, x1
    ldr x1, [x0, #104]
    msr daif, x1
    mov x0, #1
    ret
