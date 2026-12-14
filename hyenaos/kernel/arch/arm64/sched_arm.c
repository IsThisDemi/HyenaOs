/* sched_arm.c — preemptive scheduler for AArch64.
 *
 * Every task has its own kernel stack; on top of it we build a "fake"
 * exception frame (x0-x30 = 0, ELR = entry, SPSR = EL1h or EL0t) so that the
 * first eret "returns" into the task.  The timer tick and voluntary yields call
 * schedule(), which saves the current SP in the TCB and returns the next one.
 *
 * Task states:
 *   RUNNABLE  — eligible to run
 *   SLEEPING  — waiting until g_ticks >= wake_tick (task_sleep_ticks)
 *   DEAD      — slot free for reuse
 * Slot 0 is the idle task: it runs only when nothing else is runnable and
 * executes WFI, so an idle system costs ~0% host CPU.
 *
 * (Phase B in docs/PLAN.md replaces this with wait queues, priorities and
 * per-process address spaces.) */
#include <stdint.h>
#include "arm64.h"

#define TASK_CEIL   32768                   /* tables are this big; the limit is g_max_tasks */
#define STACK_SIZE  (32 * 1024)             /* measured peak ~10 KB (/proc/sys/kernel/hyena_stack_peak); Linux: 16 KB */
/* Like Linux's threads-max: kernel stacks may use at most 1/8 of RAM. */
int g_max_tasks = 1024;
static void limits_init(void) {
    static int done; if (done) return; done = 1;
    extern uint64_t pmm_total_count(void);
    uint64_t n = pmm_total_count() * 4096 / (8 * (uint64_t)STACK_SIZE);
    if (n < 256) n = 256;
    if (n > TASK_CEIL) n = TASK_CEIL;
    g_max_tasks = (int)n;
}

enum { T_DEAD = 0, T_RUNNABLE = 1, T_SLEEPING = 2, T_NEW = 3 };   /* T_NEW: set up, not yet started */

typedef struct {
    uint64_t sp;
    int      state;
    uint64_t wake_tick;
    const char *name;
    void    *thread;        /* user thread (NULL = kernel task)               */
    void    *mm_override;   /* address space temporarily used (ELF loading)  */
    int      waiting;       /* sleeping in task_wait_event (woken by events) */
} task_t;

extern void  mm_activate(void *mm);
extern void  mm_destroy(void *mm);
extern void *thread_mm(void *thread);
static void *g_active_mm;               /* address space currently in TTBR0 */
#define MAX_ZOMBIES 512
static void *g_zombie_mm[MAX_ZOMBIES];  /* freed by sched_reap() in task context */
static int   g_nzombies;

static task_t  tasks[TASK_CEIL];
static uint8_t *stacks[TASK_CEIL];             /* kernel stacks, allocated with their slot */
extern void *pmm_alloc_frames(uint32_t n);
static int ntasks  = 1;          /* slot 0 = idle */
static int current = 0;
static volatile int g_started = 0;   /* no switching until arm64_sched_start() */
extern volatile uint64_t g_ticks;

/* Frame layout (must match SAVE_FRAME/RESTORE_FRAME in vectors.S):
 * slots 0..30 = x0..x30, 31 = SP_EL0, 32 = ELR_EL1, 33 = SPSR_EL1, 34..97 = q0-q31,
 * 98/99 = fpsr/fpcr, 100 = TPIDR_EL0 (user thread pointer). */
#define FRAME_SLOTS 102     /* 816 bytes, see SAVE_FRAME in vectors.S */
#define SPSR_EL1H   0x5ULL      /* EL1h, DAIF clear → IRQs enabled */

static void idle_main(void) { for (;;) __asm__ volatile("wfi"); }
void task_yield(void);

static void *effective_mm(int i) {
    if (tasks[i].mm_override) return tasks[i].mm_override;
    return tasks[i].thread ? thread_mm(tasks[i].thread) : 0;
}
static void switch_mm_to(int i) {
    void *m = effective_mm(i);
    if (m != g_active_mm) { g_active_mm = m; mm_activate(m); }
}

#define STACK_FILL 0x5Au                  /* untouched stack bytes: depth measurement */
static int ensure_stack(int i) {
    if (!stacks[i]) {
        stacks[i] = pmm_alloc_frames(STACK_SIZE / 4096);   /* kept for reuse */
        if (stacks[i]) for (uint64_t k = 0; k < STACK_SIZE; k++) stacks[i][k] = STACK_FILL;
    }
    return stacks[i] != 0;
}
/* The deepest any kernel stack has been (bytes): the first byte from the
 * bottom that is no longer the fill pattern.  /proc/sys/kernel/hyena_stack_peak */
