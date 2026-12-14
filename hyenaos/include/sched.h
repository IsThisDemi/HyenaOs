#pragma once
#include <stdint.h>

#define MAX_TASKS      32
#define TASK_STACK_SIZE 4096

typedef enum {
    TASK_UNUSED  = 0,
    TASK_READY   = 1,
    TASK_RUNNING = 2,
    TASK_ZOMBIE  = 3,   /* uscito, in attesa di reap (libera risorse)         */
    TASK_BLOCKED = 4,   /* in attesa su una chiave (futex/pipe): non schedulato*/
} task_state_t;

typedef struct task {
    uint64_t      rsp;          /* saved stack pointer (context switch)     */
    uint64_t      kernel_rsp;   /* top of kernel stack, used for TSS RSP0   */
    uint64_t      cr3;          /* physical address of PML4 (page table)    */
    uint64_t      heap_brk;     /* user heap break (next unmap boundary)    */
    uint64_t      pipe_in_pos;  /* read position into pipe_in file          */
    char          pipe_out[32]; /* ramfs file for stdout (empty = VGA)      */
    char          pipe_in[32];  /* ramfs file for stdin  (empty = keyboard) */
    char          cwd[128];     /* current working directory (absolute path)*/
    uint32_t      id;
    uint32_t      exit_code;    /* set by SYS_EXIT before task_exit()       */
    uint8_t       is_user;      /* 1 = ring-3 task, 0 = ring-0 task         */
    uint32_t      uid;          /* user id (0 = root)                       */
    uint32_t      gid;          /* group id                                 */
    uint8_t       kill_pending; /* 1 = kill at next timer tick (Ctrl+C)     */
    uint8_t       linux_compat; /* 1 = task uses Linux syscall ABI          */
    task_state_t  state;
    struct task  *next;         /* circular linked list                      */
    uint64_t      fs_base;      /* FS segment base for TLS (arch_prctl)     */
    uint64_t      ctid_ptr;     /* CLONE_CHILD_CLEARTID: azzera *ctid all'exit*/
    uint64_t      sig_pending;  /* bitmask segnali pendenti (bit n = segnale n)*/
    uint32_t      parent_id;    /* id del task padre (per wait4(-1))          */
    uint64_t      block_key;    /* chiave di attesa (0 = non bloccato)         */
    /* mmap tracking for Linux compat (up to 16 anonymous regions) */
    uint64_t      mmap_virt[16];
    uint32_t      mmap_nfr[16];
    uint8_t       mmap_count;
} task_t;

extern volatile uint32_t timer_ticks;

void     sched_init(void);
uint32_t task_create(void (*fn)(void));   /* crea task kernel; ritorna l'id    */
void     sched_reap(void);                /* libera le risorse dei task ZOMBIE */
int      sched_alive(uint32_t id);        /* 1 se il task id è READY/RUNNING    */
void     task_create_user(void (*fn)(void));  /* creates a ring-3 task (builtin fn)  */
int32_t  task_create_user_elf(uint64_t entry, uint64_t *pml4,
                              uint64_t initial_rsp,
                              uint64_t argc_val, uint64_t argv_virt,
                              uint64_t heap_brk,
                              const char *pipe_out, /* "" = VGA             */
                              const char *pipe_in); /* "" = keyboard        */
uint32_t task_wait(uint32_t id);              /* block until task id exits; returns exit_code */
int32_t  task_wait_any(uint32_t *exit_code);  /* wait4(-1): attende un figlio qualsiasi; ritorna il suo id (o -1 se nessun figlio) */
void     task_block(uint64_t key);            /* blocca il task corrente su `key` finché task_wake(key) */
int      task_wake(uint64_t key, int n);      /* sveglia fino a n task bloccati su `key`; ritorna quanti */
void     task_exit(void);                     /* mark current task as done  */
int32_t  task_create_fork_child(uint64_t user_rip, uint64_t user_rflags,
                                uint64_t user_rsp, uint64_t *pml4,
                                const uint64_t *regs); /* regs=NULL → tutti 0 */
/* Crea un THREAD: condivide lo spazio di indirizzamento (cr3) del padre, usa
 * `user_rsp` come stack e `fs_base` come TLS.  Ritorna il tid, o -1.          */
int32_t  task_create_thread(uint64_t user_rip, uint64_t user_rflags,
                            uint64_t user_rsp, uint64_t shared_cr3,
                            const uint64_t *regs, uint64_t fs_base,
                            uint64_t ctid_ptr);
void     task_update_exec(uint64_t new_cr3, uint64_t new_heap_brk);
void     task_set_exit_code(uint32_t code);   /* set exit code before task_exit */
uint64_t irq0_schedule(uint64_t old_rsp);     /* called from assembly       */

/* Task introspection / management */
typedef void (*sched_foreach_cb)(uint32_t id, task_state_t state,
                                 uint8_t is_user, uint8_t is_current);
void     sched_foreach(sched_foreach_cb cb);
void     sched_kill(uint32_t id);       /* mark task UNUSED (cannot kill self)   */
void     sched_kill_async(uint32_t id); /* kill task; if current, defers to timer */
uint32_t task_current_id(void);     /* return current task's id              */
uint64_t task_cr3_of(uint32_t id);  /* cr3 di un task per id (0 se non valido) */
void     task_raise_signal(uint32_t id, int signo);   /* setta segnale pendente */
uint64_t task_get_sigpending(void); /* bitmask pendenti del task corrente     */
void     task_clear_sigpending(int signo);            /* azzera un pendente     */
uint32_t task_getuid(void);         /* uid del task corrente (0 = root)      */
uint32_t task_getgid(void);
void     task_setugid(uint32_t uid, uint32_t gid);  /* imposta cred. correnti */
void     task_set_fs_base(uint64_t base);           /* aggiorna fs_base (TLS) */
void        task_set_linux_compat(int32_t id); /* mark task as Linux-compat  */
uint64_t    task_get_heap_brk(void);           /* heap break                 */
void        task_advance_heap_brk(uint64_t n); /* advance heap break by n    */
uint64_t    task_get_cr3(void);                /* CR3 / PML4 physical addr   */
const char *task_get_pipe_out(void);           /* stdout ramfs file or ""    */
const char *task_get_pipe_in(void);            /* stdin  ramfs file or ""    */
uint64_t    task_get_pipe_in_pos(void);        /* read offset into pipe_in   */
void        task_advance_pipe_in_pos(uint64_t n); /* advance stdin offset    */
const char *task_getcwd(void);                 /* current working directory  */
void        task_setcwd(const char *path);     /* set current working dir    */
