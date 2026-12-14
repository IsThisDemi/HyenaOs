/* proc.c — user address spaces (4 KB pages) for ARM64.
 *
 * The kernel lives in the upper half (TTBR1).  Each process owns the whole
 * lower half (TTBR0, 39-bit = 512 GB) through a private 3-level table tagged
 * with an 8-bit ASID, so switching processes needs no TLB flush.
 *
 * Memory is described by VMAs (virtual memory areas):
 *   VMA_ANON  — demand-zero memory (ELF segments, heap/brk, stack, mmap)
 *   VMA_PHYS  — a fixed physical range shared with the kernel (window buffers)
 *   VMA_SHM   — pages of a shared memory object (memfd, /dev/shm, MAP_SHARED);
 *               MAP_PRIVATE maps the same frames read-only until written,
 *               so (as on Linux) it sees the object change until then
 *   VMA_FILE  — pages of a file's page cache (file.c): MAP_SHARED maps them
 *               writable, MAP_PRIVATE read-only until written (then copied)
 * A page fault inside a VMA maps a page; anywhere else it is a segmentation
 * fault.  Every VMA has protections (mmap/mprotect): PTEs follow them — no
 * write without PROT_WRITE, no execution without PROT_EXEC, no access at all
 * for PROT_NONE (guard pages), and code becomes visible to instruction fetch
 * when a page is mapped executable.  Anonymous frames are owned by the process (PTE software bit 55) and
 * freed on munmap/exit.  The kernel reaches user memory directly through
 * TTBR0 while a process is current (PAN is off), with the same fault path.
 *
 * Fork shares anonymous frames copy-on-write. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
extern uint64_t pmm_alloc_page(void);
extern void  pmm_free_page(uint64_t);
extern uint64_t mmu_empty_ttbr0(void);
extern void  vga_print(const char *);

#define PAGE        4096ull
#define PTE_VALID   (1ull << 0)
#define PTE_TABLE   (3ull)                     /* table / page descriptor */
#define PTE_ATTR0   (0ull << 2)                /* MAIR attr0: normal WB   */
#define PTE_EL0     (1ull << 6)                /* AP[1]: EL0 access       */
#define PTE_RO      (1ull << 7)                /* AP[2]: read-only        */
#define PTE_SH      (3ull << 8)
#define PTE_AF      (1ull << 10)
#define PTE_NG      (1ull << 11)
#define PTE_PXN     (1ull << 53)
#define PTE_UXN     (1ull << 54)
#define PTE_OWNED   (1ull << 55)               /* software: frame owned by this mm */
#define PTE_COW     (1ull << 56)               /* software: read-only until written (fork) */
#define PTE_PROTNONE (1ull << 57)              /* software: PROT_NONE, EL0 has no access   */
#define PTE_FILE    (1ull << 58)               /* software: a page-cache frame (copy on write, never take over) */
#define PTE_ADDR    0x0000FFFFFFFFF000ull
#define USER_PAGE   (PTE_TABLE | PTE_ATTR0 | PTE_EL0 | PTE_SH | PTE_AF | PTE_NG | PTE_PXN)

enum { VMA_ANON = 1, VMA_PHYS = 2, VMA_SHM = 3, VMA_FILE = 4 };
/* pa: physical base (VMA_PHYS) or byte offset into `obj` (VMA_SHM: a mobj,
 * VMA_FILE: a vnode); prot: PROT_READ 1 | WRITE 2 | EXEC 4; shared: MAP_SHARED */
typedef struct { uint64_t start, end, pa; int kind; void *obj; uint16_t name; uint8_t prot, shared; } vma_t;   /* name: vma_names index, 0 = none */
extern void vnode_map_get(void *v), vnode_map_put(void *v);
extern uint64_t vnode_page_pa(void *v, uint64_t idx);
static void obj_get(vma_t *v) { if (v->kind == VMA_SHM) mobj_get(v->obj); else if (v->kind == VMA_FILE) vnode_map_get(v->obj); }
static void obj_put(vma_t *v) { if (v->kind == VMA_SHM) mobj_put(v->obj); else if (v->kind == VMA_FILE) vnode_map_put(v->obj); }
/* PTE permission bits for VMA protections. */
static uint64_t prot_pte(int prot) {
    uint64_t b = 0;
    if (!(prot & 2)) b |= PTE_RO;
    if (!(prot & 4)) b |= PTE_UXN;
    if (!(prot & 7)) b |= PTE_PROTNONE;
    return b;
}
#define VMA_LIMIT 65536                    /* as Linux's default max_map_count */

typedef struct mm {
    uint64_t *l1;                              /* linear-map VA of the L1 table */
    uint16_t  asid;
    int       pid;
    vma_t    *vma; int nvma, vcap;          /* sorted; grows on demand (vma_reserve) */
    uint64_t  brk_start, brk;
    uint64_t  mmap_hint;                       /* unused: first-fit search */
    void     *fds;                             /* owned by arm64_sockets.c    */
    volatile int lock_owner; int lock_depth;   /* mm_lock: the task changing the VMAs */
} mm_t;
/* The VMA functions below are wrapped (end of file) by mm_lock. */
static int proc_handle_fault_nl(uint64_t far, uint64_t esr);
static uint64_t proc_brk_nl(uint64_t want);
static int user_range_state_nl(uint64_t a, uint64_t len);
static void *user_mmap_file_nl(uint64_t addr, uint64_t len, int flags, int prot, void *vn, uint64_t off, int shared);
static long user_mprotect_nl(uint64_t addr, uint64_t len, int prot);
static long user_mincore_nl(uint64_t addr, uint64_t len, uint8_t *vec);
static long user_msync_nl(uint64_t addr, uint64_t len);
static void *user_mmap_shm_prot_nl(uint64_t addr, uint64_t len, int flags, void *obj, uint64_t off, int prot);
static void *user_shm_object_at_nl(uint64_t addr, uint64_t *len);
static long user_mremap_nl(uint64_t old, uint64_t olen, uint64_t nlen, int flags);
static long user_madvise_nl(uint64_t addr, uint64_t len, int advice);
static void mm_name_range_nl(uint64_t start, uint64_t end, const char *path);
static void *user_mmap_prot_nl(uint64_t addr, uint64_t len, int flags, int prot);
static void user_munmap_nl(void *addr, uint64_t len);
static mm_t *mm_clone_nl(mm_t *src);
static uint64_t proc_map_phys_nl(uint64_t pa, uint64_t len);
static void proc_unmap_phys_nl(uint64_t pa);
static uint64_t mm_rss_pages_nl(mm_t *m);
static int mm_vma_get_nl(mm_t *m, int i, uint64_t *start, uint64_t *end, int *kind, const char **name);
static uint64_t mm_vsize_nl(mm_t *m);
void mm_lock(mm_t *m); void mm_unlock(mm_t *m);
long user_mprotect(uint64_t addr, uint64_t len, int prot);
void *user_mmap_prot(uint64_t addr, uint64_t len, int flags, int prot);
void user_munmap(void *addr, uint64_t len);


/* Address-space ids tag TLB entries.  With 16-bit ASIDs (TCR_EL1.AS, set at
 * boot when the CPU supports them) the 1024 task slots can never run out of
 * them; on 8-bit hardware the limit is 255 address spaces. */
static uint8_t g_asid_used[65536];
static int asid_count(void) {
    uint64_t tcr; __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    return (tcr >> 36) & 1 ? 65536 : 256;
}
static char g_vma_names[512][96];
static int     g_next_pid = 100;

static void uart(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }

extern void task_wait_private(volatile int *flag, uint64_t deadline);
extern void task_wake(int id);
extern void task_wake_all(void);
extern void pmm_page_share(uint64_t pa);
extern int  pmm_page_shared(uint64_t pa);
extern void pmm_page_put(uint64_t pa);

/* ── Page tables ───────────────────────────────────────────────────────── */
static uint64_t *new_table(void) {
    uint64_t pa = pmm_alloc_page();
    if (!pa) return 0;
    uint64_t *t = P2V(pa);
    for (int i = 0; i < 512; i++) t[i] = 0;
    return t;
}

/* Returns the level-3 entry for `va`, allocating intermediate tables. */
static uint64_t *pte_of(mm_t *m, uint64_t va, int alloc) {
    uint64_t *t = m->l1;
    for (int level = 1; level <= 2; level++) {
        int idx = (int)((va >> (level == 1 ? 30 : 21)) & 511);
        if (!(t[idx] & PTE_VALID)) {
            if (!alloc) return 0;
            uint64_t *n = new_table();
            if (!n) return 0;
            t[idx] = V2P(n) | PTE_TABLE;
        }
        t = P2V(t[idx] & PTE_ADDR);
    }
    return &t[(va >> 12) & 511];
}

static inline void tlb_flush_va(mm_t *m, uint64_t va) {
    uint64_t op = ((uint64_t)m->asid << 48) | ((va >> 12) & 0xFFFFFFFFFFFull);
    __asm__ volatile("dsb ishst; tlbi vae1is, %0; dsb ish; isb" :: "r"(op) : "memory");
}

static int map_page(mm_t *m, uint64_t va, uint64_t pa, uint64_t extra) {
    uint64_t *pte = pte_of(m, va, 1);
    if (!pte) return 0;
    uint64_t e = (pa & PTE_ADDR) | USER_PAGE | extra;
    if (extra & PTE_PROTNONE) e &= ~PTE_EL0;           /* PROT_NONE: no access from EL0 */
    *pte = e;
    __asm__ volatile("dsb ishst" ::: "memory");
    return 1;
}

static void unmap_page(mm_t *m, uint64_t va) {
    uint64_t *pte = pte_of(m, va, 0);
    if (!pte || !(*pte & PTE_VALID)) return;
    uint64_t e = *pte;
    *pte = 0;
    tlb_flush_va(m, va);
    if (e & PTE_OWNED) pmm_page_put(e & PTE_ADDR);
}

static void free_tables(uint64_t *t, int level) {
    for (int i = 0; i < 512; i++) {
        if (!(t[i] & PTE_VALID)) continue;
        if (level < 3) free_tables(P2V(t[i] & PTE_ADDR), level + 1);
        else if (t[i] & PTE_OWNED) pmm_page_put(t[i] & PTE_ADDR);
    }
    pmm_free_page(V2P(t));
}

/* ── VMAs ──────────────────────────────────────────────────────────────── */
static vma_t *vma_find(mm_t *m, uint64_t va) {
    for (int i = 0; i < m->nvma; i++) if (va >= m->vma[i].start && va < m->vma[i].end) return &m->vma[i];
    return 0;
}
static int vma_overlaps(mm_t *m, uint64_t s, uint64_t e) {
    for (int i = 0; i < m->nvma; i++) if (s < m->vma[i].end && m->vma[i].start < e) return 1;
    return 0;
}
/* The VMA array is kept sorted by start address, with touching anonymous
 * VMAs merged, so that free-space search is one linear pass and freed holes
 * are reused (musl's allocator maps and unmaps thousands of small regions). */
