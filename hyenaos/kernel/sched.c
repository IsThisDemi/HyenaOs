#include "../include/sched.h"
#include "../include/gdt.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include "../include/vmm.h"
#include "../include/io.h"
#include <stdint.h>
#include <stddef.h>

#define PIC1_CMD  0x20
#define PIC_EOI   0x20

volatile uint32_t timer_ticks = 0;

static task_t  tasks[MAX_TASKS];
static task_t *current_task = NULL;

/* Il path syscall Linux usa un kernel stack PER-TASK (non uno globale), così
 * un thread che blocca/viene preempto non corrompe lo stack di un altro. */
extern uint64_t linux_syscall_kstack_top;
static void set_kstacks(void) {
    tss_set_rsp0(current_task->kernel_rsp);
    linux_syscall_kstack_top = current_task->kernel_rsp;
    /* Ripristina anche il TLS (fs_base): i path task_exit/kill switchano task
     * senza passare dal load di fs_base in irq0_schedule → senza questo, dopo
     * l'exit di un thread il task successivo girerebbe col fs_base sbagliato. */
    if (current_task->linux_compat)
        wrmsr(0xC0000100u, current_task->fs_base);
}

/* Round-robin: return next READY/RUNNING task */
static task_t *sched_next(void) {
    task_t *t = current_task->next;
    for (int i = 0; i < MAX_TASKS; i++, t = t->next)
        if (t->state == TASK_READY || t->state == TASK_RUNNING)
            return t;
    return current_task;    /* fallback: keep running */
}

/* ── sched_init ───────────────────────────────────────────────────────────
 * Il contesto corrente (kmain) diventa task 0 (idle).                   */
void sched_init(void) {
    /* Read the current CR3 — this is the boot page table, shared by all
     * ring-0 (kernel) tasks.                                              */
    uint64_t boot_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(boot_cr3));

    tasks[0].id         = 0;
    tasks[0].state      = TASK_RUNNING;
    tasks[0].rsp        = 0;
    tasks[0].kernel_rsp = 0;
    tasks[0].cr3        = boot_cr3;
    tasks[0].is_user    = 0;
    tasks[0].cwd[0]     = '/'; tasks[0].cwd[1]='m'; tasks[0].cwd[2]='n';
    tasks[0].cwd[3]     = 't'; tasks[0].cwd[4]='\0';
    tasks[0].next       = &tasks[0];
    current_task        = &tasks[0];
}

/* ── task_create ──────────────────────────────────────────────────────────
 * Ring-0 task.
 *
 * Stack layout (kernel stack, indirizzi crescenti verso alto):
 *   [SS=0x10]        ← 64-bit iretq sempre 5 entry
 *   [RSP=stack_top]
 *   [RFLAGS=0x202]
 *   [CS=0x08]
 *   [RIP=fn]
 *   [rax..r15 = 0]   ← PUSHALL frame (15 entry)
 *   task.rsp punta qui
 */
uint32_t task_create(void (*fn)(void)) {
    int slot = -1;
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_UNUSED) { slot = i; break; }
    if (slot < 0) return 0;

    uint64_t *stack = (uint64_t *)pmm_alloc_frame();
    if (!stack) return 0;

    uint64_t *stack_top = stack + TASK_STACK_SIZE / sizeof(uint64_t);
    uint64_t *sp = stack_top;

    *--sp = 0x10;               /* SS: kernel data selector */
    *--sp = (uint64_t)stack_top;/* RSP */
    *--sp = 0x202;              /* RFLAGS: IF=1 */
    *--sp = 0x08;               /* CS: kernel code selector */
    *--sp = (uint64_t)fn;       /* RIP */
    for (int i = 0; i < 15; i++) *--sp = 0;  /* PUSHALL frame */

    tasks[slot].id           = (uint32_t)slot;
    tasks[slot].state        = TASK_READY;
    tasks[slot].kill_pending = 0;
    tasks[slot].rsp          = (uint64_t)sp;
    tasks[slot].kernel_rsp   = (uint64_t)stack_top;
    tasks[slot].cr3          = tasks[0].cr3;   /* kernel tasks share boot PML4 */
    tasks[slot].is_user      = 0;
    tasks[slot].uid          = current_task->uid;   /* eredita le credenziali */
    tasks[slot].gid          = current_task->gid;
    tasks[slot].cwd[0]='/'; tasks[slot].cwd[1]='m'; tasks[slot].cwd[2]='n';
    tasks[slot].cwd[3]='t'; tasks[slot].cwd[4]='\0';
    tasks[slot].next         = current_task->next;
    current_task->next       = &tasks[slot];
    return (uint32_t)slot;
}