uint64_t sched_stack_peak(void) {
    uint64_t peak = 0;
    for (int i = 0; i < ntasks; i++) {
        if (!stacks[i]) continue;
        uint64_t k = 0; while (k < STACK_SIZE && stacks[i][k] == STACK_FILL) k++;
        if (STACK_SIZE - k > peak) peak = STACK_SIZE - k;
    }
    return peak;
}
static int alloc_slot(void) {
    for (int i = 1; i < ntasks; i++) if (tasks[i].state == T_DEAD) return ensure_stack(i) ? i : -1;
    limits_init();
    if (ntasks < g_max_tasks && ensure_stack(ntasks)) return ntasks++;
    return -1;
}

static void build_frame(int i, uint64_t entry, uint64_t spsr, uint64_t user_sp) {
    uint64_t *top = (uint64_t *)(stacks[i] + STACK_SIZE);
    uint64_t *f   = top - FRAME_SLOTS;
    for (int k = 0; k < FRAME_SLOTS; k++) f[k] = 0;
    f[31] = user_sp;
    f[32] = entry;
    f[33] = spsr;
    tasks[i].sp = (uint64_t)(uintptr_t)f;
    tasks[i].wake_tick = 0;
    tasks[i].mm_override = 0;
}

int task_create_named(void (*entry)(void), const char *name) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    int i = alloc_slot();
    if (i >= 0) {
        build_frame(i, (uint64_t)(uintptr_t)entry, SPSR_EL1H, 0);
        tasks[i].name = name;
        tasks[i].thread = 0;
        tasks[i].state = T_RUNNABLE;
    }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    return i;
}
int task_create(void (*entry)(void)) { return task_create_named(entry, "kthread"); }

/* A task that starts at EL0 (userspace): entry point + user stack.  The
 * initial frame lives on the task's KERNEL stack (where its exception frames
 * will also go), with SPSR = EL0t and SP_EL0 = user stack. */
int task_create_el0(uint64_t entry, uint64_t user_sp, void *thread) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    int i = alloc_slot();
    if (i >= 0) {
        build_frame(i, entry, 0 /* EL0t, IRQs on */, user_sp);
        tasks[i].name = "user";
        tasks[i].thread = thread;
        tasks[i].state = T_RUNNABLE;
    }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    return i;
}

/* fork()/clone(): the child resumes from a copy of the parent's syscall frame
 * with x0 = 0 (its return value).  *child_frame lets the caller adjust it
 * (thread stack, TLS) before the task first runs. */
/* A copy of `frame` as a new task, created stopped (T_NEW) so the caller can
 * finish its frame (stack, TLS) and thread state before task_start(): a
 * child that ran first would start on its parent's stack. */
int task_create_from_frame(const uint64_t *frame, void *thread, uint64_t **child_frame) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    int i = alloc_slot();
    if (i >= 0) {
        uint64_t *top = (uint64_t *)(stacks[i] + STACK_SIZE);
        uint64_t *f = top - FRAME_SLOTS;
        for (int k = 0; k < FRAME_SLOTS; k++) f[k] = frame[k];
        f[0] = 0;
        tasks[i].sp = (uint64_t)(uintptr_t)f;
        tasks[i].wake_tick = 0; tasks[i].mm_override = 0;
        tasks[i].name = "user"; tasks[i].thread = thread;
        if (child_frame) *child_frame = f;
        tasks[i].state = T_NEW;
    }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    return i;
}

void  task_start(int id) { if (id > 0 && id < ntasks && tasks[id].state == T_NEW) tasks[id].state = T_RUNNABLE; }
/* The user registers a task was interrupted with (for /proc/<pid>/syscall). */
int task_user_regs(int id, uint64_t *pc, uint64_t *sp) {
    if (id <= 0 || id >= ntasks || !stacks[id] || tasks[id].state == T_DEAD) return 0;
    uint64_t *f = (uint64_t *)(stacks[id] + STACK_SIZE) - FRAME_SLOTS;
    if ((f[33] & 0xF) != 0) return 0;                 /* not entered from EL0 */
    *pc = f[32]; *sp = f[31];
    return 1;
}
int   task_current(void) { return current; }
void *task_thread(void)  { return tasks[current].thread; }
void *task_mm(void)      { return effective_mm(current); }

/* Temporarily runs the CURRENT task on another address space (ELF loading);
 * NULL restores the process' own.  Survives preemption. */
void task_set_mm(void *mm) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    tasks[current].mm_override = mm;
    switch_mm_to(current);
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}
/* Re-reads the process' address space (after execve replaced it). */
void task_reload_mm(void) { task_set_mm(0); }