static void vma_normalize(mm_t *m) {
    for (int i = 1; i < m->nvma; i++) {                  /* insertion sort    */
        vma_t t = m->vma[i]; int j = i - 1;
        while (j >= 0 && m->vma[j].start > t.start) { m->vma[j + 1] = m->vma[j]; j--; }
        m->vma[j + 1] = t;
    }
    int o = 0;
    for (int i = 0; i < m->nvma; i++) {                  /* merge anon runs   */
        if (o && m->vma[o - 1].kind == VMA_ANON && m->vma[i].kind == VMA_ANON && m->vma[o - 1].prot == m->vma[i].prot &&
            m->vma[o - 1].name == m->vma[i].name && m->vma[o - 1].end >= m->vma[i].start) {
            if (m->vma[i].end > m->vma[o - 1].end) m->vma[o - 1].end = m->vma[i].end;
            continue;
        }
        if (o && (m->vma[i].kind == VMA_SHM || m->vma[i].kind == VMA_FILE) && m->vma[o - 1].kind == m->vma[i].kind &&
            m->vma[o - 1].obj == m->vma[i].obj && m->vma[o - 1].end == m->vma[i].start &&    /* same object, contiguous */
            m->vma[o - 1].prot == m->vma[i].prot && m->vma[o - 1].shared == m->vma[i].shared &&
            m->vma[o - 1].name == m->vma[i].name &&
            m->vma[o - 1].pa + (m->vma[o - 1].end - m->vma[o - 1].start) == m->vma[i].pa) {
            m->vma[o - 1].end = m->vma[i].end;
            obj_put(&m->vma[i]);                     /* the merged VMA keeps one reference */
            continue;
        }
        m->vma[o++] = m->vma[i];
    }
    m->nvma = o;
}
/* Room for `extra` more VMAs.  Callers reserve before splitting, so a split
 * never has to drop a piece (its pages would stay mapped with no VMA). */
static int vma_reserve(mm_t *m, int extra) {
    if (m->nvma + extra <= m->vcap) return 1;
    if (m->nvma + extra > VMA_LIMIT) return 0;
    int nc = m->vcap ? m->vcap : 64;
    while (nc < m->nvma + extra) nc *= 2;
    if (nc > VMA_LIMIT) nc = VMA_LIMIT;
    vma_t *nv = kmalloc((uint64_t)nc * sizeof(vma_t));
    if (!nv) return 0;
    for (int i = 0; i < m->nvma; i++) nv[i] = m->vma[i];
    if (m->vma) kfree(m->vma);
    m->vma = nv; m->vcap = nc;
    return 1;
}
/* Adds a VMA; `obj` (VMA_SHM, VMA_FILE) gets a reference held by it. */
static vma_t *vma_add_full(mm_t *m, uint64_t s, uint64_t e, int kind, uint64_t pa, void *obj, int prot, int shared) {
    if (!vma_reserve(m, 1)) { vma_normalize(m); if (!vma_reserve(m, 1)) return 0; }
    vma_t *v = &m->vma[m->nvma++];
    v->start = s; v->end = e; v->kind = kind; v->pa = pa; v->obj = obj; v->name = 0;
    v->prot = (uint8_t)prot; v->shared = (uint8_t)shared;
    if (obj) obj_get(v);
    vma_normalize(m);
    return vma_find(m, s);
}
static vma_t *vma_add(mm_t *m, uint64_t s, uint64_t e, int kind, uint64_t pa) {
    return vma_add_full(m, s, e, kind, pa, 0, 3, 0);
}
/* Removes [s,e) from every VMA (splitting when needed) and unmaps its pages. */
static void vma_remove(mm_t *m, uint64_t s, uint64_t e) {
    int can_split = vma_reserve(m, 1);                  /* before any pointer into the array */
    int n = m->nvma;
    for (int i = 0; i < n; i++) {
        vma_t *v = &m->vma[i];
        if (e <= v->start || s >= v->end) continue;
        uint64_t cs = s > v->start ? s : v->start, ce = e < v->end ? e : v->end;
        for (uint64_t a = cs; a < ce; a += PAGE) unmap_page(m, a);
        if (cs == v->start && ce == v->end) {                                /* dropped below */
            obj_put(v);
            v->end = v->start; continue;
        }
        if (cs == v->start) { if (v->kind != VMA_ANON) v->pa += ce - v->start; v->start = ce; continue; }
        if (ce == v->end) { v->end = cs; continue; }
        if (!can_split) continue;                /* no memory: keep it whole (pages are gone) */
        vma_t tail = *v;                         /* hole in the middle: split */
        v->end = cs;
        tail.start = ce;
        if (tail.kind != VMA_ANON) tail.pa += ce - v->start;
        obj_get(&tail);
        m->vma[m->nvma++] = tail;
        can_split = 0;                           /* one split per range at most */
    }
    int o = 0;
    for (int i = 0; i < m->nvma; i++) if (m->vma[i].end > m->vma[i].start) m->vma[o++] = m->vma[i];
    m->nvma = o;
    vma_normalize(m);
}

/* ── Address spaces ────────────────────────────────────────────────────── */
mm_t *mm_create(void) {
    mm_t *m = kmalloc(sizeof(mm_t));
    if (!m) return 0;
    for (uint64_t i = 0; i < sizeof *m; i++) ((uint8_t *)m)[i] = 0;
    m->lock_owner = -1;                                /* mm_lock: free */
    int asid = 0;
    static int next = 1;                               /* round robin: ids are not reused at once */
    int n = asid_count();
    for (int k = 0; k < n - 1; k++) {
        int i = (next + k) % n; if (!i) continue;
        if (!g_asid_used[i]) { asid = i; next = i + 1; break; }
    }
    m->l1 = new_table();
    if (!asid || !m->l1) { uart("mm_create: out of resources\n"); if (m->l1) pmm_free_page(V2P(m->l1)); kfree(m); return 0; }
    g_asid_used[asid] = 1; m->asid = (uint16_t)asid;
    { static int mm_ids; m->pid = ++mm_ids; }                /* an id for debugging, not a pid */
    m->mmap_hint = USER_MMAP_BASE;
    /* the stack and the sigreturn trampoline */
    vma_add(m, USER_STACK_TOP - USER_STACK_SIZE, USER_STACK_TOP, VMA_ANON, 0);
    extern void mm_map_trampoline(mm_t *);
    mm_map_trampoline(m);
    return m;
}

void mm_activate(mm_t *m) {
    uint64_t ttbr = m ? ((uint64_t)m->asid << 48) | V2P(m->l1) : mmu_empty_ttbr0();
    __asm__ volatile("msr ttbr0_el1, %0; isb" :: "r"(ttbr) : "memory");
}

uint64_t mm_debug_ttbr(mm_t *m) { return m ? (((uint64_t)m->asid << 48) | V2P(m->l1)) : 0; }

void mm_destroy(mm_t *m) {
    if (!m) return;
    for (int i = 0; i < m->nvma; i++) obj_put(&m->vma[i]);
    if (m->vma) kfree(m->vma);
    free_tables(m->l1, 1);
    uint64_t op = (uint64_t)m->asid << 48;
    __asm__ volatile("dsb ishst; tlbi aside1is, %0; dsb ish; isb" :: "r"(op) : "memory");
    g_asid_used[m->asid] = 0;
    kfree(m);
}

int    mm_pid(mm_t *m) { return m ? m->pid : 0; }
void **mm_fds(mm_t *m) { return m ? &m->fds : 0; }

/* Declares an anonymous region (used by the ELF loader for PT_LOAD segments). */
int mm_add_anon(mm_t *m, uint64_t start, uint64_t end) {
    start &= ~(PAGE - 1); end = (end + PAGE - 1) & ~(PAGE - 1);
    if (start >= end || end > USER_TOP) return 0;
    return vma_add(m, start, end, VMA_ANON, 0) != 0;   /* overlaps/touches merge */
}
void proc_set_brk(mm_t *m, uint64_t b) {
    if (!m) return;
    b = (b + PAGE - 1) & ~(PAGE - 1);
    m->brk_start = m->brk = b;
}

/* Makes freshly written code visible to instruction fetch. */
void mm_sync_icache(uint64_t va, uint64_t len) {
    for (uint64_t a = va & ~63ull; a < va + len; a += 64) __asm__ volatile("dc cvau, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb ish; ic iallu; dsb ish; isb" ::: "memory");
}

/* Like mm_sync_icache, but only for pages of the current address space that
 * are already mapped (mprotect(PROT_EXEC) must not fault pages in). */
void mm_sync_icache_mapped(uint64_t va, uint64_t len) {
    extern mm_t *task_mm(void);
    mm_t *m = task_mm(); if (!m) return;
    for (uint64_t a = va & ~(PAGE - 1); a < va + len; a += PAGE) {
        uint64_t *pte = pte_of(m, a, 0);
        if (pte && (*pte & PTE_VALID))
            for (uint64_t c = a; c < a + PAGE; c += 64) __asm__ volatile("dc cvau, %0" :: "r"(c) : "memory");
    }
    __asm__ volatile("dsb ish; ic iallu; dsb ish; isb" ::: "memory");
}

static int cow_fault(mm_t *m, uint64_t va);

/* ── Fault handling ────────────────────────────────────────────────────── */
extern mm_t *task_mm(void);
/* Returns 1 if the fault at `far` was resolved by mapping a page. */
/* Code on a page about to become executable: clean the data cache to the
 * point of unification and drop stale instructions. */
static void sync_icache_page(uint64_t kva) {
    for (uint64_t c = kva; c < kva + PAGE; c += 64) __asm__ volatile("dc cvau, %0" :: "r"(c) : "memory");
    __asm__ volatile("dsb ish; ic iallu; dsb ish; isb" ::: "memory");
}
static int copy_into_new_page(mm_t *m, uint64_t va, uint64_t src_pa, int prot) {
    uint64_t np = pmm_alloc_page();
    if (!np) { uart("proc: out of memory\n"); return 0; }
    uint64_t *d = P2V(np), *sp = P2V(src_pa);
    for (int k = 0; k < 512; k++) d[k] = sp[k];
    if (prot & 4) sync_icache_page((uint64_t)(uintptr_t)d);
    if (!map_page(m, va, np, prot_pte(prot) | PTE_OWNED)) { pmm_free_page(np); return 0; }
    return 1;
}
/* Returns 1 if the fault at `far` was resolved by mapping a page. */
static int proc_handle_fault_nl(uint64_t far, uint64_t esr) {
    mm_t *m = task_mm();
    if (!m || far >= USER_TOP) return 0;
    uint32_t dfsc = (uint32_t)(esr & 0x3F);
    uint32_t ec = (uint32_t)(esr >> 26);
    int is_data = ec == 0x24 || ec == 0x25, is_insn = ec == 0x20 || ec == 0x21, wnr = is_data && ((esr >> 6) & 1);
    if (is_data && ((esr >> 8) & 1)) wnr = 0;              /* cache maintenance (dc/ic): a read, though WnR says write */
    /* Already resolved: another thread of the process faulted on the same page and
     * mapped it (or copied it, COW) while this one waited for the mm lock.  Doing
     * it again would map a fresh zero page over what that thread wrote. */
    {
        uint64_t *pte = pte_of(m, far & ~(PAGE - 1), 0);
        if (pte && (*pte & PTE_VALID) && !(*pte & PTE_PROTNONE) &&
            !(wnr && (*pte & PTE_RO)) && !(is_insn && (*pte & PTE_UXN))) {
            tlb_flush_va(m, far & ~(PAGE - 1));
            return 1;
        }
    }
    if (dfsc >= 0x0C && dfsc <= 0x0F)                      /* permission fault */
        return wnr ? cow_fault(m, far & ~(PAGE - 1)) : 0;   /* else: exec of NX, PROT_NONE: SIGSEGV */
    if (dfsc < 0x04 || dfsc > 0x07) return 0;              /* translation faults only */
    vma_t *v = vma_find(m, far);
    if (!v) return 0;
    if (!(v->prot & 7) || (is_insn && !(v->prot & 4)) || (wnr && !(v->prot & 2))) return 0;   /* SIGSEGV */
    uint64_t va = far & ~(PAGE - 1);
    uint64_t bits = prot_pte(v->prot);
    if (v->kind == VMA_PHYS) return map_page(m, va, v->pa + (va - v->start), bits);
    if (v->kind == VMA_SHM) {                                /* shared frames, not owned */
        uint64_t spa = mobj_page(v->obj, (v->pa + (va - v->start)) / PAGE, 1);
        if (!spa) return 0;                                  /* beyond the object: SIGBUS-like */
        if (!v->shared) {                                    /* MAP_PRIVATE: copy on the first write */
            if (wnr) return copy_into_new_page(m, va, spa, v->prot);
            bits |= PTE_RO | PTE_COW | PTE_FILE;
        }
        if (v->prot & 4) sync_icache_page((uint64_t)(uintptr_t)P2V(spa));
        return map_page(m, va, spa, bits);
    }
    if (v->kind == VMA_FILE) {                               /* a page-cache page */
        uint64_t fpa = vnode_page_pa(v->obj, (v->pa + (va - v->start)) / PAGE);
        if (!fpa) return 0;                                  /* beyond the end of the file */
        if (!v->shared) {
            if (wnr) return copy_into_new_page(m, va, fpa, v->prot);   /* written at once: copy */
            bits |= PTE_RO | PTE_COW | PTE_FILE;             /* shared until written */
        }
        if (v->prot & 4) sync_icache_page((uint64_t)(uintptr_t)P2V(fpa));
        return map_page(m, va, fpa, bits);
    }
    uint64_t pa = pmm_alloc_page();
    if (!pa) { uart("proc: out of memory\n"); return 0; }
    uint64_t *p = P2V(pa);
    for (int i = 0; i < 512; i += 8) { p[i] = 0; p[i+1] = 0; p[i+2] = 0; p[i+3] = 0; p[i+4] = 0; p[i+5] = 0; p[i+6] = 0; p[i+7] = 0; }
    if (!map_page(m, va, pa, bits | PTE_OWNED)) { pmm_free_page(pa); return 0; }
    return 1;
}