/* ── task_create_user ─────────────────────────────────────────────────────
 * Ring-3 task.  Alloca due stack:
 *   - kernel stack: usato dall'handler interrupt/syscall durante ring switch
 *   - user stack:   usato dal codice ring-3
 *
 * Sul kernel stack costruiamo un finto iretq frame ring-3:
 *   [SS=0x23]         (user data,  RPL=3)
 *   [RSP=ustack_top]  (user stack)
 *   [RFLAGS=0x202]
 *   [CS=0x1B]         (user code,  RPL=3)
 *   [RIP=fn]
 *   [15 × 0]          (PUSHALL frame)
 *   task.rsp punta qui
 *
 * TSS.RSP0 viene settato a kernel_stack_top prima che il task parta,
 * così ogni ring-3 → ring-0 (timer preemption, int 0x80) usa il kernel
 * stack corretto.
 */
void task_create_user(void (*fn)(void)) {
    int slot = -1;
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_UNUSED) { slot = i; break; }
    if (slot < 0) return;

    uint64_t *kstack = (uint64_t *)pmm_alloc_frame();
    uint64_t *ustack = (uint64_t *)pmm_alloc_frame();
    if (!kstack || !ustack) return;

    uint64_t *kstack_top = kstack + TASK_STACK_SIZE / sizeof(uint64_t);

    /* Create a per-process page table.  The user stack is mapped at the
     * fixed virtual address VMM_USER_STACK_BASE (0x400000).              */
    uint64_t *pml4 = vmm_create_user_space(v2p(ustack));
    if (!pml4) return;

    uint64_t *sp = kstack_top;

    *--sp = GDT_SEL_USER_DATA;          /* SS  = 0x23 (user data, RPL=3)  */
    *--sp = VMM_USER_STACK_TOP;         /* RSP = virtual top of user stack */
    *--sp = 0x202;                      /* RFLAGS: IF=1                    */
    *--sp = GDT_SEL_USER_CODE;          /* CS  = 0x1B (user code, RPL=3)  */
    *--sp = (uint64_t)fn;               /* RIP: entry point                */
    for (int i = 0; i < 15; i++) *--sp = 0;  /* PUSHALL frame */

    tasks[slot].id           = (uint32_t)slot;
    tasks[slot].state        = TASK_READY;
    tasks[slot].kill_pending = 0;
    tasks[slot].rsp          = (uint64_t)sp;
    tasks[slot].kernel_rsp   = (uint64_t)kstack_top;
    tasks[slot].cr3          = v2p(pml4);  /* per-process PML4 */
    tasks[slot].is_user      = 1;
    tasks[slot].uid          = current_task->uid;   /* eredita le credenziali */
    tasks[slot].gid          = current_task->gid;
    {   /* inherit CWD from parent */
        const char *pcwd = current_task->cwd;
        int ci = 0;
        while (ci < 127 && pcwd[ci]) { tasks[slot].cwd[ci] = pcwd[ci]; ci++; }
        tasks[slot].cwd[ci] = '\0';
    }
    tasks[slot].next         = current_task->next;
    current_task->next       = &tasks[slot];
}

/* ── task_create_user_elf ─────────────────────────────────────────────────
 * Ring-3 task created from an ELF image already loaded by elf_load().
 * The caller supplies:
 *   entry       — virtual entry point (ELF e_entry)
 *   pml4        — per-process PML4 with kernel map + ELF segments + stack
 *   initial_rsp — virtual RSP to set (just below argv[] in the stack)
 *   argc_val    — value to place in rdi (argc)
 *   argv_virt   — virtual address of argv[] array, placed in rsi
 *
 * Allocates only the kernel stack here; user stack is already mapped in
 * pml4 at VMM_USER_STACK_BASE by elf_load().                             */