/* Number of live user processes. */
int sched_user_count(void) {
    int n = 0;
    for (int i = 1; i < ntasks; i++) if (tasks[i].state != T_DEAD && tasks[i].thread) n++;
    return n;
}

/* Queues an address space for destruction once it is no longer active. */
void sched_defer_mm_free(void *mm) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    if (mm && g_nzombies < MAX_ZOMBIES) g_zombie_mm[g_nzombies++] = mm;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}

/* Terminates the current task; `mm` (if any) is destroyed later by
 * sched_reap(), since it is still the active TTBR0 until the next switch. */
static void uart_warn_zombies(void) {
    const char *m = "sched: zombie address-space queue full, leaking one\n";
    while (*m) klog_putc((uint8_t)*m++);
}
/* An exiting thread's task forgets it (its thread_t is freed next). */
void task_detach_thread(void) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    tasks[current].thread = 0;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}
void task_exit_current(void *mm) {
    __asm__ volatile("msr daifset, #3" ::: "memory");
    if (mm && g_nzombies < MAX_ZOMBIES) g_zombie_mm[g_nzombies++] = mm;
    else if (mm) uart_warn_zombies();                     /* never expected: reap keeps up */
    tasks[current].state = T_DEAD;
    tasks[current].thread = 0; tasks[current].mm_override = 0;
    __asm__ volatile("msr daifclr, #3" ::: "memory");
    task_yield();
    for (;;) __asm__ volatile("wfi");
}

/* Frees the address spaces of exited processes.  Called from task context
 * (compositor, netd, fork, wait4) — never for the address space in TTBR0. */
void sched_reap(void) {
    for (;;) {
        uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
        void *m = 0;
        for (int k = 0; k < g_nzombies; k++)
            if (g_zombie_mm[k] != g_active_mm) { m = g_zombie_mm[k]; g_zombie_mm[k] = g_zombie_mm[--g_nzombies]; break; }
        __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
        if (!m) return;
        mm_destroy(m);
    }
}
int task_alive(int id) { return id > 0 && id < ntasks && tasks[id].state != T_DEAD; }

/* Voluntary reschedule: `svc #1` from EL1 is routed by arm64_sync_handler to
 * schedule(), exactly like a timer tick but immediately. */
void task_yield(void) { if (g_started) __asm__ volatile("svc #1" ::: "memory"); }

void task_sleep_ticks(uint64_t n) {
    if (!g_started) { uint64_t until = g_ticks + (n ? n : 1); while (g_ticks < until) __asm__ volatile("wfi"); return; }
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    tasks[current].wake_tick = g_ticks + (n ? n : 1);
    tasks[current].waiting = 0;                  /* a plain sleep is not woken early */
    tasks[current].state = T_SLEEPING;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    task_yield();
}

/* Sleeps until task_wake_events() is called (data arrived on a pipe, socket,
 * eventfd, tty…) or `max_ticks` elapse, whichever comes first.  Waiters
 * re-check their condition when they wake, so a broadcast wake-up is enough. */
void task_wait_event(uint64_t max_ticks) {
    if (!g_started) { task_sleep_ticks(max_ticks); return; }
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    tasks[current].wake_tick = g_ticks + (max_ticks ? max_ticks : 1);
    tasks[current].waiting = 1;
    tasks[current].state = T_SLEEPING;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    task_yield();
    tasks[current].waiting = 0;
}
/* Targeted waits (futexes): the task sleeps until task_wake(id), a signal
 * (task_wake_all) or `deadline` (0 = none) — generic events do not wake it,
 * so a hundred idle threads cost nothing when a pipe or a socket wakes.
 * `*flag` is checked with interrupts masked: a wake-up that set it just
 * before cannot be lost. */
void task_wait_private(volatile int *flag, uint64_t deadline) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    if (*flag || !g_started) { __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory"); if (!g_started && !*flag) task_sleep_ticks(1); return; }
    tasks[current].wake_tick = deadline ? deadline : ~0ull >> 1;
    tasks[current].waiting = 2;
    tasks[current].state = T_SLEEPING;
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    task_yield();
    tasks[current].waiting = 0;
}
void task_wake(int id) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    if (id > 0 && id < ntasks && tasks[id].state == T_SLEEPING && tasks[id].waiting) { tasks[id].state = T_RUNNABLE; tasks[id].waiting = 0; }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}
/* Signals: every waiter, targeted ones included, re-checks what it waits for. */
void task_wake_all(void) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    for (int i = 1; i < ntasks; i++)
        if (tasks[i].state == T_SLEEPING && tasks[i].waiting) { tasks[i].state = T_RUNNABLE; tasks[i].waiting = 0; }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}