/* ── brk / mmap ────────────────────────────────────────────────────────── */
static uint64_t proc_brk_nl(uint64_t want) {
    mm_t *m = task_mm(); if (!m) return 0;
    if (!want || want < m->brk_start) return m->brk;
    uint64_t newb = (want + PAGE - 1) & ~(PAGE - 1), oldb = (m->brk + PAGE - 1) & ~(PAGE - 1);
    if (newb > oldb) {
        if (vma_overlaps(m, oldb, newb)) return m->brk;      /* would hit a mapping */
        if (!mm_add_anon(m, m->brk_start ? m->brk_start : oldb, newb)) return m->brk;
    } else if (newb < oldb) vma_remove(m, newb, oldb);
    m->brk = want;
    return m->brk;
}

/* First fit in [USER_MMAP_BASE, below the stack); VMAs are sorted. */
static uint64_t find_free(mm_t *m, uint64_t len) {
    uint64_t a = USER_MMAP_BASE, limit = USER_STACK_TOP - USER_STACK_SIZE - (1ull << 30);
    for (int i = 0; i < m->nvma; i++) {
        vma_t *v = &m->vma[i];
        if (v->end <= a) continue;
        if (v->start >= a + len) break;
        a = (v->end + PAGE - 1) & ~(PAGE - 1);
    }
    return a + len <= limit ? a : 0;
}

#define MAP_FIXED 0x10
/* mmap placement: 1 if [a, a+len) lies in user space and nothing is mapped
 * there, 0 if something is, -1 if it is outside user space. */
static int user_range_state_nl(uint64_t a, uint64_t len) {
    mm_t *m = task_mm(); if (!m) return -1;
    if (a < 0x10000 || a + len < a || a + len > USER_TOP) return -1;   /* below mmap_min_addr, or past the top */
    for (int i = 0; i < m->nvma; i++) {
        vma_t *v = &m->vma[i];
        if (v->end <= a) continue;
        if (v->start >= a + len) break;
        return 0;
    }
    return 1;
}
/* Anonymous mmap.  Fresh pages are demand-zeroed, as MAP_ANONYMOUS requires. */
void *user_mmap_prot(uint64_t addr, uint64_t len, int flags, int prot);
void *user_mmap_ex(uint64_t addr, uint64_t len, int flags) { return user_mmap_prot(addr, len, flags, 3); }
static void *user_mmap_prot_nl(uint64_t addr, uint64_t len, int flags, int prot) {
    mm_t *m = task_mm(); if (!m || !len) return 0;
    len = (len + PAGE - 1) & ~(PAGE - 1);
    uint64_t a;
    if (flags & MAP_FIXED) {
        if (addr & (PAGE - 1) || addr + len > USER_TOP) return 0;
        vma_remove(m, addr, addr + len);
        a = addr;
    } else {
        a = find_free(m, len);
        if (!a) return 0;
    }
    if (!vma_add_full(m, a, a + len, VMA_ANON, 0, 0, prot & 7, 0)) return 0;
    return (void *)(uintptr_t)a;
}
void *user_mmap(uint64_t len) { return user_mmap_ex(0, len, 0); }
/* mmap of a file: its page-cache pages, shared or copy-on-write. */
static void *user_mmap_file_nl(uint64_t addr, uint64_t len, int flags, int prot, void *vn, uint64_t off, int shared) {
    mm_t *m = task_mm(); if (!m || !len) return 0;
    len = (len + PAGE - 1) & ~(PAGE - 1);
    uint64_t a;
    if (flags & MAP_FIXED) {
        if (addr & (PAGE - 1) || addr + len > USER_TOP) return 0;
        vma_remove(m, addr, addr + len);
        a = addr;
    } else if (!(a = find_free(m, len))) return 0;
    if (!vma_add_full(m, a, a + len, VMA_FILE, off, vn, prot & 7, shared)) return 0;
    return (void *)(uintptr_t)a;
}

/* mprotect: new protections for [addr, addr+len), every page of which must
 * be mapped (else -ENOMEM).  VMAs are split at the edges; mapped PTEs change
 * at once (copy-on-write pages stay read-only until written). */
static long user_mprotect_nl(uint64_t addr, uint64_t len, int prot) {
    mm_t *m = task_mm(); if (!m) return -22;
    if (addr & (PAGE - 1) || (prot & ~7)) return -22;
    len = (len + PAGE - 1) & ~(PAGE - 1);
    if (!len) return 0;
    uint64_t end = addr + len;
    for (uint64_t a = addr; a < end; ) {                       /* the range must be fully mapped */
        vma_t *v = vma_find(m, a);
        if (!v) return -12;
        a = v->end;
    }
    if (!vma_reserve(m, 2)) return -12;                        /* a head and a tail at most */
    int n = m->nvma;
    for (int i = 0; i < n; i++) {
        vma_t *v = &m->vma[i];
        if (v->end <= addr || v->start >= end || v->prot == prot) continue;
        if (v->kind == VMA_FILE && v->shared && (prot & 2) && !(v->prot & 2)) {
            extern void vnode_mark_dirty(void *); vnode_mark_dirty(v->obj);   /* writes reach the file */
        }
        if (v->start < addr) {                                 /* head keeps the old protection */
            vma_t h = *v; h.end = addr; obj_get(&h);
            if (v->kind != VMA_ANON) v->pa += addr - v->start;
            v->start = addr; m->vma[m->nvma++] = h;
        }
        if (v->end > end) {                                    /* so does the tail */
            vma_t t = *v; t.start = end; obj_get(&t);
            if (t.kind != VMA_ANON) t.pa += end - v->start;
            v->end = end; m->vma[m->nvma++] = t;
        }
        v->prot = (uint8_t)prot;
    }
    for (uint64_t a = addr; a < end; a += PAGE) {
        uint64_t *pte = pte_of(m, a, 0);
        if (!pte || !(*pte & PTE_VALID)) continue;
        uint64_t e = *pte;
        uint64_t keep = e & (PTE_ADDR | PTE_OWNED | PTE_COW | PTE_FILE);
        uint64_t bits = prot_pte(prot) | ((e & PTE_COW) ? PTE_RO : 0);
        uint64_t ne = keep | USER_PAGE | bits;
        if (bits & PTE_PROTNONE) ne &= ~PTE_EL0;
        *pte = ne;
        if (prot & 4) sync_icache_page((uint64_t)(uintptr_t)P2V(e & PTE_ADDR));
    }
    uint64_t op = (uint64_t)m->asid << 48;                     /* the whole ASID: simple and safe */
    __asm__ volatile("dsb ishst; tlbi aside1is, %0; dsb ish; isb" :: "r"(op) : "memory");
    vma_normalize(m);
    return 0;
}
/* mincore: which pages of [addr, addr+len) are resident; -ENOMEM if part of
 * the range is not mapped at all (libraries use it to probe addresses). */
static long user_mincore_nl(uint64_t addr, uint64_t len, uint8_t *vec) {
    mm_t *m = task_mm(); if (!m) return -22;
    if (addr & (PAGE - 1)) return -22;
    uint64_t n = (len + PAGE - 1) / PAGE;
    for (uint64_t i = 0; i < n; i++) if (!vma_find(m, addr + i * PAGE)) return -12;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t *pte = pte_of(m, addr + i * PAGE, 0);
        vec[i] = pte && (*pte & PTE_VALID) ? 1 : 0;
    }
    return 0;
}
/* msync: shared file mappings in the range are written to their files. */
static long user_msync_nl(uint64_t addr, uint64_t len) {
    mm_t *m = task_mm(); if (!m) return -22;
    if (addr & (PAGE - 1)) return -22;
    extern void vnode_sync_obj(void *);
    for (int i = 0; i < m->nvma; i++) {
        vma_t *v = &m->vma[i];
        if (v->end <= addr || v->start >= addr + len) continue;
        if (v->kind == VMA_FILE && v->shared && (v->prot & 2)) vnode_sync_obj(v->obj);
    }
    return 0;
}
/* The ELF loader: protections of a segment after it was filled in. */
long mm_protect_current(uint64_t addr, uint64_t len, int prot) { return user_mprotect(addr & ~(PAGE - 1), len + (addr & (PAGE - 1)), prot); }
/* Maps `len` bytes of a memory object at byte offset `off` (MAP_SHARED).
 * Takes its own reference on the object. */
void *user_mmap_shm(uint64_t addr, uint64_t len, int flags, void *obj, uint64_t off) {
    extern void *user_mmap_shm_prot(uint64_t, uint64_t, int, void *, uint64_t, int);
    return user_mmap_shm_prot(addr, len, flags, obj, off, 3);
}
static void *user_mmap_shm_prot_nl(uint64_t addr, uint64_t len, int flags, void *obj, uint64_t off, int prot) {
    mm_t *m = task_mm(); if (!m || !len) return 0;
    len = (len + PAGE - 1) & ~(PAGE - 1);
    uint64_t a;
    if (flags & MAP_FIXED) {
        if (addr & (PAGE - 1) || addr + len > USER_TOP) return 0;
        vma_remove(m, addr, addr + len);
        a = addr;
    } else if (!(a = find_free(m, len))) return 0;
    if (!vma_add_full(m, a, a + len, VMA_SHM, off, obj, prot & 7, !(flags & 2) /* not MAP_PRIVATE */)) return 0;
    return (void *)(uintptr_t)a;
}
/* shmdt: the shared-memory attachment that starts at `addr` (its object at
 * offset 0, plus the pieces mprotect may have split it into).  Returns the
 * object and sets *len, or 0 if nothing such is mapped there. */
static void *user_shm_object_at_nl(uint64_t addr, uint64_t *len) {
    mm_t *m = task_mm(); if (!m) return 0;
    vma_t *v = vma_find(m, addr);
    if (!v || v->kind != VMA_SHM || v->start != addr || v->pa != 0) return 0;
    void *o = v->obj; uint64_t end = v->end;
    for (;;) {
        vma_t *n = vma_find(m, end);
        if (!n || n->kind != VMA_SHM || n->obj != o || n->start != end) break;
        end = n->end;
    }
    *len = end - addr;
    return o;
}
static void user_munmap_nl(void *addr, uint64_t len) {
    mm_t *m = task_mm(); if (!m) return;
    uint64_t a = (uint64_t)(uintptr_t)addr & ~(PAGE - 1);
    len = (len + PAGE - 1) & ~(PAGE - 1);
    if (a && len) vma_remove(m, a, a + len);
}