int32_t task_create_user_elf(uint64_t entry, uint64_t *pml4,
                             uint64_t initial_rsp,
                             uint64_t argc_val, uint64_t argv_virt,
                             uint64_t heap_brk,
                             const char *pipe_out, const char *pipe_in) {
    int slot = -1;
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_UNUSED) { slot = i; break; }
    if (slot < 0) return -1;

    uint64_t *kstack = (uint64_t *)pmm_alloc_frame();
    if (!kstack) return -1;

    uint64_t *kstack_top = kstack + TASK_STACK_SIZE / sizeof(uint64_t);
    uint64_t *sp = kstack_top;

    *--sp = GDT_SEL_USER_DATA;   /* SS  = 0x23 (user data, RPL=3)  */
    *--sp = initial_rsp;         /* RSP = initial user stack pointer */
    *--sp = 0x3202;              /* RFLAGS: IF=1, IOPL=3 (allows outb from ring-3 stubs) */
    *--sp = GDT_SEL_USER_CODE;   /* CS  = 0x1B (user code, RPL=3)  */
    *--sp = entry;               /* RIP: ELF entry point            */
    for (int i = 0; i < 15; i++) *--sp = 0;  /* PUSHALL frame      */

    /* PUSHALL pop order: r15,r14,r13,r12,r11,r10,r9,r8,rbp,rdi,rsi,rdx,rcx,rbx,rax
     * → sp[9]=rdi, sp[10]=rsi                                       */
    sp[9]  = argc_val;   /* rdi: argc  */
    sp[10] = argv_virt;  /* rsi: argv  */

    /* Copy pipe filenames (≤31 chars + NUL) */
    {
        int i = 0;
        if (pipe_out) { for (; i < 31 && pipe_out[i]; i++) tasks[slot].pipe_out[i] = pipe_out[i]; }
        tasks[slot].pipe_out[i] = '\0';
    }
    {
        int i = 0;
        if (pipe_in)  { for (; i < 31 && pipe_in[i];  i++) tasks[slot].pipe_in[i]  = pipe_in[i]; }
        tasks[slot].pipe_in[i] = '\0';
    }
    tasks[slot].pipe_in_pos  = 0;
    tasks[slot].id           = (uint32_t)slot;
    tasks[slot].state        = TASK_READY;
    tasks[slot].kill_pending = 0;
    tasks[slot].rsp          = (uint64_t)sp;
    tasks[slot].kernel_rsp   = (uint64_t)kstack_top;
    tasks[slot].cr3          = v2p(pml4);
    tasks[slot].heap_brk     = heap_brk;
    tasks[slot].is_user      = 1;
    tasks[slot].uid          = current_task->uid;   /* eredita le credenziali */
    tasks[slot].gid          = current_task->gid;
    {   /* inherit CWD from parent task */
        const char *pcwd = current_task->cwd;
        int ci = 0;
        while (ci < 127 && pcwd[ci]) { tasks[slot].cwd[ci] = pcwd[ci]; ci++; }
        tasks[slot].cwd[ci] = '\0';
    }
    tasks[slot].next         = current_task->next;
    current_task->next       = &tasks[slot];
    return (int32_t)slot;
}

/* ── task_create_fork_child ───────────────────────────────────────────────
 * Create a child task that is a copy of the current ring-3 task.
 * The child's kernel stack is set up so that when the scheduler switches
 * to it, POPALL restores all registers (rax=0 → fork returns 0 to child)
 * and iretq jumps to user_rip with user_rsp.                              */
