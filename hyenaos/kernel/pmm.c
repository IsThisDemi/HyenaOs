#include "../include/pmm.h"
#include "../include/multiboot2.h"
#include "../include/mm.h"   /* p2v/v2p: il PMM restituisce puntatori direct-map */
#include <stdint.h>
#include <stddef.h>

/*
 * Bitmap physical frame allocator.
 *
 * Supporta fino a 128 GB di RAM (32M frame da 4KB).
 * bitmap[i] bit b = 0 → frame (i*8+b) libero
 *                  = 1 → frame usato
 *
 * Il bitmap (4 MB) vive nel BSS — dimensionato per coprire qualsiasi macchina
 * consumer.  pmm_init() comincia marcando tutto come usato e poi libera solo
 * le regioni dichiarate disponibili dalla mappa Multiboot2 (che riflette anche
 * la RAM sopra i 4 GB, oltre il buco PCI/MMIO).
 */

#define MAX_FRAMES      (128UL * 1024 * 1024 * 1024 / PMM_FRAME_SIZE)  /* 32M */
#define BITMAP_BYTES    (MAX_FRAMES / 8)                                /* 4 MB */

static uint8_t  bitmap[BITMAP_BYTES];
static uint64_t total_frames = 0;
static uint64_t free_frames  = 0;
static uint64_t max_phys     = 0;   /* indirizzo fisico più alto disponibile */

/* Simboli di fine/inizio kernel definiti in linker.ld */
extern char kernel_phys_start[];
extern char kernel_phys_end[];

/* ── Operazioni sul bitmap ─────────────────────────────────────────────── */
static inline void bm_set(uint64_t f)   { bitmap[f >> 3] |=  (uint8_t)(1u << (f & 7)); }
static inline void bm_clear(uint64_t f) { bitmap[f >> 3] &= ~(uint8_t)(1u << (f & 7)); }
static inline int  bm_test(uint64_t f)  { return (bitmap[f >> 3] >> (f & 7)) & 1; }

/* ── Helpers interni ────────────────────────────────────────────────────── */

/* Marca [base, base+len) come usato */
static void mark_used(uint64_t base, uint64_t len) {
    uint64_t f_start = base / PMM_FRAME_SIZE;
    uint64_t f_end   = (base + len + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    for (uint64_t f = f_start; f < f_end && f < MAX_FRAMES; f++) {
        if (!bm_test(f)) {
            bm_set(f);
            if (free_frames) free_frames--;
        }
    }
}

/* Marca [base, base+len) come libero (solo frame interi dentro la regione) */
static void mark_free(uint64_t base, uint64_t len) {
    if (base + len > max_phys) max_phys = base + len;   /* traccia il top RAM */
    /* Allinea inizio al frame SUCCESSIVO, fine al frame PRECEDENTE */
    uint64_t f_start = (base + PMM_FRAME_SIZE - 1) / PMM_FRAME_SIZE;
    uint64_t f_end   = (base + len) / PMM_FRAME_SIZE;
    for (uint64_t f = f_start; f < f_end && f < MAX_FRAMES; f++) {
        if (bm_test(f)) {
            bm_clear(f);
            free_frames++;
            total_frames++;
        }
    }
}

/* ── pmm_init ─────────────────────────────────────────────────────────── */
void pmm_init(void *mbi) {
    /* 1. Marca tutto come usato */
    for (size_t i = 0; i < BITMAP_BYTES; i++)
        bitmap[i] = 0xFF;
    total_frames = 0;
    free_frames  = 0;
    max_phys     = 0;

    /* 2. Itera i tag Multiboot2 */
    mb2_tag_t *tag = (mb2_tag_t *)((uint8_t *)mbi + 8);

    while (tag->type != MB2_TAG_END) {
        if (tag->type == MB2_TAG_MMAP) {
            mb2_mmap_tag_t *mmap = (mb2_mmap_tag_t *)tag;
            uint32_t n_entries = (mmap->size - 16) / mmap->entry_size;

            for (uint32_t i = 0; i < n_entries; i++) {
                mb2_mmap_entry_t *e = (mb2_mmap_entry_t *)
                    ((uint8_t *)mmap->entries + (uint64_t)i * mmap->entry_size);

                if (e->type == MB2_MMAP_AVAILABLE)
                    mark_free(e->base_addr, e->length);
            }
        }
        /* Tag successivo: allineato a 8 byte */
        uintptr_t next = (uintptr_t)tag + tag->size;
        tag = (mb2_tag_t *)((next + 7) & ~7UL);
    }

    /* 3. Riserva il primo MB (BIOS, VGA, ROM, IVT…) */
    mark_used(0, 0x100000);

    /* 4. Riserva il kernel stesso */
    uint64_t ks = (uint64_t)kernel_phys_start;
    uint64_t ke = (uint64_t)kernel_phys_end;
    mark_used(ks, ke - ks);
}

/* ── pmm_reserve ───────────────────────────────────────────────────────── */
void pmm_reserve(uint64_t base, uint64_t len) {
    mark_used(base, len);
}

/* ── Allocazione / liberazione ─────────────────────────────────────────── */

void *pmm_alloc_frame(void) {
    for (uint64_t i = 0; i < BITMAP_BYTES; i++) {
        if (bitmap[i] == 0xFF) continue;        /* blocco pieno, salta */
        for (int b = 0; b < 8; b++) {
            if (!((bitmap[i] >> b) & 1)) {
                uint64_t frame = i * 8 + (uint64_t)b;
                bm_set(frame);
                free_frames--;
                return p2v(frame * PMM_FRAME_SIZE);
            }
        }
    }
    return NULL;    /* out of memory */
}

void pmm_free_frame(void *addr) {
    uint64_t frame = v2p(addr) / PMM_FRAME_SIZE;
    if (frame < MAX_FRAMES && bm_test(frame)) {
        bm_clear(frame);
        free_frames++;
    }
}

/* ── pmm_alloc_frames ─────────────────────────────────────────────────────
 * Allocate n physically contiguous frames.  Returns the physical address of
 * the first frame (identity-mapped, accessible directly in kernel space),
 * or NULL if no run of n free consecutive frames exists.                    */
void *pmm_alloc_frames(uint32_t n) {
    if (n == 0) return NULL;
    uint64_t run_start = 0, run_len = 0;
    for (uint64_t f = 0; f < MAX_FRAMES; f++) {
        if (!bm_test(f)) {
            if (run_len == 0) run_start = f;
            run_len++;
            if (run_len == (uint64_t)n) {
                for (uint64_t i = run_start; i < run_start + n; i++) {
                    bm_set(i);
                    if (free_frames) free_frames--;
                }
                return p2v(run_start * PMM_FRAME_SIZE);
            }
        } else {
            run_len = 0;
        }
    }
    return NULL;
}

/* ── pmm_free_frames ──────────────────────────────────────────────────────
 * Release n consecutive frames starting at addr (must match an earlier
 * pmm_alloc_frames call).                                                   */
void pmm_free_frames(void *addr, uint32_t n) {
    uint64_t start = v2p(addr) / PMM_FRAME_SIZE;
    for (uint64_t i = start; i < start + (uint64_t)n; i++) {
        if (i < MAX_FRAMES && bm_test(i)) {
            bm_clear(i);
            free_frames++;
        }
    }
}

uint64_t pmm_get_total(void) { return total_frames; }
uint64_t pmm_get_free(void)  { return free_frames;  }
uint64_t pmm_max_phys(void)  { return max_phys;     }