/* mremap: grows in place when the following range is free, otherwise (with
 * MREMAP_MAYMOVE) moves the pages by re-pointing their PTEs — no copying. */
#define MREMAP_MAYMOVE 1
static long user_mremap_nl(uint64_t old, uint64_t olen, uint64_t nlen, int flags) {
    mm_t *m = task_mm(); if (!m) return -22;
    if (old & (PAGE - 1) || !nlen || (flags & ~MREMAP_MAYMOVE)) return -22;   /* no MREMAP_FIXED */
    olen = (olen + PAGE - 1) & ~(PAGE - 1); nlen = (nlen + PAGE - 1) & ~(PAGE - 1);
    vma_t *v = vma_find(m, old);
    int vprot = v ? v->prot : 3;
    if (v && v->kind == VMA_SHM && old + olen <= v->end) {   /* shared mapping: same object */
        void *obj = v->obj; uint64_t off = v->pa + (old - v->start);
        if (nlen <= olen) { if (nlen < olen) vma_remove(m, old + nlen, old + olen); return (long)old; }
        if (!vma_overlaps(m, old + olen, old + nlen) && old + nlen <= USER_STACK_TOP - USER_STACK_SIZE) {
            if (!vma_add_full(m, old + olen, old + nlen, VMA_SHM, off + olen, obj, vprot, v->shared)) return -12;
            return (long)old;
        }
        if (!(flags & MREMAP_MAYMOVE)) return -12;
        uint64_t na = find_free(m, nlen);
        if (!na) return -12;
        if (!vma_add_full(m, na, na + nlen, VMA_SHM, off, obj, vprot, v->shared)) return -12;
        vma_remove(m, old, old + olen);                  /* frames stay in the object */
        return (long)na;
    }
    if (!v || v->kind != VMA_ANON || old + olen > v->end) return -14;   /* -EFAULT */
    if (nlen <= olen) { if (nlen < olen) vma_remove(m, old + nlen, old + olen); return (long)old; }
    if (!vma_overlaps(m, old + olen, old + nlen) && old + nlen <= USER_STACK_TOP - USER_STACK_SIZE) {
        if (!vma_add_full(m, old + olen, old + nlen, VMA_ANON, 0, 0, vprot, 0)) return -12;
        return (long)old;
    }
    if (!(flags & MREMAP_MAYMOVE)) return -12;
    uint64_t na = find_free(m, nlen);
    if (!na || !vma_add_full(m, na, na + nlen, VMA_ANON, 0, 0, vprot, 0)) return -12;
    for (uint64_t off = 0; off < olen; off += PAGE) {
        uint64_t *src = pte_of(m, old + off, 0);
        if (!src || !(*src & PTE_VALID)) continue;
        uint64_t e = *src;
        *src = 0;
        tlb_flush_va(m, old + off);
        uint64_t *dst = pte_of(m, na + off, 1);
        if (!dst) { pmm_free_page(e & PTE_ADDR); continue; }
        *dst = e;
    }
    __asm__ volatile("dsb ishst" ::: "memory");
    vma_remove(m, old, old + olen);                      /* PTEs already moved */
    return (long)na;
}

/* madvise: MADV_DONTNEED / MADV_FREE drop the pages of [addr, addr+len):
 * private anonymous memory reads back as zeros afterwards (allocators such
 * as jemalloc count on it for calloc), shared mappings re-read the object.
 * The other advice values are hints and are accepted. */
static long user_madvise_nl(uint64_t addr, uint64_t len, int advice) {
    mm_t *m = task_mm(); if (!m) return -22;
    if (addr & (PAGE - 1)) return -22;
    len = (len + PAGE - 1) & ~(PAGE - 1);
    if (advice != 4 && advice != 8) return 0;            /* DONTNEED, FREE */
    for (uint64_t a = addr; a < addr + len; a += PAGE) {
        vma_t *v = vma_find(m, a);
        if (!v) return -12;                              /* -ENOMEM: a hole in the range */
        if (v->kind == VMA_PHYS) continue;               /* device memory stays */
        unmap_page(m, a);                                /* next access: zero page / object page */
    }
    return 0;
}

/* Maps a physical range (e.g. a window buffer) into the current process. */
static uint64_t proc_map_phys_nl(uint64_t pa, uint64_t len) {
    mm_t *m = task_mm(); if (!m) return 0;
    len = (len + PAGE - 1) & ~(PAGE - 1);
    uint64_t a = find_free(m, len);
    if (!a || !vma_add(m, a, a + len, VMA_PHYS, pa)) return 0;
    for (uint64_t off = 0; off < len; off += PAGE) map_page(m, a + off, pa + off, 0);
    return a;
}
/* Removes every mapping of the physical range starting at `pa`. */
static void proc_unmap_phys_nl(uint64_t pa) {
    mm_t *m = task_mm(); if (!m) return;
    for (int i = 0; i < m->nvma; i++)
        if (m->vma[i].kind == VMA_PHYS && m->vma[i].pa == pa) { vma_remove(m, m->vma[i].start, m->vma[i].end); i = -1; }
}

/* Resident pages (owned) and virtual size, for /proc. */
static uint64_t mm_rss_pages_nl(mm_t *m) {
    uint64_t n = 0;
    for (int i1 = 0; i1 < 512; i1++) {
        if (!(m->l1[i1] & PTE_VALID)) continue;
        uint64_t *l2 = P2V(m->l1[i1] & PTE_ADDR);
        for (int i2 = 0; i2 < 512; i2++) {
            if (!(l2[i2] & PTE_VALID)) continue;
            uint64_t *l3 = P2V(l2[i2] & PTE_ADDR);
            for (int i3 = 0; i3 < 512; i3++) if (l3[i3] & PTE_VALID) n++;
        }
    }
    return n;
}
/* Names of file mappings (programs, libraries) shown by /proc/<pid>/maps:
 * interned once, referenced by index from the VMAs. */
#define VMA_NAMES 512

static int  g_nvma_names;
static uint16_t vma_name_id(const char *path) {
    for (int i = 0; i < g_nvma_names; i++) {
        int k = 0; while (path[k] && path[k] == g_vma_names[i][k]) k++;
        if (!path[k] && !g_vma_names[i][k]) return (uint16_t)(i + 1);
    }
    if (g_nvma_names == VMA_NAMES) return 0;
    int k = 0; for (; path[k] && k < 95; k++) g_vma_names[g_nvma_names][k] = path[k];
    g_vma_names[g_nvma_names][k] = 0;
    return (uint16_t)(++g_nvma_names);
}
/* Labels the mappings inside [start, end) of the current process with `path`. */
static void mm_name_range_nl(uint64_t start, uint64_t end, const char *path) {
    mm_t *m = task_mm(); if (!m || !path || !path[0]) return;
    uint16_t id = vma_name_id(path);
    for (int i = 0; i < m->nvma; i++) {
        vma_t *v = &m->vma[i];
        if (v->end <= start || v->start >= end) continue;
        if (v->start < start || v->end > end) {                /* split off the outside parts */
            if (!vma_reserve(m, 2)) return;
            v = &m->vma[i];                                     /* the array may have moved */
            if (v->start < start) {
                vma_t h = *v; h.end = start; obj_get(&h);
                if (v->kind != VMA_ANON) v->pa += start - v->start;   /* offset of the new start */
                v->start = start; m->vma[m->nvma++] = h;
            }
            if (v->end > end) {
                vma_t t = *v; t.start = end; obj_get(&t);
                if (t.kind != VMA_ANON) t.pa = v->pa + (end - v->start);
                v->end = end; m->vma[m->nvma++] = t;
            }
        }
        v->name = id;
    }
    vma_normalize(m);
}
/* VMA enumeration for /proc/<pid>/maps.  kind: 1 anon, 2 device/shared. */
static int mm_vma_get_nl(mm_t *m, int i, uint64_t *start, uint64_t *end, int *kind, const char **name) {
    if (!m || i < 0 || i >= m->nvma) return 0;
    *start = m->vma[i].start; *end = m->vma[i].end; *kind = m->vma[i].kind;
    if (name) *name = m->vma[i].name ? g_vma_names[m->vma[i].name - 1] : 0;
    return 1;
}
uint64_t mm_brk_start(mm_t *m) { return m ? m->brk_start : 0; }
static uint64_t mm_vsize_nl(mm_t *m) { uint64_t v = 0; for (int i = 0; i < m->nvma; i++) v += m->vma[i].end - m->vma[i].start; return v; }

/* ── fork: duplicate an address space with copy-on-write ──────────────────
 * Owned frames are shared: both sides map them read-only with PTE_COW and
 * the first write (from EL0, or from the kernel inside a syscall) copies the
 * page — or simply re-enables writing when the writer is the last owner. */
static mm_t *mm_clone_nl(mm_t *src) {
    mm_t *m = mm_create();
    if (!m) return 0;
    m->nvma = 0;
    if (!vma_reserve(m, src->nvma)) { mm_destroy(m); return 0; }
    for (int i = 0; i < src->nvma; i++) {
        m->vma[m->nvma++] = src->vma[i];
        obj_get(&src->vma[i]);                                 /* shared objects stay shared */
    }
    vma_normalize(m);
    m->brk_start = src->brk_start; m->brk = src->brk; m->mmap_hint = src->mmap_hint;
    for (int i1 = 0; i1 < 512; i1++) {
        if (!(src->l1[i1] & PTE_VALID)) continue;
        uint64_t *l2 = P2V(src->l1[i1] & PTE_ADDR);
        for (int i2 = 0; i2 < 512; i2++) {
            if (!(l2[i2] & PTE_VALID)) continue;
            uint64_t *l3 = P2V(l2[i2] & PTE_ADDR);
            for (int i3 = 0; i3 < 512; i3++) {
                uint64_t e = l3[i3];
                if (!(e & PTE_VALID)) continue;
                uint64_t va = ((uint64_t)i1 << 30) | ((uint64_t)i2 << 21) | ((uint64_t)i3 << 12);
                uint64_t keep = PTE_RO | PTE_UXN | PTE_PROTNONE | PTE_COW | PTE_FILE;
                if (e & PTE_OWNED) {
                    /* every shared frame is copy-on-write, even read-only ones: a
                     * later mprotect(PROT_WRITE) must not expose it to the other side */
                    if (!(e & PTE_COW)) { e |= PTE_RO | PTE_COW; l3[i3] = e; }
                    pmm_page_share(e & PTE_ADDR);
                    if (!map_page(m, va, e & PTE_ADDR, e & (keep | PTE_OWNED))) {
                        pmm_page_put(e & PTE_ADDR);
                        mm_destroy(m); return 0;
                    }
                } else {
                    if (!(e & PTE_EL0)) e |= PTE_PROTNONE;
                    map_page(m, va, e & PTE_ADDR, e & keep);
                }
            }
        }
    }
    uint64_t op = (uint64_t)src->asid << 48;                  /* parent's stale writable TLB entries */
    __asm__ volatile("dsb ishst; tlbi aside1is, %0; dsb ish; isb" :: "r"(op) : "memory");
    return m;
}

/* Write to a PTE_COW page: copy it (or take it over when we are the last
 * owner).  Returns 1 if the write can be retried. */