/* Generic events (pipes, sockets, ttys...): wakes the task_wait_event waiters. */
void task_wake_events(void) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    for (int i = 1; i < ntasks; i++)
        if (tasks[i].state == T_SLEEPING && tasks[i].waiting == 1) { tasks[i].state = T_RUNNABLE; tasks[i].waiting = 0; }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}

/* Terminates the current task; the scheduler never picks it again. */
void task_exit(void) {
    __asm__ volatile("msr daifset, #3" ::: "memory");
    tasks[current].state = T_DEAD;
    __asm__ volatile("msr daifclr, #3" ::: "memory");
    task_yield();
    for (;;) __asm__ volatile("wfi");
}

/* Sanity check: an exception frame must lie inside some task's kernel stack. */
static int sp_in(int i, uint64_t sp) {
    if (i < 0 || i >= TASK_CEIL || !stacks[i]) return 0;
    uint64_t lo = (uint64_t)(uintptr_t)stacks[i], hi = lo + STACK_SIZE;
    return sp >= lo && sp + FRAME_SLOTS * 8 <= hi;
}
int sched_sp_ok(uint64_t sp) { return sp_in(current, sp); }
static void sp_panic(const char *what, int task, uint64_t sp) {
    extern void klog_panic(const char *, uint64_t, uint64_t);
    extern void klog_hex(const char *, uint64_t);
    if (sp >= 0x40000000ull && sp < 0xBFFFF000ull) {
        uint64_t *f = (uint64_t *)(uintptr_t)sp;
        klog_hex("frame ELR", f[32]); klog_hex("frame SPSR", f[33]); klog_hex("frame SP_EL0", f[31]);
        klog_hex("frame x30", f[30]); klog_hex("frame x29", f[29]);
    }
    uint64_t elr, spsr; __asm__ volatile("mrs %0, elr_el1; mrs %1, spsr_el1" : "=r"(elr), "=r"(spsr));
    klog_hex("ELR_EL1", elr); klog_hex("SPSR_EL1", spsr);
    klog_panic(what, (uint64_t)task, sp);
}

static volatile uint64_t g_idle_ticks;
uint64_t sched_idle_ticks(void) { return g_idle_ticks; }
/* Charges the tick that just ended to the idle task or to the interrupted
 * thread (user or system time, depending on the exception level). */
void sched_tick_account(int user) {
    extern void thread_account_tick(void *thread, int user);
    if (current == 0) g_idle_ticks++;
    else if (tasks[current].thread) thread_account_tick(tasks[current].thread, user);
}
/* 'R' if the task is running or runnable, 'S' if it sleeps. */
char task_run_state(int slot) {
    if (slot < 0 || slot >= ntasks) return 'S';
    return (slot == current || tasks[slot].state == T_RUNNABLE) ? 'R' : 'S';
}

/* Called from the timer IRQ and from task_yield (svc #1). */
uint64_t schedule(uint64_t sp) {
    if (!g_started) return sp;          /* still on the boot stack */
    if (!sched_sp_ok(sp)) sp_panic("schedule: bad saved sp", current, sp);
    tasks[current].sp = sp;
    uint64_t now = g_ticks;
    for (int i = 1; i < ntasks; i++)
        if (tasks[i].state == T_SLEEPING && now >= tasks[i].wake_tick)
            tasks[i].state = T_RUNNABLE;
    /* round-robin over slots 1..n-1, starting after the current task */
    int n = current;
    for (int k = 0; k < ntasks; k++) {
        n = n + 1 >= ntasks ? 1 : n + 1;
        if (n > 0 && n < ntasks && tasks[n].state == T_RUNNABLE) {
            if (!sp_in(n, tasks[n].sp)) sp_panic("schedule: bad next sp", n, tasks[n].sp);
            current = n;
            switch_mm_to(n);
            return tasks[n].sp;
        }
    }
    current = 0;                               /* nothing runnable → idle */
    switch_mm_to(0);
    return tasks[0].sp;
}

/* Starts multitasking by entering the idle task; the first tick picks real work. */
void arm64_sched_start(void) {
    extern void arm64_ctx_first(uint64_t sp);
    ensure_stack(0);
    build_frame(0, (uint64_t)(uintptr_t)idle_main, SPSR_EL1H, 0);
    tasks[0].name = "idle"; tasks[0].state = T_RUNNABLE;
    current = 0;
    g_started = 1;
    arm64_ctx_first(tasks[0].sp);
}