int32_t task_create_fork_child(uint64_t user_rip, uint64_t user_rflags,
                               uint64_t user_rsp, uint64_t *pml4,
                               const uint64_t *regs) {
    int slot = -1;
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_UNUSED) { slot = i; break; }
    if (slot < 0) return -1;

    uint64_t *kstack = (uint64_t *)pmm_alloc_frame();
    if (!kstack) return -1;

    uint64_t *kstack_top = kstack + TASK_STACK_SIZE / sizeof(uint64_t);
    uint64_t *sp = kstack_top;

    /* Build iret frame (ring-3 return) */
    *--sp = GDT_SEL_USER_DATA;   /* SS                             */
    *--sp = user_rsp;            /* RSP (user)                     */
    *--sp = user_rflags;         /* RFLAGS                         */
    *--sp = GDT_SEL_USER_CODE;   /* CS                             */
    *--sp = user_rip;            /* RIP: resume after int 0x80     */

    /* PUSHALL frame.  Con `regs` (fork ABI Linux) il figlio eredita TUTTI i
     * registri del padre (obbligatorio: SYSCALL preserva tutto tranne rax);
     * senza (fork nativo) restano a zero.  In entrambi i casi rax=0 → il figlio
     * vede fork()==0.  Ordine push: rax (alto) … r15 (basso); regs[] è in
     * ordine POPALL (0=r15 … 14=rax), quindi push i → regs[14 - i].          */
    for (int i = 0; i < 15; i++) {
        uint64_t val = (regs && i != 0) ? regs[14 - i] : 0;
        *--sp = val;
    }

    tasks[slot].id           = (uint32_t)slot;
    tasks[slot].state        = TASK_READY;
    tasks[slot].kill_pending = 0;
    tasks[slot].exit_code    = 0;
    tasks[slot].rsp          = (uint64_t)sp;
    tasks[slot].kernel_rsp   = (uint64_t)kstack_top;
    tasks[slot].cr3          = v2p(pml4);
    tasks[slot].heap_brk     = current_task->heap_brk;
    tasks[slot].is_user      = 1;
    tasks[slot].uid          = current_task->uid;   /* eredita le credenziali */
    tasks[slot].gid          = current_task->gid;
    tasks[slot].fs_base      = current_task->fs_base; /* eredita il TLS (musl fork) */
    tasks[slot].linux_compat = current_task->linux_compat;
    tasks[slot].parent_id    = current_task->id;      /* per wait4(-1)              */
    tasks[slot].pipe_in_pos  = 0;
    tasks[slot].pipe_out[0]  = '\0';
    tasks[slot].pipe_in[0]   = '\0';
    {
        const char *pcwd = current_task->cwd;
        int ci = 0;
        while (ci < 127 && pcwd[ci]) { tasks[slot].cwd[ci] = pcwd[ci]; ci++; }
        tasks[slot].cwd[ci] = '\0';
    }
    tasks[slot].next       = current_task->next;
    current_task->next     = &tasks[slot];
    return (int32_t)slot;
}

/* ── task_create_thread ────────────────────────────────────────────────────
 * Come task_create_fork_child ma CONDIVIDE lo spazio di indirizzamento (cr3):
 * è un thread, non un processo.  Usa uno stack utente e un TLS (fs_base)
 * propri.  Il figlio riprende a user_rip con rax=0 (il trampolino musl chiama
 * la funzione del thread sul nuovo stack).                                    */
int32_t task_create_thread(uint64_t user_rip, uint64_t user_rflags,
                           uint64_t user_rsp, uint64_t shared_cr3,
                           const uint64_t *regs, uint64_t fs_base,
                           uint64_t ctid_ptr) {
    int slot = -1;
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].state == TASK_UNUSED) { slot = i; break; }
    if (slot < 0) return -1;

    uint64_t *kstack = (uint64_t *)pmm_alloc_frame();
    if (!kstack) return -1;
    uint64_t *kstack_top = kstack + TASK_STACK_SIZE / sizeof(uint64_t);
    uint64_t *sp = kstack_top;

    *--sp = GDT_SEL_USER_DATA;   /* SS                             */
    *--sp = user_rsp;            /* RSP = stack del thread          */
    *--sp = user_rflags;         /* RFLAGS                          */
    *--sp = GDT_SEL_USER_CODE;   /* CS                             */
    *--sp = user_rip;            /* RIP: ripresa dopo il syscall     */
    for (int i = 0; i < 15; i++) {
        uint64_t val = (regs && i != 0) ? regs[14 - i] : 0;   /* rax(i=0)=0 */
        *--sp = val;
    }

    tasks[slot].id           = (uint32_t)slot;
    tasks[slot].state        = TASK_READY;
    tasks[slot].kill_pending = 0;
    tasks[slot].exit_code    = 0;
    tasks[slot].rsp          = (uint64_t)sp;
    tasks[slot].kernel_rsp   = (uint64_t)kstack_top;
    tasks[slot].cr3          = shared_cr3;          /* CONDIVISO col padre     */
    tasks[slot].heap_brk     = current_task->heap_brk;
    tasks[slot].is_user      = 1;
    tasks[slot].uid          = current_task->uid;
    tasks[slot].gid          = current_task->gid;
    tasks[slot].fs_base      = fs_base;
    tasks[slot].linux_compat = 1;
    tasks[slot].ctid_ptr     = ctid_ptr;
    tasks[slot].pipe_in_pos  = 0;
    tasks[slot].pipe_out[0]  = '\0';
    tasks[slot].pipe_in[0]   = '\0';
    {
        const char *pcwd = current_task->cwd; int ci = 0;
        while (ci < 127 && pcwd[ci]) { tasks[slot].cwd[ci] = pcwd[ci]; ci++; }
        tasks[slot].cwd[ci] = '\0';
    }
    tasks[slot].next       = current_task->next;
    current_task->next     = &tasks[slot];
    return (int32_t)slot;
}