static int cow_fault(mm_t *m, uint64_t va) {
    uint64_t *pte = pte_of(m, va, 0);
    if (!pte || !(*pte & PTE_VALID) || !(*pte & PTE_COW)) return 0;
    vma_t *v = vma_find(m, va);
    if (!v || !(v->prot & 2)) return 0;                     /* not writable: SIGSEGV */
    uint64_t e = *pte, pa = e & PTE_ADDR;
    if (e & PTE_FILE) {                                      /* page cache: always a private copy */
        *pte = 0;
        tlb_flush_va(m, va);
        return copy_into_new_page(m, va, pa, v->prot);
    }
    if (!pmm_page_shared(pa)) {
        *pte = (e & ~(PTE_RO | PTE_COW | PTE_UXN | PTE_PROTNONE)) | PTE_EL0 | prot_pte(v->prot);
    } else {
        uint64_t np = pmm_alloc_page();
        if (!np) { uart("proc: out of memory (copy-on-write)\n"); return 0; }
        uint64_t *d = P2V(np), *sp = P2V(pa);
        for (int k = 0; k < 512; k++) d[k] = sp[k];
        *pte = (np & PTE_ADDR) | USER_PAGE | PTE_OWNED | prot_pte(v->prot);
        pmm_page_put(pa);
    }
    tlb_flush_va(m, va);
    return 1;
}

/* ── Process and thread tables ─────────────────────────────────────────── */
#define THREAD_TABLE TASK_CEIL
static proc_t   *g_procs[TASK_CEIL];
static thread_t *g_threads[THREAD_TABLE];
/* pids: increasing up to PID_MAX, then from 300 again (as Linux), skipping
 * any still used as a pid, tid, process group or session. */
static int g_pid_wrapped;
static int pid_in_use(int v) {
    for (int i = 0; i < MAX_PROCS; i++) { proc_t *q = g_procs[i]; if (q && (q->pid == v || q->pgid == v || q->sid == v)) return 1; }
    for (int i = 0; i < MAX_THREADS; i++) if (g_threads[i] && g_threads[i]->tid == v) return 1;
    return 0;
}
static int alloc_pid(void) {
    for (;;) {
        int v = g_next_pid++;
        if (g_next_pid >= PID_MAX) { g_next_pid = 300; g_pid_wrapped = 1; }
        if (!g_pid_wrapped || !pid_in_use(v)) return v;
    }
}
/* Linux's defaults; NPROC and SIGPENDING are threads-max / 2. */
static void rlim_defaults(proc_t *p) {
    for (int i = 0; i < NRLIM; i++) p->rlim[i][0] = p->rlim[i][1] = RLIM_INF;
    p->rlim[3][0] = 8ull << 20;                                   /* STACK: 8 MB soft */
    p->rlim[4][0] = 0;                                            /* CORE: none */
    p->rlim[6][0] = p->rlim[6][1] = (uint64_t)g_max_tasks / 2;    /* NPROC */
    p->rlim[7][0] = NOFILE_SOFT; p->rlim[7][1] = NOFILE_HARD;     /* NOFILE */
    p->rlim[8][0] = p->rlim[8][1] = 8ull << 20;                   /* MEMLOCK: 8 MB */
    p->rlim[11][0] = p->rlim[11][1] = (uint64_t)g_max_tasks / 2;  /* SIGPENDING */
    p->rlim[12][0] = p->rlim[12][1] = 819200;                     /* MSGQUEUE */
    p->rlim[13][0] = p->rlim[13][1] = 0;                          /* NICE */
    p->rlim[14][0] = p->rlim[14][1] = 0;                          /* RTPRIO */
}
/* RLIMIT_NPROC: tasks (threads included) of the caller's real user. */
int proc_nproc_exceeded(void) {
    proc_t *p = proc_current();
    if (!p || p->cred.euid == 0) return 0;
    uint64_t n = 0;
    for (int i = 0; i < MAX_THREADS; i++) if (g_threads[i] && g_threads[i]->proc && g_threads[i]->proc->cred.uid == p->cred.uid) n++;
    return n >= p->rlim[6][0];
}
/* getrlimit/setrlimit/prlimit64 on process `p` (0 = the caller). */
long proc_rlimit(proc_t *p, int res, const uint64_t *nv, uint64_t *ov) {
    if (!p) p = proc_current();
    if (!p || res < 0 || res >= NRLIM) return -22;
    if (ov) { ov[0] = p->rlim[res][0]; ov[1] = p->rlim[res][1]; }
    if (!nv) return 0;
    if (nv[0] > nv[1]) return -22;
    int root = cred_cur()->euid == 0;
    if (nv[1] > p->rlim[res][1] && !root) return -1;              /* raising a hard limit: CAP_SYS_RESOURCE */
    if (res == 7 && nv[1] > NR_OPEN) return -1;                   /* fs.nr_open */
    p->rlim[res][0] = nv[0]; p->rlim[res][1] = nv[1];
    return 0;
}
extern void *task_thread(void);
extern int   task_current(void);
extern void  task_exit_current(void *mm);
static inline uint64_t irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

thread_t *thread_current(void) { return (thread_t *)task_thread(); }
proc_t   *proc_current(void) { thread_t *t = thread_current(); return t ? t->proc : 0; }
thread_t *thread_iter(int idx) { return (idx >= 0 && idx < MAX_THREADS) ? g_threads[idx] : 0; }
void thread_account_tick(void *thread, int user) {
    thread_t *t = thread;
    if (user) t->utime++; else t->stime++;
}
/* Total CPU time: exited threads plus the live ones. */
void proc_times(proc_t *p, uint64_t *ut, uint64_t *st) {
    uint64_t u = p->utime, s = p->stime;
    for (int i = 0; i < MAX_THREADS; i++)
        if (g_threads[i] && g_threads[i]->proc == p) { u += g_threads[i]->utime; s += g_threads[i]->stime; }
    *ut = u; *st = s;
}
/* The executable of process `pid` (for the window server): 1 if found. */
int proc_exe_of(int pid, char *out, int max) {
    proc_t *p = proc_by_pid(pid);
    if (!p || !p->exe[0]) return 0;
    int i = 0; for (; p->exe[i] && i < max - 1; i++) out[i] = p->exe[i];
    out[i] = 0;
    return 1;
}
void proc_set_exec_info(proc_t *p, const exec_info_t *ei) {
    for (int i = 0; i < 256; i++) p->exe[i] = ei->exe[i];
    for (int i = 0; i < ei->cmdline_len; i++) p->cmdline[i] = ei->cmdline[i];
    p->cmdline_len = ei->cmdline_len;
}
proc_t   *proc_iter(int idx) { return (idx >= 0 && idx < MAX_PROCS) ? g_procs[idx] : 0; }
struct mm *proc_mm(proc_t *p) { return p ? p->mm : 0; }
void     *thread_mm(void *th) { thread_t *t = th; return (t && t->proc) ? t->proc->mm : 0; }
int proc_alive(int pid) { proc_t *p = proc_by_pid(pid); return p && p->state == P_RUN; }
proc_t *proc_by_pid(int pid) {
    for (int i = 0; i < MAX_PROCS; i++) if (g_procs[i] && g_procs[i]->pid == pid) return g_procs[i];
    return 0;
}
static thread_t *thread_by_tid(int tid) {
    for (int i = 0; i < MAX_THREADS; i++) if (g_threads[i] && g_threads[i]->tid == tid) return g_threads[i];
    return 0;
}

proc_t *proc_alloc(proc_t *parent) {
    uint64_t d = irqsave();
    int slot = -1;
    for (int i = 0; i < MAX_PROCS; i++) if (!g_procs[i]) { slot = i; break; }
    irqrest(d);
    if (slot < 0) return 0;
    proc_t *p = kmalloc(sizeof(proc_t));
    if (!p) return 0;
    for (uint64_t i = 0; i < sizeof *p; i++) ((uint8_t *)p)[i] = 0;
    p->state = P_RUN;
    p->pid = alloc_pid();
    p->umask = 022;
    { extern volatile uint64_t g_ticks; p->start_tick = g_ticks; }
    if (parent) {
        for (int i = 0; i < 256; i++) p->exe[i] = parent->exe[i];
        for (int i = 0; i < parent->cmdline_len; i++) p->cmdline[i] = parent->cmdline[i];
        p->cmdline_len = parent->cmdline_len;
        p->ppid = parent->pid; p->pgid = parent->pgid; p->sid = parent->sid;
        p->tty = parent->tty;
        for (int i = 0; i < 256; i++) p->cwd[i] = parent->cwd[i];
        for (int i = 0; i < 32; i++) p->name[i] = parent->name[i];
        for (int i = 0; i < NSIG; i++) p->sigact[i] = parent->sigact[i];
        p->umask = parent->umask; p->nice = parent->nice; p->cred = parent->cred; p->persona = parent->persona;
        for (int i = 0; i < NRLIM; i++) { p->rlim[i][0] = parent->rlim[i][0]; p->rlim[i][1] = parent->rlim[i][1]; }
        ns_inherit(p, parent);
        if (parent->ns.pid_children && parent->ns.pid_children != p->ns.pid) {   /* after unshare(CLONE_NEWPID) */
            pidns_t *n = parent->ns.pid_children;
            n->refs++;
            if (p->ns.pid) p->ns.pid->refs--;                 /* inherited reference; the parent keeps it alive */
            p->ns.pid = n;
        }
    } else {
        rlim_defaults(p);
        p->pgid = p->pid; p->sid = p->pid;
        p->cwd[0] = '/';
        p->cap_eff = p->cap_prm = (1ull << 41) - 1;          /* kernel-started: root until exec says otherwise */
    }
    ns_assign_pid(p);
    g_procs[slot] = p;
    return p;
}

/* The first thread of a process takes the process id as its tid. */
thread_t *thread_alloc(proc_t *p) {
    thread_t *t = kmalloc(sizeof(thread_t));
    if (!t) return 0;
    for (uint64_t i = 0; i < sizeof *t; i++) ((uint8_t *)t)[i] = 0;
    uint64_t d = irqsave();
    int slot = -1;
    for (int i = 0; i < MAX_THREADS; i++) if (!g_threads[i]) { slot = i; break; }
    if (slot < 0) { irqrest(d); kfree(t); return 0; }
    t->proc = p; t->task = -1;
    t->tid = p->nthreads ? alloc_pid() : p->pid;
    t->nstid = p->ns.pid ? (p->nthreads ? ns_assign_tid(p, t->tid) : p->nspid) : 0;
    p->nthreads++;
    g_threads[slot] = t;
    irqrest(d);
    return t;
}
static void thread_free(thread_t *t) {
    extern void seccomp_release(thread_t *);
    seccomp_release(t);
    uint64_t d = irqsave();
    for (int i = 0; i < MAX_THREADS; i++) if (g_threads[i] == t) g_threads[i] = 0;
    irqrest(d);
    kfree(t);
}
void thread_set_task(thread_t *t, int task) { if (t) t->task = task; }
void thread_discard(thread_t *t) { if (t) thread_free(t); }   /* a thread that never ran (fork failed) */

/* Exactly one caller wins a zombie: two threads of a process waiting at the
 * same time (or a waiter and the orphan reaper) would otherwise both free it. */
int proc_claim_zombie(proc_t *z) {
    uint64_t d = irqsave();
    int won = z->state == P_ZOMBIE;
    if (won) z->state = P_REAPED;
    irqrest(d);
    return won;
}
void proc_free(proc_t *p) {
    ns_release(p);
    uint64_t d = irqsave();
    for (int i = 0; i < MAX_PROCS; i++) if (g_procs[i] == p) g_procs[i] = 0;
    irqrest(d);
    kfree(p);
}

/* ── Signals ───────────────────────────────────────────────────────────── */
/* default action: 0 ignore, 1 terminate, 2 terminate + core, 3 stop (unsupported → ignore) */
static int sig_default(int sig) {
    switch (sig) {
    case 17: case 18: case 23: case 28: return 0;            /* CHLD CONT URG WINCH */
    case 19: case 20: case 21: case 22: return 3;            /* STOP TSTP TTIN TTOU  */
    case 3: case 4: case 5: case 6: case 7: case 8: case 11: case 31: return 2;
    }
    return 1;
}
#define UNBLOCKABLE (SIGBIT(9) | SIGBIT(19))

