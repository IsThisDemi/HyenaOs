/* irq.c — eccezioni, GIC (GICv2) e generic timer per AArch64 (M-ARM.3).
 *
 * - installa VBAR_EL1 = arm64_vectors
 * - inizializza il GIC (v2 o v3, descritto dal firmware: platform.c)
 * - programma il VIRTUAL timer (CNTV, INTID 27 = PPI) a `hz` Hz — il timer
 *   virtuale è quello giusto per un guest sia su TCG sia sotto HVF
 * - l'handler IRQ conta i tick e riarma il timer */
#include <stdint.h>
#include "arm64.h"

/* ── UART minimale (per i messaggi dell'handler) ─────────────────────────── */
#define UART0_DR UART0_DR_REG
static void up(const char *s) { while (*s) { if (*s=='\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void uh(uint64_t v) { up("0x"); for (int i=60;i>=0;i-=4){int d=(v>>i)&0xf; klog_putc((uint32_t)(d<10?'0'+d:'a'+d-10));} }

/* ── GIC: v2 (memory-mapped CPU interface) or v3 (system registers) ─────────
 * Addresses and version come from the firmware's description (platform.c). */
#include "platform.h"
static volatile uint8_t *g_gicd, *g_gicc, *g_rd, *g_sgi;   /* g_rd/g_sgi: this CPU's redistributor */
static int g_v3;
static uint64_t g_route;                                    /* GICv3 IROUTER value for this CPU */
/* register access through mmio_* (arm64.h): one plain ldr/str each */
#define GICD_R(off)    mmio_r32(g_gicd + (off))
#define GICD_W(off, v) mmio_w32(g_gicd + (off), (v))
#define GICC_R(off)    mmio_r32(g_gicc + (off))
#define GICC_W(off, v) mmio_w32(g_gicc + (off), (v))
#define GICR_R(off)    mmio_r32(g_rd + (off))
#define GICR_W(off, v) mmio_w32(g_rd + (off), (v))
#define SGI_W(off, v)  mmio_w32(g_sgi + (off), (v))
#define SYSREG_W(r, v) __asm__ volatile("msr " r ", %0" :: "r"((uint64_t)(v)) : "memory")
#define SYSREG_R(r, v) __asm__ volatile("mrs %0, " r : "=r"(v) :: "memory")
#define ICC_IAR1   "S3_0_C12_C12_0"
#define ICC_EOIR1  "S3_0_C12_C12_1"
#define ICC_BPR1   "S3_0_C12_C12_3"
#define ICC_SRE    "S3_0_C12_C12_5"
#define ICC_IGRPEN1 "S3_0_C12_C12_7"
#define ICC_PMR    "S3_0_C4_C6_0"
#define ICC_IAR0   "S3_0_C12_C8_0"
#define ICC_EOIR0  "S3_0_C12_C8_1"
#define ICC_IGRPEN0 "S3_0_C12_C12_6"

#define TIMER_INTID (g_plat.timer_intid)  /* PPI: virtual timer (CNTV), 27 on almost every machine */

static void gicd_wait(void) { for (int i = 0; i < 1000000 && (GICD_R(0) & (1u << 31)); i++) ; }   /* RWP */

static void gic3_init(void) {
    uint64_t mpidr; SYSREG_R("mpidr_el1", mpidr);
    uint32_t aff = (uint32_t)(((mpidr >> 32) & 0xff) << 24 | (mpidr & 0xffffff));
    g_route = mpidr & 0xff00ffffffull;
    /* distributor: every SPI in group 1 (the non-secure world), affinity routing */
    GICD_W(0, 0); gicd_wait();
    uint32_t lines = ((GICD_R(4) & 0x1f) + 1) * 32;
    /* Interrupt groups are left as the firmware set them: group 1 on machines
     * with secure firmware, group 0 (taken as FIQ) on QEMU — whose GIC, under
     * Apple's hypervisor, cannot even take the write.  Both groups are on. */
    (void)lines;
    GICD_W(0, (1u << 4) | (1u << 1) | 1u);            /* ARE, EnableGrp1, EnableGrp0 */
    gicd_wait();
    /* this CPU's redistributor: the frame whose affinity matches ours */
    uint64_t base = g_plat.gicr, size = g_plat.gicr_size ? g_plat.gicr_size : 0x20000;
    for (uint64_t off = 0; off < size; ) {
        volatile uint8_t *rd = (volatile uint8_t *)kmap_device(base + off, 0x40000);
        uint64_t typer = mmio_r64(rd + 8);
        if ((uint32_t)(typer >> 32) == aff) { g_rd = rd; break; }
        if (typer & (1u << 4)) break;                  /* Last */
        off += (typer & (1u << 1)) ? 0x40000 : 0x20000;   /* VLPIs: two more frames */
    }
    if (!g_rd) { up("gic: no redistributor for this CPU\n"); g_rd = (volatile uint8_t *)kmap_device(base, 0x20000); }
    g_sgi = g_rd + 0x10000;
    GICR_W(0x14, GICR_R(0x14) & ~(1u << 1));           /* WAKER: ProcessorSleep off */
    for (int i = 0; i < 1000000 && (GICR_R(0x14) & (1u << 2)); i++) ;   /* ChildrenAsleep */
    /* CPU interface: system registers */
    uint64_t sre; SYSREG_R(ICC_SRE, sre); SYSREG_W(ICC_SRE, sre | 1); __asm__ volatile("isb");
    SYSREG_W(ICC_PMR, 0xff); SYSREG_W(ICC_BPR1, 0); SYSREG_W(ICC_IGRPEN1, 1); SYSREG_W(ICC_IGRPEN0, 1);
    __asm__ volatile("isb");
}

static void gic_init(void) {
    g_gicd = (volatile uint8_t *)kmap_device(g_plat.gicd, 0x10000);
    g_v3 = g_plat.gic_version >= 3;
    if (g_v3) { gic3_init(); return; }
    g_gicc = (volatile uint8_t *)kmap_device(g_plat.gicc, 0x2000);
    GICD_W(0x000, 1);               /* distributor on            */
    GICC_W(0x004, 0xFF);            /* CPU interface: every priority */
    GICC_W(0x000, 1);               /* CPU interface on          */
}
static void gic_enable(unsigned intid) {
    if (g_v3 && intid < 32) {                          /* SGI/PPI: the redistributor */
        mmio_w8(g_sgi + 0x400 + intid, 0xA0);
        SGI_W(0x100, 1u << intid);
        return;
    }
    mmio_w8(g_gicd + 0x400 + intid, 0xA0);
    if (g_v3) mmio_w64(g_gicd + 0x6000 + 8 * intid, g_route);   /* IROUTER */
    GICD_W(0x100 + (intid / 32) * 4, 1u << (intid % 32));
}

/* Enables an SPI (e.g. virtio-mmio slot i → INTID 48+i), routed to this CPU,
 * level-triggered (virtio devices keep the line high until acknowledged). */
void gic_enable_spi(unsigned intid) {
    if (!g_v3) mmio_w8(g_gicd + 0x800 + intid, 0x01);   /* ITARGETSR → CPU0 */
    uint32_t off = 0xC00 + (intid / 16) * 4;
    GICD_W(off, GICD_R(off) & ~(2u << ((intid % 16) * 2)));   /* ICFGR: level */
    gic_enable(intid);
}
static inline uint32_t gic_ack(int group0) {
    if (g_v3) { uint64_t v; if (group0) SYSREG_R(ICC_IAR0, v); else SYSREG_R(ICC_IAR1, v); return (uint32_t)v; }
    return GICC_R(0x00C);
}
static inline void gic_eoi(uint32_t iar, int group0) {
    if (g_v3) { if (group0) SYSREG_W(ICC_EOIR0, iar); else SYSREG_W(ICC_EOIR1, iar); return; }
    GICC_W(0x010, iar);
}

/* ── Generic timer (virtuale) ────────────────────────────────────────────── */
static uint64_t g_interval;
volatile uint64_t g_ticks = 0;
volatile uint32_t timer_ticks = 0;   /* atteso dai sottosistemi C portati (net.c) */

static inline void cntv_tval_set(uint64_t v){ __asm__ volatile("msr cntv_tval_el0, %0"::"r"(v)); }
static inline void cntv_ctl_set(uint64_t v){ __asm__ volatile("msr cntv_ctl_el0, %0"::"r"(v)); }

void arm64_timer_init(unsigned hz) {
    uint64_t freq; __asm__ volatile("mrs %0, cntfrq_el0":"=r"(freq));
    g_interval = freq / hz;
    gic_enable(TIMER_INTID);
    cntv_tval_set(g_interval);
    cntv_ctl_set(1);           /* enable, imask=0 */
    up("timer: cntfrq="); uh(freq); up(" interval="); uh(g_interval); up("\n");
}

/* ── Installazione vettori + abilitazione IRQ ────────────────────────────── */
extern char arm64_vectors[];
void arm64_traps_init(void) {
    __asm__ volatile("msr vbar_el1, %0" :: "r"((uint64_t)(uintptr_t)arm64_vectors));
    /* Abilita FP/SIMD (CPACR_EL1.FPEN=0b11): senza questo ogni istruzione NEON
     * trappa (ESR EC=0x07) — musl le usa in memcpy/strlen, quindi serve per
     * eseguire programmi Linux reali.  NB: il context switch non salva ancora i
     * registri FP (kernel e shell sono -mgeneral-regs-only). */
    uint64_t cpacr;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(cpacr));
    cpacr |= (3ULL << 20);
    __asm__ volatile("msr cpacr_el1, %0" :: "r"(cpacr));
    __asm__ volatile("isb");
    gic_init();
}
void arm64_irq_enable(void)  { __asm__ volatile("msr daifclr, #3" ::: "memory"); }  /* clear I */
void arm64_irq_disable(void) { __asm__ volatile("msr daifset, #3" ::: "memory"); }

/* ── Handler C (chiamati dai trampolini in vectors.S) ────────────────────── */
/* Ritorna lo SP con cui proseguire: uguale se nessun cambio, oppure quello del
 * prossimo task (scheduler round-robin) sul tick del timer. */
uint64_t schedule(uint64_t sp);   /* in sched_arm.c (assente → weak fallback) */
__attribute__((weak)) uint64_t schedule(uint64_t sp) { return sp; }

static uint64_t irq_dispatch(uint64_t sp, int group0);
uint64_t arm64_irq_dispatch(uint64_t sp) { return irq_dispatch(sp, 0); }
uint64_t arm64_fiq_dispatch(uint64_t sp) { return irq_dispatch(sp, g_v3); }   /* GICv3 group 0 */
static uint64_t irq_dispatch(uint64_t sp, int group0) {
    uint32_t iar  = gic_ack(group0);
    uint32_t intid = iar & 0xFFFFFF;
    uint64_t newsp = sp;
    if (intid >= 1020 && intid < 1024) return sp;   /* spurious: no EOI */
    { extern void random_irq(uint32_t); random_irq(intid); }   /* interrupt timing → entropy */
    if (intid == TIMER_INTID) {
        g_ticks++;
        timer_ticks++;
        cntv_tval_set(g_interval);   /* riarma */
        extern void sched_tick_account(int user);
        sched_tick_account((((uint64_t *)sp)[33] & 0xF) == 0);   /* SPSR.M: EL0t? */
        extern void xhci_poll(void);
        xhci_poll();                 /* USB keyboards and mice: polled, no MSI yet */
        newsp = schedule(sp);        /* possible context switch */
    } else if (intid >= 48 && intid < 80) {
        extern int virtio_input_irq(unsigned);
        virtio_input_irq(intid);     /* keyboard / tablet → WM + shell */
    }
    gic_eoi(iar, group0);            /* end of interrupt */
    extern uint64_t proc_on_return(uint64_t);
    return proc_on_return(newsp);    /* pending fatal signal → die before EL0 */
}

void klog_hex(const char *what, uint64_t v) { up(what); up("="); uh(v); up("\n"); }
void klog_panic(const char *what, uint64_t a, uint64_t b) {
    __asm__ volatile("msr daifset, #3" ::: "memory");
    up("\n*** PANIC: "); up(what); up(" a="); uh(a); up(" b="); uh(b); up(" ***\n");
    for (;;) __asm__ volatile("wfe");
}

static void fatal(const char *what) {
    uint64_t esr, elr, far;
    __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    __asm__ volatile("mrs %0, elr_el1" : "=r"(elr));
    __asm__ volatile("mrs %0, far_el1" : "=r"(far));
    up("\n*** "); up(what); up(" ***\n");
    up("ESR_EL1="); uh(esr); up("  ELR_EL1="); uh(elr); up("  FAR_EL1="); uh(far); up("\n");
    for (;;) __asm__ volatile("wfe");
}
/* SYNC handler: gestisce le syscall `svc` da EL0 (ABI Linux aarch64: nr in x8,
 * argomenti in x0-x5, ritorno in x0).  I fault veri terminano con fatal(). */
uint64_t arm64_sync_handler(uint64_t sp) {
    uint64_t esr; __asm__ volatile("mrs %0, esr_el1" : "=r"(esr));
    uint32_t ec = (esr >> 26) & 0x3F;
    if (ec == 0x15 && (((uint64_t *)(uintptr_t)sp)[33] & 0xF) != 0) {
        /* SVC issued from EL1 (kernel): `svc #1` = voluntary yield. */
        if ((esr & 0xFFFF) == 1) return schedule(sp);
        return sp;
    }
    if (ec == 0x15) {                       /* SVC from EL0: Linux syscall ABI */
        /* Syscalls are preemptible: on entry IRQs are masked, but blocking
         * calls (network, pipes, tty) rely on timer ticks and other tasks. */
        __asm__ volatile("msr daifclr, #3" ::: "memory");
        extern long syscall_dispatch(uint64_t *);
        extern uint64_t proc_on_return(uint64_t);
        extern int sched_sp_ok(uint64_t);
        uint64_t *f = (uint64_t *)(uintptr_t)sp;
        extern void thread_syscall_enter(uint64_t x0, long nr);
        thread_syscall_enter(f[0], (long)f[8]);
        f[0] = (uint64_t)syscall_dispatch(f);
        if (!sched_sp_ok(sp)) klog_panic("syscall: frame pointer corrupted", f[8], sp);
        __asm__ volatile("msr daifset, #3" ::: "memory");
        return proc_on_return(sp);
    }
    /* Instruction/data aborts: demand paging, otherwise kill the process. */
    if (ec == 0x20 || ec == 0x21 || ec == 0x24 || ec == 0x25) {
        uint64_t far; __asm__ volatile("mrs %0, far_el1" : "=r"(far));
        extern int   proc_handle_fault(uint64_t, uint64_t);
        extern void *task_mm(void);
        extern void  proc_exit(int, const char *);
        extern void thread_note_fault(uint64_t, uint64_t);
        thread_note_fault(far, esr);
        if (proc_handle_fault(far, esr)) { thread_note_fault(0, 0); return sp; }
        int from_el0 = (((uint64_t *)(uintptr_t)sp)[33] & 0xF) == 0;
        int user_half = (far >> 48) == 0;                      /* TTBR0: the user's, mapped or not */
        if (!from_el0 && user_half && task_mm()) {            /* a syscall touched a bad user buffer */
            extern int uaccess_fault(uint64_t *, uint64_t);
            if (uaccess_fault((uint64_t *)(uintptr_t)sp, far)) return sp;
        }
        if (task_mm() && (from_el0 || user_half)) {
            extern int proc_fault_signal(uint64_t sp, int sig);
            extern uint64_t proc_on_return(uint64_t);
            /* a user handler for SIGSEGV gets the fault (e.g. siglongjmp) */
            if (from_el0 && proc_fault_signal(sp, 11)) return proc_on_return(sp);
            extern int proc_current_pid(void);
            up("process fault: pid "); { int v = proc_current_pid(); char b[12]; int k = 0; do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) klog_putc((uint32_t)b[--k]); }
            up(" ESR="); uh(esr); up(" ELR="); uh(((uint64_t *)(uintptr_t)sp)[32]);
            up(" FAR="); uh(far); up(from_el0 ? " (user)\n" : " (kernel, in syscall)\n");
            __asm__ volatile("msr daifclr, #3" ::: "memory");
            proc_exit((int)(0x80000000u | 11u | 0x80u), "Segmentation fault");
        }
    }
    /* Any other exception from a user program becomes a signal, as on Linux:
     * BRK (abort, __builtin_trap) → SIGTRAP, misalignment → SIGBUS, trapped
     * FP → SIGFPE, undefined instructions and the rest → SIGILL. */
    {
        extern void *task_mm(void);
        int from_el0 = (((uint64_t *)(uintptr_t)sp)[33] & 0xF) == 0;
        if (from_el0 && task_mm()) {
            extern int proc_fault_signal(uint64_t sp, int sig);
            extern uint64_t proc_on_return(uint64_t);
            extern void proc_exit(int, const char *);
            int sig = 4; const char *what = "Illegal instruction";
            if (ec == 0x3C) { sig = 5; what = "Trace/breakpoint trap"; }
            else if (ec == 0x22 || ec == 0x26) { sig = 7; what = "Bus error"; }
            else if (ec == 0x2C) { sig = 8; what = "Floating point exception"; }
            if (proc_fault_signal(sp, sig)) return proc_on_return(sp);
            __asm__ volatile("msr daifclr, #3" ::: "memory");
            proc_exit((int)(0x80000000u | (uint32_t)sig | 0x80u), what);
        }
    }
    fatal("SYNC EXCEPTION (non-SVC)");
    return sp;
}
void arm64_fiq_handler(void)  { fatal("FIQ inatteso"); }
void arm64_serr_handler(void) { fatal("SError"); }
