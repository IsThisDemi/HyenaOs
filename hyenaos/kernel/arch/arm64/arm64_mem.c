/* arm64_mem.c — physical memory and kernel heap for the ARM64 kernel.
 *
 * PMM: a bitmap of 4 KB frames covering all RAM reported by the device tree.
 * The kernel image (and the device tree below it) are reserved.  Frames are
 * handed out as physical addresses (pmm_alloc_page) or, for kernel users, as
 * linear-map virtual addresses (pmm_alloc_frames).
 *
 * Kernel heap: a first-fit allocator with O(1) two-way coalescing on a
 * contiguous region taken from the PMM at boot, with always-on corruption
 * checks (see below).  All entry points are IRQ-safe (single core).  A slab
 * allocator for small objects is part of docs/PLAN.md 1.2. */
#include <stdint.h>
#include "arm64.h"

typedef unsigned long size_t;
extern char _kernel_end[];

static inline uint64_t irq_save(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irq_restore(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

/* ── Physical frame allocator ──────────────────────────────────────────── */
#define MAX_RAM_GB 16
#define MAX_FRAMES (MAX_RAM_GB * 262144ull)
static uint64_t g_bitmap[MAX_FRAMES / 64];       /* 1 = used */
static uint16_t g_share[MAX_FRAMES];             /* extra owners (copy-on-write) */
static uint64_t g_ram_base, g_nframes, g_free, g_hint;

static inline int  bit_get(uint64_t i) { return (g_bitmap[i >> 6] >> (i & 63)) & 1; }
static inline void bit_set(uint64_t i) { g_bitmap[i >> 6] |= 1ull << (i & 63); }
static inline void bit_clr(uint64_t i) { g_bitmap[i >> 6] &= ~(1ull << (i & 63)); }

void pmm_init(uint64_t ram_base, uint64_t ram_size) {
    if (ram_size > MAX_RAM_GB * (1ull << 30)) ram_size = MAX_RAM_GB * (1ull << 30);
    g_ram_base = ram_base;
    g_nframes = ram_size / 4096;
    g_free = 0;
    /* the kernel image and the 2 MB below it (device tree, boot record) */
    uint64_t reserved_start = kernel_pa() - 0x200000ull, reserved_end = V2P(_kernel_end);
    for (uint64_t i = 0; i < g_nframes; i++) {
        uint64_t pa = ram_base + i * 4096;
        if (pa >= reserved_start && pa < reserved_end) bit_set(i);
        else { bit_clr(i); g_free++; }
    }
    g_hint = reserved_end > ram_base ? (reserved_end - ram_base) / 4096 : 0;
}

uint64_t pmm_free_count(void) { return g_free; }
uint64_t pmm_total_count(void) { return g_nframes; }
/* The page cache gives frames back when memory runs out (file.c). */
__attribute__((weak)) uint64_t pmm_reclaim(uint64_t want) { (void)want; return 0; }

static uint64_t alloc_contig(uint64_t n);
/* n physically contiguous frames; returns the physical address or 0. */
uint64_t pmm_alloc_contig(uint64_t n) {
    uint64_t pa = alloc_contig(n);
    if (!pa && pmm_reclaim(n + 256)) pa = alloc_contig(n);
    return pa;
}
static uint64_t alloc_contig(uint64_t n) {
    uint64_t d = irq_save();
    uint64_t run = 0, start = 0, pa = 0;
    for (uint64_t pass = 0; pass < 2 && !pa; pass++) {
        uint64_t from = pass ? 0 : g_hint;
        run = 0;
        for (uint64_t i = from; i < g_nframes; i++) {
            if (bit_get(i)) { run = 0; continue; }
            if (!run) start = i;
            if (++run == n) {
                for (uint64_t k = start; k < start + n; k++) bit_set(k);
                g_free -= n; g_hint = start + n;
                pa = g_ram_base + start * 4096;
                break;
            }
        }
    }
    irq_restore(d);
    return pa;
}
uint64_t pmm_alloc_page(void) { return pmm_alloc_contig(1); }
void pmm_free_contig(uint64_t pa, uint64_t n) {
    if (pa < g_ram_base) return;
    uint64_t d = irq_save();
    uint64_t i0 = (pa - g_ram_base) / 4096;
    for (uint64_t i = i0; i < i0 + n && i < g_nframes; i++) if (bit_get(i)) { bit_clr(i); g_free++; }
    if (i0 < g_hint) g_hint = i0;
    irq_restore(d);
}
void pmm_free_page(uint64_t pa) { pmm_free_contig(pa, 1); }

/* Copy-on-write sharing.  A frame starts with one owner; fork adds owners
 * with pmm_page_share() and every owner drops it with pmm_page_put(): the
 * last one frees it. */
static inline int frame_ix(uint64_t pa, uint64_t *i) {
    if (pa < g_ram_base) return 0;
    *i = (pa - g_ram_base) / 4096;
    return *i < g_nframes;
}
void pmm_page_share(uint64_t pa) {
    uint64_t i; if (!frame_ix(pa, &i)) return;
    uint64_t d = irq_save(); if (g_share[i] < 0xFFFF) g_share[i]++; irq_restore(d);
}
int pmm_page_shared(uint64_t pa) { uint64_t i; return frame_ix(pa, &i) ? g_share[i] != 0 : 0; }
void pmm_page_put(uint64_t pa) {
    uint64_t i; if (!frame_ix(pa, &i)) return;
    uint64_t d = irq_save();
    if (g_share[i]) { g_share[i]--; irq_restore(d); return; }
    irq_restore(d);
    pmm_free_contig(pa, 1);
}

/* Linear-map interface used by kernel subsystems (window buffers, …). */
void *pmm_alloc_frames(uint32_t n) { uint64_t pa = pmm_alloc_contig(n); return pa ? P2V(pa) : 0; }
void  pmm_free_frames(void *va, uint32_t n) { if (va) pmm_free_contig(V2P(va), n); }
void *pmm_alloc_frame(void) { return pmm_alloc_frames(1); }
void  pmm_free_frame(void *va) { pmm_free_frames(va, 1); }
uint64_t pmm_get_total(void) { return g_nframes; }
uint64_t pmm_get_free(void)  { return g_free; }
uint64_t pmm_max_phys(void)  { return g_ram_base + g_nframes * 4096; }
void     pmm_reserve(uint64_t base, uint64_t len) {
    for (uint64_t pa = base & ~4095ull; pa < base + len; pa += 4096)
        if (pa >= g_ram_base && (pa - g_ram_base) / 4096 < g_nframes) {
            uint64_t i = (pa - g_ram_base) / 4096;
            if (!bit_get(i)) { bit_set(i); g_free--; }
        }
}

/* ── Kernel heap ───────────────────────────────────────────────────────────
 * First fit over an address-ordered, doubly linked block list, so kfree
 * coalesces with both neighbours in O(1).
 *
 * Debugging (always on, like a lightweight KASAN/SLUB debug): every header
 * carries a magic number saying "in use" or "free" plus the code address of
 * the last kmalloc/kfree caller; a 16-byte red zone after each allocation
 * catches overflows; freed memory is filled with 0x6B so a use after free
 * reads an obvious 0x6b6b6b6b… pointer, and a write after free is found when
 * the block is handed out again.  Each report names the block, who allocated
 * or freed it and a backtrace of the current caller. */
#define MAG_USED  0xA110C8EDA110C8EDull
#define MAG_FREE  0xF4EEB10CF4EEB10Cull
#define POISON    0x6B
#define RZ_BYTE   0xCC
#define RZ        16
typedef struct blk {
    uint64_t size;                  /* payload bytes (a multiple of 16)          */
    uint64_t magic;                 /* MAG_USED / MAG_FREE                       */
    struct blk *next, *prev;        /* neighbours in address order               */
    uint64_t who;                   /* code address of the last kmalloc/kfree    */
    uint64_t req;                   /* bytes asked for (the red zone follows)    */
} blk_t;                            /* 48 bytes: payloads stay 16-byte aligned   */
static blk_t   *g_head;
static uint64_t g_heap_size, g_heap_used, g_heap_lo, g_heap_hi;
static int      g_heap_reports;

static void hput(const char *s) { while (*s) klog_putc((uint8_t)*s++); }
static void hhex(uint64_t v) {
    hput("0x"); for (int i = 60; i >= 0; i -= 4) klog_putc((uint8_t)"0123456789abcdef"[(v >> i) & 15]);
}
/* One report per problem (at most 16), with the caller's frame-pointer chain. */
static void heap_report(const char *what, blk_t *b, uint64_t caller) {
    if (g_heap_reports++ >= 16) return;
    hput("\n[kheap] "); hput(what); hput(": block "); hhex((uint64_t)(uintptr_t)b);
    hput(" size "); hhex(b->size); hput(" req "); hhex(b->req);
    hput("\n[kheap]   last kmalloc/kfree by "); hhex(b->who);
    hput("\n[kheap]   now by "); hhex(caller); hput(" <-");
    uint64_t *fp = __builtin_frame_address(0);
    for (int i = 0; i < 8 && fp && (uint64_t)(uintptr_t)fp >> 48 == 0xFFFF; i++) {
        hput(" "); hhex(fp[1]); fp = (uint64_t *)(uintptr_t)fp[0];
    }
    hput("\n");
}
static int in_heap(const void *p) { uint64_t a = (uint64_t)(uintptr_t)p; return a >= g_heap_lo && a < g_heap_hi; }
static void fill(void *p, uint8_t v, uint64_t n) { uint8_t *q = p; while (n--) *q++ = v; }
/* First offset in [0, n) not equal to v, or n. */
static uint64_t check(const void *p, uint8_t v, uint64_t n) {
    const uint8_t *q = p; uint64_t i = 0;
    while (i < n && ((uintptr_t)(q + i) & 7)) { if (q[i] != v) return i; i++; }
    uint64_t w = 0x0101010101010101ull * v;
    while (i + 8 <= n) { if (*(const uint64_t *)(q + i) != w) break; i += 8; }
    while (i < n) { if (q[i] != v) return i; i++; }
    return n;
}

void heap_init(uint64_t bytes) {
    uint64_t pa = pmm_alloc_contig(bytes / 4096);
    if (!pa) return;
    g_heap_size = bytes;
    g_head = (blk_t *)P2V(pa);
    g_heap_lo = (uint64_t)(uintptr_t)g_head; g_heap_hi = g_heap_lo + bytes;
    g_head->size = bytes - sizeof(blk_t);
    g_head->magic = MAG_FREE; g_head->who = 0; g_head->req = 0;
    g_head->next = g_head->prev = 0;
    fill(g_head + 1, POISON, g_head->size);
}

static void *kmalloc_unlocked(uint64_t req, uint64_t caller) {
    if (!g_head || !req) return 0;
    uint64_t size = (req + RZ + 15u) & ~15ul;
    for (blk_t *b = g_head; b; b = b->next) {
        if (b->magic != MAG_FREE) {
            if (b->magic != MAG_USED) {            /* a header was overwritten: stop here */
                heap_report("corrupted block header (overflow of the previous block?)", b->prev ? b->prev : b, caller);
                return 0;
            }
            continue;
        }
        if (b->size < size) continue;
        uint64_t bad = check(b + 1, POISON, size);
        if (bad < size) {                          /* written after it was freed */
            heap_report("write after free", b, caller);
            hput("[kheap]   at offset "); hhex(bad); hput("\n");
        }
        if (b->size >= size + sizeof(blk_t) + 32u) {   /* split */
            blk_t *nb = (blk_t *)((uint8_t *)(b + 1) + size);
            nb->size = b->size - size - sizeof(blk_t);
            nb->magic = MAG_FREE; nb->who = b->who; nb->req = 0;
            nb->next = b->next; nb->prev = b;
            if (b->next) b->next->prev = nb;
            b->size = size; b->next = nb;
        }
        b->magic = MAG_USED; b->who = caller; b->req = req;
        fill((uint8_t *)(b + 1) + req, RZ_BYTE, b->size - req);
        g_heap_used += b->size;
        return b + 1;
    }
    return 0;
}

/* Merges b with its following block (both free); the old header becomes poison. */
static void absorb_next(blk_t *b) {
    blk_t *n = b->next;
    b->size += sizeof(blk_t) + n->size;
    b->next = n->next;
    if (n->next) n->next->prev = b;
    fill(n, POISON, sizeof(blk_t));
}
static void kfree_unlocked(void *ptr, uint64_t caller) {
    if (!ptr) return;
    blk_t *b = (blk_t *)ptr - 1;
    if (!in_heap(b) || ((uintptr_t)ptr & 15)) { heap_report("kfree of a pointer outside the heap", b, caller); return; }
    if (b->magic == MAG_FREE) { heap_report("double kfree", b, caller); return; }
    if (b->magic != MAG_USED) { heap_report("kfree of a corrupted or interior pointer", b, caller); return; }
    uint64_t bad = check((uint8_t *)ptr + b->req, RZ_BYTE, b->size - b->req);
    if (bad < b->size - b->req) {
        heap_report("buffer overflow past the end of the block", b, caller);
        hput("[kheap]   at offset "); hhex(b->req + bad); hput("\n");
    }
    g_heap_used -= b->size;
    b->magic = MAG_FREE; b->who = caller; b->req = 0;
    fill(ptr, POISON, b->size);
    if (b->next && b->next->magic == MAG_FREE) absorb_next(b);
    if (b->prev && b->prev->magic == MAG_FREE) absorb_next(b->prev);
}

void *kmalloc(uint64_t size) {
    uint64_t caller = (uint64_t)(uintptr_t)__builtin_return_address(0);
    uint64_t d = irq_save();
    void *p = kmalloc_unlocked(size, caller);
    irq_restore(d);
    return p;
}
void kfree(void *ptr) {
    uint64_t caller = (uint64_t)(uintptr_t)__builtin_return_address(0);
    uint64_t d = irq_save();
    kfree_unlocked(ptr, caller);
    irq_restore(d);
}
void *krealloc(void *ptr, uint64_t newsize) {
    if (!ptr) return kmalloc(newsize);
    if (!newsize) { kfree(ptr); return 0; }
    blk_t *b = (blk_t *)ptr - 1;
    if (newsize <= b->req) return ptr;
    void *np = kmalloc(newsize);
    if (np) { uint8_t *dd = np, *s = ptr; for (uint64_t i = 0; i < b->req; i++) dd[i] = s[i]; kfree(ptr); }
    return np;
}
void    *krealloc_malloc(uint64_t sz) { return kmalloc(sz); }
void     krealloc_free(void *p)       { kfree(p); }
uint64_t kmalloc_bytes_used(void)     { return g_heap_used; }
uint64_t kmalloc_bytes_free(void)     { return g_heap_size - g_heap_used; }
uint64_t kmalloc_nframes(void)        { return g_heap_size / 4096u; }