int proc_kill(int pid, int sig) {
    proc_t *p = proc_by_pid(pid);
    if (!p || p->state != P_RUN) return -3;                  /* -ESRCH */
    if (sig < 0 || sig >= NSIG) return -22;
    if (!sig) return 0;
    uint64_t d = irqsave();
    if (sig == 9) { p->group_exit = 1; p->exit_code = (int)(0x80000000u | 9); }
    else p->sig_pending |= SIGBIT(sig);
    irqrest(d);
    task_wake_all();                                          /* interrupt blocking waits */
    return 0;
}
int thread_kill(int tid, int sig) {
    thread_t *t = thread_by_tid(tid);
    if (!t) return -3;
    if (sig < 0 || sig >= NSIG) return -22;
    if (!sig) return 0;
    if (sig == 9) return proc_kill(t->proc->pid, 9);
    uint64_t d = irqsave(); t->sig_pending |= SIGBIT(sig); irqrest(d);
    task_wake_all();
    return 0;
}
void proc_signal_group(int pgid, int sig) {
    for (int i = 0; i < MAX_PROCS; i++)
        if (g_procs[i] && g_procs[i]->state == P_RUN && g_procs[i]->pgid == pgid) proc_kill(g_procs[i]->pid, sig);
}

/* Lowest deliverable signal that would actually do something (0 = none). */
static int next_signal(thread_t *t, int *from_thread) {
    proc_t *p = t->proc;
    uint64_t set = (p->sig_pending | t->sig_pending) & ~(t->sigmask & ~UNBLOCKABLE);
    while (set) {
        int sig = __builtin_ctzll(set) + 1;
        uint64_t bit = SIGBIT(sig);
        set &= ~bit;
        ksigaction_t *a = &p->sigact[sig];
        int dflt = sig_default(sig);
        if (a->handler == SIG_IGN || (a->handler == SIG_DFL && (dflt == 0 || dflt == 3))) {
            p->sig_pending &= ~bit; t->sig_pending &= ~bit;   /* discard */
            continue;
        }
        *from_thread = (t->sig_pending & bit) != 0;
        return sig;
    }
    return 0;
}
int signal_pending(void) {
    thread_t *t = thread_current();
    if (!t) return 0;
    if (t->proc->group_exit) return 1;
    uint64_t d = irqsave(); int ft; int s = next_signal(t, &ft); irqrest(d);
    return s != 0;
}

/* Linux/arm64 rt_sigframe: siginfo (128) + ucontext; mcontext at uc+176 with
 * an fpsimd_context record (magic 0x46508001, 528 bytes) in __reserved. */
#define UC_OFF      128
#define UC_SIGMASK  40
#define MC_OFF      176
#define MC_RESERVED (MC_OFF + 288)
#define FRAME_SZ    (128 + 4560)
#define SIGRETURN_TRAMPOLINE 0x0000007FFFFFE000ull   /* "mov x8,#139; svc #0" page */
static uint64_t g_tramp_pa;

static int setup_frame(uint64_t *f, thread_t *t, int sig, ksigaction_t *a) {
    uint64_t base = (f[31] - FRAME_SZ) & ~15ull;
    uint8_t *b = (uint8_t *)(uintptr_t)base;
    vma_t *v = vma_find(t->proc->mm, base);
    if (!v || !vma_find(t->proc->mm, f[31] - 1)) return 0;    /* stack overflow */
    for (uint64_t i = 0; i < FRAME_SZ; i += 8) *(uint64_t *)(b + i) = 0;
    *(int32_t *)(b + 0) = sig;                                /* si_signo           */
    if (sig == 31) { extern void seccomp_siginfo(thread_t *, uint8_t *); seccomp_siginfo(t, b); }   /* SIGSYS */
    uint8_t *uc = b + UC_OFF;
    *(uint64_t *)(uc + UC_SIGMASK) = t->has_saved_mask ? t->saved_mask : t->sigmask;
    t->has_saved_mask = 0;
    uint8_t *mc = uc + MC_OFF;
    for (int i = 0; i < 31; i++) *(uint64_t *)(mc + 8 + i * 8) = f[i];
    *(uint64_t *)(mc + 256) = f[31];                          /* sp     */
    *(uint64_t *)(mc + 264) = f[32];                          /* pc     */
    *(uint64_t *)(mc + 272) = f[33];                          /* pstate */
    uint8_t *fp = uc + MC_RESERVED;
    *(uint32_t *)(fp + 0) = 0x46508001; *(uint32_t *)(fp + 4) = 528;
    *(uint32_t *)(fp + 8) = (uint32_t)f[98]; *(uint32_t *)(fp + 12) = (uint32_t)f[99];
    for (int i = 0; i < 64; i++) *(uint64_t *)(fp + 16 + i * 8) = f[34 + i];
    /* terminator record (zeroes) follows */
    t->sigmask |= a->mask;
    if (!(a->flags & SA_NODEFER)) t->sigmask |= SIGBIT(sig);
    t->sigmask &= ~UNBLOCKABLE;
    uint64_t handler = a->handler;
    if (a->flags & SA_RESETHAND) { a->handler = SIG_DFL; a->flags &= ~(uint64_t)SA_SIGINFO; }
    f[0] = (uint64_t)sig;
    f[1] = base;                                              /* &siginfo  */
    f[2] = base + UC_OFF;                                     /* &ucontext */
    f[29] = 0;
    f[30] = (a->flags & SA_RESTORER) && a->restorer ? a->restorer : SIGRETURN_TRAMPOLINE;
    f[31] = base;
    f[32] = handler;
    f[33] = 0;                                                /* EL0t      */
    return 1;
}

/* rt_sigreturn: restores the context saved by setup_frame (sp = frame). */
long signal_return(uint64_t *f) {
    thread_t *t = thread_current();
    uint8_t *b = (uint8_t *)(uintptr_t)f[31];
    uint8_t *uc = b + UC_OFF, *mc = uc + MC_OFF;
    for (int i = 0; i < 31; i++) f[i] = *(uint64_t *)(mc + 8 + i * 8);
    f[31] = *(uint64_t *)(mc + 256);
    f[32] = *(uint64_t *)(mc + 264);
    f[33] = *(uint64_t *)(mc + 272) & 0xF0000000ull;          /* flags only, EL0t */
    uint8_t *fp = uc + MC_RESERVED;
    if (*(uint32_t *)fp == 0x46508001) {
        f[98] = *(uint32_t *)(fp + 8); f[99] = *(uint32_t *)(fp + 12);
        for (int i = 0; i < 64; i++) f[34 + i] = *(uint64_t *)(fp + 16 + i * 8);
    }
    t->sigmask = *(uint64_t *)(uc + UC_SIGMASK) & ~UNBLOCKABLE;
    t->in_syscall = 0;
    return (long)f[0];
}

/* ── Exit ──────────────────────────────────────────────────────────────── */
extern void wm_task_exited(int tid);
extern long futex_wake(uint64_t uaddr, int n);

/* Reaps (frees) zombies nobody will wait for (orphans, kernel-spawned). */
static void reap_orphans(void) {
    for (int i = 0; i < MAX_PROCS; i++) {
        proc_t *z = g_procs[i];
        if (z && z->state == P_ZOMBIE && (z->ppid == 0 || !proc_by_pid(z->ppid)) && proc_claim_zombie(z)) proc_free(z);
    }
}

/* Last thread gone: the process becomes a zombie; returns its mm to free. */
static mm_t *finalize_process(proc_t *p, int code) {
    extern void wm_proc_exited(int);
    wm_proc_exited(p->pid);
    fdtab_free(p->fds); p->fds = 0;
    extern void plock_release_pid(int);
    plock_release_pid(p->pid);                                /* its record locks */
    for (int i = 0; i < MAX_PROCS; i++) if (g_procs[i] && g_procs[i]->ppid == p->pid) g_procs[i]->ppid = 0;
    mm_t *m = p->mm;
    p->mm = 0;
    if (code & 0x80000000) p->status = code & 0xFF;           /* killed by a signal (+0x80 core) */
    else p->status = (code & 0xFF) << 8;
    int ppid = p->ppid;
    /* Once a zombie, the parent may free p at any moment (wait4, or reap_orphans
     * below): this thread lets go of it in the same step, so that nothing — the
     * scheduler looking up its address space included — follows t->proc again. */
    thread_t *self = thread_current();
    uint64_t d = irqsave();
    if (self && self->proc == p) self->proc = 0;
    p->state = P_ZOMBIE;
    irqrest(d);
    if (ppid) proc_kill(ppid, 17);                            /* SIGCHLD */
    reap_orphans();
    return m;
}

void thread_exit(int code) {
    thread_t *t = thread_current();
    wm_task_exited(task_current());
    { extern void mm_lock_drop(int); mm_lock_drop(task_current()); }
    if (!t) task_exit_current(0);
    proc_t *p = t->proc;
    if (t->clear_tid) {                                       /* CLONE_CHILD_CLEARTID */
        vma_t *v = vma_find(p->mm, t->clear_tid);
        if (v) { *(volatile int32_t *)(uintptr_t)t->clear_tid = 0; futex_wake(t->clear_tid, 1); }
    }
    uint64_t d = irqsave();
    p->utime += t->utime; p->stime += t->stime;           /* keep its CPU time */
    t->utime = t->stime = 0;
    int last = --p->nthreads == 0;
    irqrest(d);
    mm_t *m = 0;
    if (last) m = finalize_process(p, p->group_exit ? p->exit_code : code);
    extern void task_detach_thread(void);
    task_detach_thread();                                     /* the task stops naming t before t goes */
    thread_free(t);
    task_exit_current(m);
}

/* exit_group / fatal signal: every thread of the process exits. */
void proc_exit(int code, const char *why) {
    proc_t *p = proc_current();
    if (why && p && !p->death_reported) { p->death_reported = 1; vga_print("\n["); vga_print(why); vga_print("]\n"); }
    if (p && !p->group_exit) { p->group_exit = 1; p->exit_code = code; }
    thread_exit(code);
}

static void exit_trampoline(void) {
    __asm__ volatile("msr daifclr, #3" ::: "memory");
    proc_t *p = proc_current();
    int code = p ? p->exit_code : 0;
    if (p && !p->death_reported && (code & 0x80000000) && (code & 0x7F) != 2 && (code & 0x7F) != 9 &&
        (code & 0x7F) != 15 && (code & 0x7F) != 1) {                /* once per process, not per thread */
        p->death_reported = 1;
        vga_print((code & 0x80) ? "\n[Segmentation fault (core dumped)" : "\n[Terminated");
        char b[16]; int v = p->pid, k = 0; do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v);
        char o[40]; int n = 0; o[n++] = ':'; o[n++] = ' '; while (k) o[n++] = b[--k]; o[n++] = ' '; o[n] = 0;
        vga_print(o); vga_print(p->name); vga_print(" sig "); o[0] = (char)('0' + (code & 0x7F) / 10); o[1] = (char)('0' + (code & 0x7F) % 10); o[2] = 0; vga_print(o);
        vga_print("]\n");
    }
    thread_exit(code);
}
static uint64_t redirect_exit(uint64_t *f, uint64_t sp) {
    f[32] = (uint64_t)(uintptr_t)exit_trampoline;
    f[33] = 0x5;                                              /* EL1h, IRQs on */
    return sp;
}

/* Called on every return to EL0 (after syscalls and interrupts): handles a
 * group exit, fatal default actions, SA_RESTART and handler delivery. */