/* ── task_update_exec ─────────────────────────────────────────────────────
 * Called from SYS_EXEC to update the current task's address space and heap
 * break after loading a new ELF into a fresh PML4.                        */
void task_update_exec(uint64_t new_cr3, uint64_t new_heap_brk) {
    current_task->cr3      = new_cr3;
    current_task->heap_brk = new_heap_brk;
    /* execve rimpiazza l'immagine: azzera lo stato ereditato (TLS, mmap) che
     * apparteneva al vecchio address space, altrimenti un figlio forkato che
     * fa execve conserva fs_base/mmap del padre → deref di memoria non valida. */
    current_task->fs_base    = 0;
    current_task->mmap_count = 0;
    __asm__ volatile("wrmsr" :: "c"(0xC0000100u), "a"(0u), "d"(0u));  /* FS_BASE=0 */
}

uint64_t    task_get_heap_brk(void)            { return current_task->heap_brk; }
void        task_advance_heap_brk(uint64_t n)  { current_task->heap_brk += n; }
uint64_t    task_get_cr3(void)                 { return current_task->cr3; }
void        task_set_linux_compat(int32_t id) {
    if (id < 0) {
        if (current_task) current_task->linux_compat = 1;
        return;
    }
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].state != TASK_UNUSED && (int32_t)tasks[i].id == id)
            { tasks[i].linux_compat = 1; return; }
}
const char *task_get_pipe_out(void)            { return current_task->pipe_out; }
const char *task_get_pipe_in(void)             { return current_task->pipe_in; }
uint64_t    task_get_pipe_in_pos(void)         { return current_task->pipe_in_pos; }
void        task_advance_pipe_in_pos(uint64_t n) { current_task->pipe_in_pos += n; }
const char *task_getcwd(void)                  { return current_task->cwd; }
void        task_setcwd(const char *path) {
    int i = 0;
    while (i < 127 && path[i]) { current_task->cwd[i] = path[i]; i++; }
    current_task->cwd[i] = '\0';
}

/* ── task_wait ────────────────────────────────────────────────────────────
 * Block (hlt-loop) until the task with the given id exits (TASK_UNUSED).
 * The timer interrupt keeps preempting us so the target task can run.    */
void task_set_fs_base(uint64_t base) { current_task->fs_base = base; }
uint32_t task_getuid(void) { return current_task->uid; }
uint32_t task_getgid(void) { return current_task->gid; }
void task_setugid(uint32_t uid, uint32_t gid) {
    current_task->uid = uid; current_task->gid = gid;
}

uint32_t task_current_id(void) {
    return current_task ? current_task->id : 0;
}

/* ── Segnali (supporto minimo) ─────────────────────────────────────────────── */
uint64_t task_cr3_of(uint32_t id) {
    if (id >= MAX_TASKS || tasks[id].state == TASK_UNUSED) return 0;
    return tasks[id].cr3;
}
void task_raise_signal(uint32_t id, int signo) {
    if (id >= MAX_TASKS || signo <= 0 || signo >= 64) return;
    tasks[id].sig_pending |= (1ULL << signo);
}
uint64_t task_get_sigpending(void) {
    return current_task ? current_task->sig_pending : 0;
}
void task_clear_sigpending(int signo) {
    if (current_task && signo > 0 && signo < 64)
        current_task->sig_pending &= ~(1ULL << signo);
}

/* ── sched_reap ────────────────────────────────────────────────────────────
 * Libera le risorse dei task ZOMBIE (usciti/uccisi).  Chiamato dall'idle loop
 * (task 0 / init): non si possono liberare kstack/pml4 di un task mentre ci
 * gira sopra, quindi il reap è differito qui.  Non tocca current_task.        */