uint64_t proc_on_return(uint64_t sp) {
    uint64_t *f = (uint64_t *)(uintptr_t)sp;
    if ((f[33] & 0xF) != 0) return sp;                        /* returning to EL1 */
    thread_t *t = thread_current();
    if (!t) return sp;
    proc_t *p = t->proc;
    if (p->group_exit) return redirect_exit(f, sp);
    int from_thread, sig = next_signal(t, &from_thread);
    int was_syscall = t->in_syscall; t->in_syscall = 0;
    if (!sig) return sp;
    if (from_thread) t->sig_pending &= ~SIGBIT(sig); else p->sig_pending &= ~SIGBIT(sig);
    ksigaction_t *a = &p->sigact[sig];
    if (a->handler == SIG_DFL) {                              /* terminating default */
        p->group_exit = 1;
        p->exit_code = (int)(0x80000000u | (uint32_t)sig | (sig_default(sig) == 2 ? 0x80u : 0u));
        return redirect_exit(f, sp);
    }
    /* SA_RESTART, except for calls Linux never restarts (sleeps, poll/select,
     * sigsuspend): those always return EINTR to the program. */
    long nr = t->sys_nr;
    int never = nr == 101 || nr == 115 || nr == 72 || nr == 73 || nr == 133 || nr == 22;
    if (was_syscall && (int64_t)f[0] == -4 && (a->flags & SA_RESTART) && !never) {
        f[0] = t->sys_x0; f[32] -= 4;                         /* re-issue the svc */
    }
    if (!setup_frame(f, t, sig, a)) {
        p->group_exit = 1; p->exit_code = (int)(0x80000000u | 11u | 0x80u);
        return redirect_exit(f, sp);
    }
    return sp;
}

/* ── Futexes ───────────────────────────────────────────────────────────────
 * A waiter registers (address space, address, bitset) and sleeps on its own
 * flag; FUTEX_WAKE sets the flag of matching waiters and wakes exactly those
 * tasks.  The value check and the registration happen with interrupts
 * masked (one CPU), so a wake-up between them cannot be lost. */
typedef struct { void *mm; uint64_t uaddr; thread_t *t; uint32_t bitset; volatile int woken; } fwait_t;

#define MAX_FW 1024
static fwait_t g_fw[MAX_FW];
extern volatile uint64_t g_ticks;
extern void task_sleep_ticks(uint64_t);

static long futex_wake_bits(uint64_t uaddr, int n, uint32_t bits) {
    void *mm = proc_current() ? proc_current()->mm : 0;
    int woke = 0;
    uint64_t d = irqsave();
    for (int i = 0; i < MAX_FW && woke < n; i++)
        if (g_fw[i].t && !g_fw[i].woken && g_fw[i].mm == mm && g_fw[i].uaddr == uaddr && (g_fw[i].bitset & bits)) {
            g_fw[i].woken = 1; woke++;
            task_wake(g_fw[i].t->task);                       /* only this waiter */
        }
    irqrest(d);
    return woke;
}
long futex_wake(uint64_t uaddr, int n) { return futex_wake_bits(uaddr, n, ~0u); }
static long futex_requeue(uint64_t uaddr, int nwake, uint64_t uaddr2, int nmove, int check, int32_t val3) {
    void *mm = proc_current()->mm;
    int woke = 0, moved = 0;
    uint64_t d = irqsave();
    if (check && *(volatile int32_t *)(uintptr_t)uaddr != val3) { irqrest(d); return -11; }
    for (int i = 0; i < MAX_FW; i++) {
        if (!g_fw[i].t || g_fw[i].woken || g_fw[i].mm != mm || g_fw[i].uaddr != uaddr) continue;
        if (woke < nwake) { g_fw[i].woken = 1; woke++; task_wake(g_fw[i].t->task); }
        else if (moved < nmove) { g_fw[i].uaddr = uaddr2; moved++; }
    }
    irqrest(d);
    return woke + moved;
}
/* FUTEX_WAKE_OP: *uaddr2 = op(old, oparg); wake uaddr; if cmp(old, cmparg), wake uaddr2. */
static long futex_wake_op(uint64_t uaddr, int n, uint64_t uaddr2, int n2, uint32_t enc) {
    int op = (enc >> 28) & 7, cmp = (enc >> 24) & 15;
    int32_t oparg = (int32_t)(enc << 8) >> 20, cmparg = (int32_t)(enc << 20) >> 20;   /* 12-bit signed */
    if ((enc >> 31) & 1) oparg = 1 << (oparg & 31);                                  /* OPARG_SHIFT */
    uint64_t d = irqsave();
    volatile int32_t *p = (volatile int32_t *)(uintptr_t)uaddr2;
    int32_t old = *p, nv = old;
    switch (op) { case 0: nv = oparg; break; case 1: nv = old + oparg; break; case 2: nv = old | oparg; break;
                  case 3: nv = old & ~oparg; break; case 4: nv = old ^ oparg; break; default: irqrest(d); return -38; }
    *p = nv;
    irqrest(d);
    int hit;
    switch (cmp) { case 0: hit = old == cmparg; break; case 1: hit = old != cmparg; break; case 2: hit = old < cmparg; break;
                   case 3: hit = old <= cmparg; break; case 4: hit = old > cmparg; break; case 5: hit = old >= cmparg; break;
                   default: return -38; }
    long w = futex_wake(uaddr, n);
    if (hit) w += futex_wake(uaddr2, n2);
    return w;
}
static long futex_wait(uint64_t uaddr, int32_t val, uint64_t deadline, uint32_t bitset) {
    thread_t *t = thread_current();
    if (!bitset) return -22;
    uint64_t d = irqsave();
    if (*(volatile int32_t *)(uintptr_t)uaddr != val) { irqrest(d); return -11; }   /* -EAGAIN */
    int slot = -1;
    for (int i = 0; i < MAX_FW; i++) if (!g_fw[i].t) { slot = i; break; }
    if (slot < 0) { irqrest(d); return -12; }
    g_fw[slot].mm = t->proc->mm; g_fw[slot].uaddr = uaddr; g_fw[slot].bitset = bitset;
    g_fw[slot].woken = 0; g_fw[slot].t = t;
    irqrest(d);
    long rc = 0;
    for (;;) {
        if (g_fw[slot].woken) break;
        if (signal_pending()) { rc = -4; break; }
        if (deadline && g_ticks >= deadline) { rc = -110; break; }     /* -ETIMEDOUT */
        task_wait_private(&g_fw[slot].woken, deadline);
    }
    d = irqsave(); g_fw[slot].t = 0; irqrest(d);
    return rc;
}
/* Timeouts: FUTEX_WAIT takes a relative time; WAIT_BITSET an absolute one on
 * CLOCK_MONOTONIC, or CLOCK_REALTIME with FUTEX_CLOCK_REALTIME — the same
 * clocks clock_gettime() reports. */
extern uint64_t clock_realtime_s(void);
static uint64_t futex_deadline(const int64_t *ts, int absolute, int realtime) {
    uint64_t c, fq; __asm__ volatile("mrs %0, cntvct_el0; mrs %1, cntfrq_el0" : "=r"(c), "=r"(fq));
    if (ts[0] < 0 || ts[1] < 0) return g_ticks + 1;
    uint64_t want = (uint64_t)ts[0] * 1000000000ull + (uint64_t)ts[1], rel;
    if (!absolute) rel = want;
    else {
        uint64_t mono = (c / fq) * 1000000000ull + (c % fq) * 1000000000ull / fq;
        extern uint64_t clock_realtime_ns(void);
        uint64_t now = realtime ? clock_realtime_ns() : mono;
        rel = want > now ? want - now : 0;
    }
    uint64_t ticks = (rel + 9999999ull) / 10000000ull;              /* 10 ms ticks, rounded up */
    return g_ticks + (ticks ? ticks : 1);
}
long sys_futex(uint64_t uaddr, int op, int32_t val, const int64_t *ts, uint64_t uaddr2, int32_t val3) {
    int cmd = op & 0x7F, realtime = (op & 256) != 0;
    switch (cmd) {
    case 0: case 9: {                                                    /* WAIT, WAIT_BITSET */
        uint64_t deadline = ts ? futex_deadline(ts, cmd == 9, realtime) : 0;
        return futex_wait(uaddr, val, deadline, cmd == 9 ? (uint32_t)val3 : ~0u);
    }
    case 1: return futex_wake(uaddr, val);                               /* WAKE */
    case 10: return val3 ? futex_wake_bits(uaddr, val, (uint32_t)val3) : -22;   /* WAKE_BITSET */
    case 3: return futex_requeue(uaddr, val, uaddr2, (int)(uintptr_t)ts, 0, 0);   /* REQUEUE */
    case 4: return futex_requeue(uaddr, val, uaddr2, (int)(uintptr_t)ts, 1, val3); /* CMP_REQUEUE */
    case 5: return futex_wake_op(uaddr, val, uaddr2, (int)(uintptr_t)ts, (uint32_t)val3);   /* WAKE_OP */
    }
    return -38;
}

/* ── sigreturn trampoline page (for handlers without SA_RESTORER) ──────── */
static void tramp_init(void) {
    if (g_tramp_pa) return;
    g_tramp_pa = pmm_alloc_page();
    uint32_t *c = P2V(g_tramp_pa);
    for (int i = 0; i < 1024; i++) c[i] = 0xd503201f;        /* nop */
    c[0] = 0xd2801168;                                        /* mov x8, #139 */
    c[1] = 0xd4000001;                                        /* svc #0       */
    __asm__ volatile("dc cvau, %0; dsb ish; ic iallu; dsb ish; isb" :: "r"(c) : "memory");
}
void mm_map_trampoline(mm_t *m) {
    tramp_init();
    if (!vma_add_full(m, SIGRETURN_TRAMPOLINE, SIGRETURN_TRAMPOLINE + PAGE, VMA_PHYS, g_tramp_pa, 0, 5, 0)) return;
    map_page(m, SIGRETURN_TRAMPOLINE, g_tramp_pa, PTE_RO);
}

int proc_current_pid(void) { proc_t *p = proc_current(); return p ? p->pid : 0; }
void thread_syscall_enter(uint64_t x0, long nr) { thread_t *t = thread_current(); if (t) { t->in_syscall = 1; t->sys_x0 = x0; t->sys_nr = nr; } }

/* Synchronous fault in user code: deliver to an installed, unblocked handler. */
static void klog_hex64(uint64_t v) {
    for (int i = 60; i >= 0; i -= 4) { int d = (int)((v >> i) & 15); klog_putc((uint32_t)(d < 10 ? '0' + d : 'a' + d - 10)); }
}
static void klog_dec(long v) { char b[24]; int k = 0; if (v < 0) { klog_putc('-'); v = -v; } do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) klog_putc((uint32_t)b[--k]); }
/* One kernel-log line per fault (the first few of each process): where a
 * program crashed is otherwise lost when it handles the signal itself. */