void sched_reap(void) {
    for (int i = 1; i < MAX_TASKS; i++) {
        if (tasks[i].state != TASK_ZOMBIE || &tasks[i] == current_task) continue;
        /* Non liberare uno zombie se il padre è ancora vivo: deve poterlo
         * attendere con wait4 (semantica zombie Unix).  parent_id=0 → orfano
         * (o già reaped) → liberabile. */
        if (tasks[i].parent_id != 0) {
            int parent_alive = 0;
            for (int j = 1; j < MAX_TASKS; j++)
                if (tasks[j].id == tasks[i].parent_id &&
                    (tasks[j].state == TASK_READY || tasks[j].state == TASK_RUNNING))
                    { parent_alive = 1; break; }
            if (parent_alive) continue;      /* tienilo zombie per il wait del padre */
        }
        /* Spazio utente: libera solo se il task ha una PML4 propria (i task
         * kernel condividono la boot PML4 di tasks[0], da NON liberare) E se
         * nessun altro task attivo condivide lo stesso cr3 (un thread condivide
         * l'address space del processo → non va liberato finché vivono i pari). */
        int shared = 0;
        for (int j = 1; j < MAX_TASKS; j++)
            if (j != i && tasks[j].state != TASK_UNUSED && tasks[j].cr3 == tasks[i].cr3)
                { shared = 1; break; }
        if (tasks[i].is_user && tasks[i].cr3 && tasks[i].cr3 != tasks[0].cr3 && !shared) {
            /* (i fd sono già rilasciati a task_exit, così le pipe ricevono EOF
             * anche mentre lo zombie attende di essere reaped dal padre) */
            vmm_free_pml4((uint64_t *)p2v(tasks[i].cr3));
        }
        /* Kernel stack (1 frame): base = kernel_rsp - TASK_STACK_SIZE. */
        if (tasks[i].kernel_rsp)
            pmm_free_frame((void *)(tasks[i].kernel_rsp - TASK_STACK_SIZE));
        tasks[i].cr3 = 0; tasks[i].kernel_rsp = 0;
        tasks[i].state = TASK_UNUSED;   /* slot riutilizzabile */
    }
}

int sched_alive(uint32_t id) {
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].id == id &&
            (tasks[i].state == TASK_READY || tasks[i].state == TASK_RUNNING))
            return 1;
    return 0;
}

uint32_t task_wait(uint32_t id) {
    for (;;) {
        int alive = 0;
        for (int i = 1; i < MAX_TASKS; i++)
            if (tasks[i].id == id &&
                (tasks[i].state == TASK_READY || tasks[i].state == TASK_RUNNING))
                { alive = 1; break; }
        if (!alive) {
            /* task gone — retrieve its exit code and mark it reaped */
            for (int i = 1; i < MAX_TASKS; i++)
                if (tasks[i].id == id) { tasks[i].parent_id = 0; return tasks[i].exit_code; }
            return 0;
        }
        __asm__ volatile("sti; hlt");
    }
}

/* wait4(-1): attende che un figlio QUALSIASI esca; ritorna il suo id (o -1 se
 * il chiamante non ha figli).  Il figlio zombie resta finché il padre lo
 * "reap" qui (sched_reap non lo libera se il padre è vivo) → niente race in
 * cui il figlio sparisce prima che il padre lo attenda.                       */
int32_t task_wait_any(uint32_t *exit_code) {
    for (;;) {
        int child_alive = 0, zombie = -1;
        for (int i = 1; i < MAX_TASKS; i++) {
            if (tasks[i].parent_id != current_task->id) continue;
            if (tasks[i].state == TASK_READY || tasks[i].state == TASK_RUNNING) child_alive = 1;
            else if (tasks[i].state == TASK_ZOMBIE) zombie = i;
        }
        if (zombie >= 0) {
            if (exit_code) *exit_code = tasks[zombie].exit_code;
            int32_t id = (int32_t)tasks[zombie].id;
            tasks[zombie].parent_id = 0;      /* reaped → sched_reap può liberarlo */
            return id;
        }
        if (!child_alive) return -1;          /* ECHILD: nessun figlio            */
        __asm__ volatile("sti; hlt");
    }
}

/* ── Coda di attesa: blocco/risveglio senza polling ─────────────────────────
 * task_block mette il task corrente in TASK_BLOCKED su `key` e cede la CPU: lo
 * scheduler lo salta (non consuma tick a ricontrollare) finché task_wake(key)
 * lo rimette READY.  Su singola CPU il controllo-condizione + block nel
 * chiamante è atomico (interrupt mascherati fino a sti;hlt) → nessun wakeup
 * perso.  Usato da futex e pipe.                                              */
void task_block(uint64_t key) {
    current_task->block_key = key;
    current_task->state     = TASK_BLOCKED;
    __asm__ volatile("sti; hlt; cli");    /* preempt → resta BLOCKED finché svegliato */
    current_task->block_key = 0;
}

int task_wake(uint64_t key, int n) {
    int woken = 0;
    for (int i = 1; i < MAX_TASKS && woken < n; i++)
        if (tasks[i].state == TASK_BLOCKED && tasks[i].block_key == key) {
            tasks[i].state = TASK_READY;
            woken++;
        }
    return woken;
}

/* ── sched_foreach / sched_kill ──────────────────────────────────────────── */
void sched_foreach(sched_foreach_cb cb) {
    for (int i = 0; i < MAX_TASKS; i++)
        if (tasks[i].state != TASK_UNUSED)
            cb(tasks[i].id, tasks[i].state, tasks[i].is_user,
               &tasks[i] == current_task);
}

void sched_kill(uint32_t id) {
    if (id == 0) return;                        /* never kill idle            */
    __asm__ volatile("cli");
    for (int i = 1; i < MAX_TASKS; i++) {
        if (tasks[i].id == id &&
            tasks[i].state != TASK_UNUSED &&
            &tasks[i] != current_task) {        /* cannot kill self           */
            /* Splice out of ring before marking UNUSED (same reason as
             * task_exit: prevents self-loop on slot reuse).                 */
            task_t *prev = &tasks[i];
            while (prev->next != &tasks[i]) prev = prev->next;
            prev->next = tasks[i].next;
            tasks[i].exit_code = 130;   /* killed = 128 + SIGINT */
            tasks[i].state = TASK_ZOMBIE;
            break;
        }
    }
    __asm__ volatile("sti");
}

/* ── sched_kill_async ─────────────────────────────────────────────────────
 * Safe to call from any interrupt context (e.g. IRQ1 Ctrl+C).
 * If the target is not the running task, kills it immediately.
 * If it IS the running task, sets kill_pending; irq0_schedule will perform
 * the actual context switch on the next timer tick.                        */
void sched_kill_async(uint32_t id) {
    if (id == 0) return;
    for (int i = 1; i < MAX_TASKS; i++) {
        if (tasks[i].id == id && tasks[i].state != TASK_UNUSED) {
            if (&tasks[i] == current_task) {
                tasks[i].kill_pending = 1;      /* defer to next IRQ0        */
            } else {
                __asm__ volatile("cli");
                task_t *prev = &tasks[i];
                while (prev->next != &tasks[i]) prev = prev->next;
                prev->next = tasks[i].next;
                tasks[i].state = TASK_UNUSED;
                __asm__ volatile("sti");
            }
            break;
        }
    }
}

void task_set_exit_code(uint32_t code) {
    if (current_task) current_task->exit_code = code;
}

/* ── task_exit ────────────────────────────────────────────────────────────
 * Rimuove il task corrente dalla rotazione e forza uno yield.
 * Il task non verrà mai più schedulato.                                  */