static void log_fault(thread_t *t, uint64_t sp, int sig) {
    if (t->proc->faults_logged >= 8) return;
    t->proc->faults_logged++;
    uint64_t esr, far; __asm__ volatile("mrs %0, esr_el1; mrs %1, far_el1" : "=r"(esr), "=r"(far));
    if (t->fault_esr) { esr = t->fault_esr; far = t->fault_far; t->fault_esr = 0; }   /* noted at entry */
    uint64_t pc = ((uint64_t *)(uintptr_t)sp)[32];
    uint32_t ec = (uint32_t)(esr >> 26);
    uart("[fault] pid "); klog_dec(t->proc->pid); uart(" tid "); klog_dec(t->tid);
    uart(" sig "); klog_dec(sig); uart(" pc="); klog_hex64(pc);
    uart(" far="); klog_hex64(far); uart(" esr="); klog_hex64(esr);
    if (ec != 0x20 && ec != 0x21) {                      /* the pc page is mapped: show the insn */
        uint64_t *pte = pte_of(t->proc->mm, pc & ~(PAGE - 1), 0);
        if (pte && (*pte & PTE_VALID)) { uart(" insn="); klog_hex64(*(volatile uint32_t *)(uintptr_t)pc); }
    }
    uart(" "); uart(t->proc->name);
    if (t->proc->mm) {                                            /* the code (and its caller): library + offset */
        mm_t *m = t->proc->mm;
        uint64_t chain[8]; int nc = 0;
        chain[nc++] = pc; chain[nc++] = ((uint64_t *)(uintptr_t)sp)[30];
        uint64_t fp = ((uint64_t *)(uintptr_t)sp)[29];        /* frame records: [fp] = caller's fp, [fp+8] = lr */
        while (nc < 8 && fp && !(fp & 7)) {
            vma_t *sv = vma_find(m, fp);
            uint64_t *pte = sv ? pte_of(m, fp & ~(PAGE - 1), 0) : 0;
            if (!pte || !(*pte & PTE_VALID) || !vma_find(m, fp + 15)) break;
            uint64_t nfp = *(volatile uint64_t *)(uintptr_t)fp, ret = *(volatile uint64_t *)(uintptr_t)(fp + 8);
            if (ret) chain[nc++] = ret;
            if (nfp <= fp) break;
            fp = nfp;
        }
        for (int k = 0; k < nc; k++) {
            uint64_t a = chain[k];
            vma_t *pv = vma_find(m, a);
            if (!pv || !pv->name) continue;
            uint64_t base = pv->start - (pv->kind == VMA_FILE ? pv->pa : 0);
            for (int i = 0; i < m->nvma; i++)                     /* the lowest mapping of that file */
                if (m->vma[i].name == pv->name && m->vma[i].kind == VMA_FILE && m->vma[i].start - m->vma[i].pa < base) base = m->vma[i].start - m->vma[i].pa;
            uart(k ? " < " : " in "); uart(g_vma_names[pv->name - 1]); uart("+"); klog_hex64(a - base);
        }
    }
    vma_t *v = t->proc->mm ? vma_find(t->proc->mm, far) : 0;      /* what the address belongs to */
    if (v) {
        static const char *kinds[] = { "?", "anon", "phys", "shm", "file" };
        uart(" vma="); klog_hex64(v->start); uart("-"); klog_hex64(v->end); uart(" "); uart(kinds[v->kind & 7]);
        uart(v->prot & 1 ? " r" : " -"); uart(v->prot & 2 ? "w" : "-"); uart(v->prot & 4 ? "x" : "-");
        uart(v->shared ? "s" : "p");
        if (v->name) { uart(" "); uart(g_vma_names[v->name - 1]); }
    } else if (t->proc->mm) {                                    /* the neighbours: what went missing? */
        mm_t *m = t->proc->mm; vma_t *lo = 0, *hi = 0;
        for (int i = 0; i < m->nvma; i++) {
            if (m->vma[i].end <= far && (!lo || m->vma[i].end > lo->end)) lo = &m->vma[i];
            if (m->vma[i].start > far && (!hi || m->vma[i].start < hi->start)) hi = &m->vma[i];
        }
        uart(" (no vma; below ");
        if (lo) { klog_hex64(lo->start); uart("-"); klog_hex64(lo->end); uart(" k"); klog_dec(lo->kind); uart(" p"); klog_dec(lo->prot); }
        uart(", above ");
        if (hi) { klog_hex64(hi->start); uart("-"); klog_hex64(hi->end); uart(" k"); klog_dec(hi->kind); uart(" p"); klog_dec(hi->prot); }
        uart(", nvma "); klog_dec(m->nvma); uart(")");
        uint64_t *pte = pte_of(m, far & ~(PAGE - 1), 0);
        if (pte) { uart(" pte="); klog_hex64(*pte); }
    }
    uart("\n");
}
/* irq.c: the abort about to be handled (handling may wait for the mm lock, and
 * other tasks then overwrite ESR_EL1/FAR_EL1). */
void thread_note_fault(uint64_t far, uint64_t esr) {
    thread_t *t = thread_current();
    if (t) { t->fault_far = far; t->fault_esr = esr; }
}
int proc_fault_signal(uint64_t sp, int sig) {
    thread_t *t = thread_current();
    if (!t) return 0;
    log_fault(t, sp, sig);
    ksigaction_t *a = &t->proc->sigact[sig];
    if (a->handler <= SIG_IGN || (t->sigmask & SIGBIT(sig))) return 0;
    t->sig_pending |= SIGBIT(sig);
    (void)sp;
    return 1;
}

/* ── mm_lock ──────────────────────────────────────────────────────────────
 * One task at a time changes or reads an address space's VMAs (Linux's
 * mmap_lock, exclusive): threads of a process share it, syscalls are
 * preemptible, so two mmap() could pick the same free range and a page fault
 * could read the VMA array while another thread reallocates it.  Recursive for
 * its owner (a fault inside a syscall that holds it).  Order: mm, then fs. */
extern int task_current(void);
extern void task_yield(void);
void lock_wait_report(const char *what, int me, int owner, uint64_t spins);
void mm_lock(mm_t *m) {
    if (!m) return;
    int me = task_current();
    for (uint64_t spins = 0;; spins++) {
        uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");
        if (m->lock_owner == me || m->lock_owner < 0) { m->lock_owner = me; m->lock_depth++; __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); return; }
        int owner = m->lock_owner;
        __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
        if (spins && !(spins & 0xFFFF)) lock_wait_report("mm", me, owner, spins);
        task_yield();
    }
}
static void uart_num(int v) { char b[12]; int k = 0; if (v < 0) { klog_putc('-'); v = -v; } do { b[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) klog_putc((uint8_t)b[--k]); }
int task_pid_of(int task) {
    for (int i = 0; i < MAX_THREADS; i++) { thread_t *t = g_threads[i]; if (t && t->task == task) return t->proc ? t->proc->pid : -1; }
    return 0;
}
/* A task that has waited very long for a lock: who holds it (diagnostics). */
void lock_wait_report(const char *what, int me, int owner, uint64_t spins) {
    static int reports;
    if (reports++ > 40) return;
    uart("[lock] "); uart(what); uart(": task "); uart_num(me); uart(" (pid "); uart_num(task_pid_of(me));
    uart(") waits for task "); uart_num(owner); uart(" (pid "); uart_num(task_pid_of(owner));
    uart("), "); uart_num((int)(spins >> 10)); uart("k tries\n");
}
void mm_unlock(mm_t *m) {
    if (!m) return;
    uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");
    if (--m->lock_depth <= 0) { m->lock_depth = 0; m->lock_owner = -1; }
    __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
}
/* A syscall abandoned by a fault on a user buffer (uaccess_fault), or a thread
 * exiting: whatever hold it had on its address space goes with it. */
void mm_lock_drop(int me) {
    mm_t *m = task_mm();
    if (!m) return;
    uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory");
    if (m->lock_owner == me) { m->lock_owner = -1; m->lock_depth = 0; }
    __asm__ volatile("msr daif, %0" :: "r"(d) : "memory");
}
/* A syscall that must check and then map atomically (mmap with hints). */
void mm_lock_current(void) { mm_lock(task_mm()); }
void mm_unlock_current(void) { mm_unlock(task_mm()); }
/* every abort comes here first, kernel ones too: only user addresses take the lock */
int proc_handle_fault(uint64_t far, uint64_t esr) {
    if (far >= USER_TOP) return 0;
    mm_t *m_ = task_mm(); if (!m_) return 0;
    mm_lock(m_); int r_ = proc_handle_fault_nl(far, esr); mm_unlock(m_); return r_;
}
uint64_t proc_brk(uint64_t want) { mm_t *m_ = task_mm(); mm_lock(m_); uint64_t r_ = proc_brk_nl(want); mm_unlock(m_); return r_; }
int user_range_state(uint64_t a, uint64_t len) { mm_t *m_ = task_mm(); mm_lock(m_); int r_ = user_range_state_nl(a, len); mm_unlock(m_); return r_; }
void *user_mmap_file(uint64_t addr, uint64_t len, int flags, int prot, void *vn, uint64_t off, int shared) { mm_t *m_ = task_mm(); mm_lock(m_); void *r_ = user_mmap_file_nl(addr, len, flags, prot, vn, off, shared); mm_unlock(m_); return r_; }
long user_mprotect(uint64_t addr, uint64_t len, int prot) { mm_t *m_ = task_mm(); mm_lock(m_); long r_ = user_mprotect_nl(addr, len, prot); mm_unlock(m_); return r_; }
long user_mincore(uint64_t addr, uint64_t len, uint8_t *vec) { mm_t *m_ = task_mm(); mm_lock(m_); long r_ = user_mincore_nl(addr, len, vec); mm_unlock(m_); return r_; }
long user_msync(uint64_t addr, uint64_t len) { mm_t *m_ = task_mm(); mm_lock(m_); long r_ = user_msync_nl(addr, len); mm_unlock(m_); return r_; }
void *user_mmap_shm_prot(uint64_t addr, uint64_t len, int flags, void *obj, uint64_t off, int prot) { mm_t *m_ = task_mm(); mm_lock(m_); void *r_ = user_mmap_shm_prot_nl(addr, len, flags, obj, off, prot); mm_unlock(m_); return r_; }
void *user_shm_object_at(uint64_t addr, uint64_t *len) { mm_t *m_ = task_mm(); mm_lock(m_); void *r_ = user_shm_object_at_nl(addr, len); mm_unlock(m_); return r_; }
long user_mremap(uint64_t old, uint64_t olen, uint64_t nlen, int flags) { mm_t *m_ = task_mm(); mm_lock(m_); long r_ = user_mremap_nl(old, olen, nlen, flags); mm_unlock(m_); return r_; }
long user_madvise(uint64_t addr, uint64_t len, int advice) { mm_t *m_ = task_mm(); mm_lock(m_); long r_ = user_madvise_nl(addr, len, advice); mm_unlock(m_); return r_; }
void mm_name_range(uint64_t start, uint64_t end, const char *path) { mm_t *m_ = task_mm(); mm_lock(m_); mm_name_range_nl(start, end, path); mm_unlock(m_); }
void *user_mmap_prot(uint64_t addr, uint64_t len, int flags, int prot) { mm_t *m_ = task_mm(); mm_lock(m_); void *r_ = user_mmap_prot_nl(addr, len, flags, prot); mm_unlock(m_); return r_; }
void user_munmap(void *addr, uint64_t len) { mm_t *m_ = task_mm(); mm_lock(m_); user_munmap_nl(addr, len); mm_unlock(m_); }
mm_t *mm_clone(mm_t *src) { mm_lock(src); mm_t *r_ = mm_clone_nl(src); mm_unlock(src); return r_; }
uint64_t proc_map_phys(uint64_t pa, uint64_t len) { mm_t *m_ = task_mm(); mm_lock(m_); uint64_t r_ = proc_map_phys_nl(pa, len); mm_unlock(m_); return r_; }
void proc_unmap_phys(uint64_t pa) { mm_t *m_ = task_mm(); mm_lock(m_); proc_unmap_phys_nl(pa); mm_unlock(m_); }
/* /proc reads another process's VMAs: under that address space's lock */
uint64_t mm_rss_pages(mm_t *m) { mm_lock(m); uint64_t r_ = mm_rss_pages_nl(m); mm_unlock(m); return r_; }
int mm_vma_get(mm_t *m, int i, uint64_t *start, uint64_t *end, int *kind, const char **name) { mm_lock(m); int r_ = mm_vma_get_nl(m, i, start, end, kind, name); mm_unlock(m); return r_; }
uint64_t mm_vsize(mm_t *m) { mm_lock(m); uint64_t r_ = mm_vsize_nl(m); mm_unlock(m); return r_; }