void task_exit(void) {
    /* Thread con CLONE_CHILD_CLEARTID: azzera *ctid e sveglia chi fa join
     * (pthread_join fa FUTEX_WAIT finché *ctid == tid).  Lo spazio è ancora
     * mappato (cr3 del thread) quindi la scrittura utente è valida.          */
    if (current_task->ctid_ptr) {
        uint64_t ctid = current_task->ctid_ptr;
        *(volatile int *)ctid = 0;
        current_task->ctid_ptr = 0;
        task_wake(ctid, MAX_TASKS);   /* sveglia i futex_wait su ctid (__tl_lock/join) */
    }
    /* Reparenta i figli: alla morte del padre diventano orfani → i loro
     * zombie possono essere liberati da sched_reap (niente zombie eterni). */
    for (int i = 1; i < MAX_TASKS; i++)
        if (tasks[i].parent_id == current_task->id) tasks[i].parent_id = 0;
    /* Chiudi i fd del processo che esce (POSIX): così le pipe ricevono EOF
     * subito, anche se lo zombie resta in attesa del wait del padre.  Solo se
     * nessun altro task condivide il cr3 (i thread condividono i fd).         */
    {
        int shared = 0;
        for (int i = 1; i < MAX_TASKS; i++)
            if (&tasks[i] != current_task && tasks[i].state != TASK_UNUSED &&
                tasks[i].cr3 == current_task->cr3) { shared = 1; break; }
        if (!shared && current_task->linux_compat) {
            extern void lx_process_cleanup(uint64_t cr3);
            lx_process_cleanup(current_task->cr3);
        }
    }
    /* Disable interrupts for the entire context switch: the timer must not
     * fire between marking the task UNUSED and loading the next task's RSP,
     * otherwise irq0_schedule would overwrite TASK_UNUSED with TASK_READY
     * and corrupt the scheduler.  The iretq below restores the next task's
     * RFLAGS (IF=1), so interrupts are automatically re-enabled.          */
    __asm__ volatile("cli");

    /* Splice current_task out of the circular ring.  Without this, the slot
     * would be reused while still linked to itself, causing sched_next() to
     * loop forever and fall back to the dead task → GPF.
     * After removal, current_task->next still points into the live ring and
     * serves as sched_next()'s starting point.                             */
    {
        task_t *prev = current_task;
        while (prev->next != current_task) prev = prev->next;
        prev->next = current_task->next;   /* unlink */
    }

    current_task->state = TASK_ZOMBIE;
    current_task = sched_next();
    current_task->state = TASK_RUNNING;
    if (current_task->is_user)
        set_kstacks();
    /* Load the new task's page table before switching stack. */
    __asm__ volatile("mov %0, %%cr3" :: "r"(current_task->cr3) : "memory");
    /* Salta direttamente al contesto del nuovo task (simula la fine
     * dell'irq0_handler ma senza tornare al task uscente).              */
    __asm__ volatile(
        "mov %0, %%rsp\n"
        "pop %%r15\npop %%r14\npop %%r13\npop %%r12\n"
        "pop %%r11\npop %%r10\npop %%r9\npop %%r8\n"
        "pop %%rbp\npop %%rdi\npop %%rsi\npop %%rdx\n"
        "pop %%rcx\npop %%rbx\npop %%rax\n"
        "iretq"
        :: "r"(current_task->rsp)
    );
    __builtin_unreachable();
}

/* ── irq0_schedule ────────────────────────────────────────────────────────
 * Chiamata dall'handler IRQ0 in assembly con old_rsp = RSP dopo PUSHALL. */
uint64_t irq0_schedule(uint64_t old_rsp) {
    outb(PIC1_CMD, PIC_EOI);
    timer_ticks++;

    /* Drena il ring RX del NIC a ogni tick (100 Hz), stile NAPI: disaccoppia la
     * ricezione di rete dall'applicazione, così anche mentre un processo è
     * CPU-bound (es. BearSSL che decifra) i pacchetti vengono ritirati e il
     * ring del NIC non va in overflow (che corrompeva i trasferimenti grandi). */
    { extern void net_poll(void); net_poll(); }

    /* Ctrl+C deferred kill: current task was flagged by IRQ1.
     * Discard old_rsp (we never return to it), splice out and switch.     */
    if (current_task->kill_pending && current_task->id != 0) {
        task_t *prev = current_task;
        while (prev->next != current_task) prev = prev->next;
        prev->next = current_task->next;
        current_task->kill_pending = 0;
        current_task->exit_code    = 130;   /* killed = 128 + SIGINT */
        current_task->state = TASK_UNUSED;
        current_task = sched_next();
        current_task->state = TASK_RUNNING;
        if (current_task->is_user)
            set_kstacks();
        __asm__ volatile("mov %0, %%cr3" :: "r"(current_task->cr3) : "memory");
        return current_task->rsp;
    }

    current_task->rsp   = old_rsp;
    /* Un task BLOCKED (task_block) deve restare BLOCKED: solo RUNNING → READY. */
    if (current_task->state == TASK_RUNNING)
        current_task->state = TASK_READY;

    /* Save FS base for Linux-compat tasks (TLS pointer) */
    if (current_task->linux_compat)
        current_task->fs_base = rdmsr(0xC0000100);

    current_task = sched_next();
    current_task->state = TASK_RUNNING;

    if (current_task->is_user)
        set_kstacks();

    __asm__ volatile("mov %0, %%cr3" :: "r"(current_task->cr3) : "memory");

    /* Restore FS base for Linux-compat tasks */
    if (current_task->linux_compat)
        wrmsr(0xC0000100, current_task->fs_base);

    return current_task->rsp;
}
