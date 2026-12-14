#include "../include/kmalloc.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include "../include/vmm.h"
#include <stdint.h>
#include <stddef.h>

/* ── Kernel heap contiguo (design moderno) ─────────────────────────────────
 *
 * Come i veri OS/allocatori (heap contiguo cresciuto on-demand, tipo sbrk +
 * dlmalloc), il kernel heap è una REGIONE VIRTUALE CONTIGUA nel higher-half,
 * cresciuta mappando pagine.  I blocchi formano una lista doppia in ordine di
 * indirizzo: essendo fisicamente adiacenti, il coalescing (in entrambe le
 * direzioni) è SEMPRE corretto — a differenza del vecchio allocatore che
 * incollava frame PMM sparsi e poteva coalescere blocchi non contigui.
 *
 * La regione vive a KHEAP_BASE (pdpt_high[509] → condivisa via PML4[511],
 * presente sotto ogni CR3, mappata U/S=0 = solo kernel).  Grandi allocazioni
 * = semplicemente più pagine contigue, nessun caso speciale.                 */

extern char pml4_table[];   /* boot PML4 (.boot: VMA basso == fisico) */

#define KHEAP_BASE  0xFFFFFFFF40000000ULL   /* pdpt_high[509], 1 GB sotto il kernel */
#define KHEAP_MAX   0x40000000ULL           /* uno slot PDPT = 1 GB max          */
#define KHEAP_CHUNK 0x10000ULL              /* cresci ad almeno 64 KB per volta   */

typedef struct block {
    uint64_t      size;    /* byte di payload utilizzabili                     */
    struct block *prev;    /* blocco precedente in ordine di indirizzo (o NULL)*/
    struct block *next;    /* blocco successivo in ordine di indirizzo (o NULL)*/
    uint64_t      used;    /* 0 = libero, 1 = allocato (8 byte per allineamento)*/
} block_t;                 /* header 32 byte                                    */

static block_t *heap_head = NULL;             /* primo blocco                   */
static block_t *heap_tail = NULL;             /* ultimo blocco                  */
static uint64_t heap_brk  = KHEAP_BASE;       /* prossimo indirizzo non mappato */
static uint64_t n_frames  = 0;

/* Puntatore direct-map alla boot PML4 (accessibile sotto ogni CR3). */
static uint64_t *boot_pml4(void) {
    return (uint64_t *)p2v((uint64_t)(uintptr_t)pml4_table);
}

/* Mappa `bytes` (arrotondati a pagina) alla fine dell'heap, contigui.
 * Ritorna l'indirizzo virtuale di partenza, o 0 su OOM / heap pieno.          */
static uint64_t kheap_map(uint64_t bytes) {
    uint64_t pages = (bytes + 4095) / 4096;
    if (heap_brk + pages * 4096 > KHEAP_BASE + KHEAP_MAX) return 0;
    uint64_t start = heap_brk;
    uint64_t *pml4 = boot_pml4();
    for (uint64_t i = 0; i < pages; i++) {
        void *frame = pmm_alloc_frame();
        if (!frame) return 0;
        if (vmm_map_page(pml4, heap_brk, v2p(frame), 0x3) < 0)   /* P|RW, kernel */
            return 0;
        heap_brk += 4096;
        n_frames++;
    }
    return start;
}

/* Estende l'heap di almeno `min_payload` byte: mappa un nuovo chunk contiguo,
 * lo aggiunge come blocco libero in coda e lo fonde col precedente se libero.  */
static int heap_grow(uint64_t min_payload) {
    uint64_t need  = min_payload + sizeof(block_t);
    uint64_t chunk = need < KHEAP_CHUNK ? KHEAP_CHUNK : need;
    chunk = (chunk + 4095) & ~4095ULL;
    uint64_t start = kheap_map(chunk);
    if (!start) return 0;

    block_t *b = (block_t *)(uintptr_t)start;
    b->size = chunk - sizeof(block_t);
    b->used = 0;
    b->prev = heap_tail;
    b->next = NULL;
    if (heap_tail) heap_tail->next = b; else heap_head = b;
    heap_tail = b;

    /* Il nuovo blocco è contiguo al precedente: se è libero, fondili. */
    if (b->prev && !b->prev->used) {
        block_t *p = b->prev;
        p->size += sizeof(block_t) + b->size;
        p->next  = NULL;
        heap_tail = p;
    }
    return 1;
}

/* ── kmalloc ──────────────────────────────────────────────────────────────── */
void *kmalloc(uint64_t size) {
    if (size == 0) return NULL;
    size = (size + 7) & ~(uint64_t)7;              /* allinea a 8 byte */

    for (block_t *b = heap_head; b; b = b->next) {
        if (b->used || b->size < size) continue;

        /* Split se l'avanzo può ospitare un blocco utile. */
        if (b->size >= size + sizeof(block_t) + 8) {
            block_t *s = (block_t *)((uint8_t *)(b + 1) + size);
            s->size = b->size - size - sizeof(block_t);
            s->used = 0;
            s->prev = b;
            s->next = b->next;
            if (b->next) b->next->prev = s; else heap_tail = s;
            b->next = s;
            b->size = size;
        }
        b->used = 1;
        return b + 1;
    }

    /* Nessun blocco adatto → estendi l'heap e riprova. */
    if (!heap_grow(size)) return NULL;
    return kmalloc(size);
}

/* ── kfree ────────────────────────────────────────────────────────────────── */
void kfree(void *ptr) {
    if (!ptr) return;
    block_t *b = (block_t *)ptr - 1;
    b->used = 0;

    /* Coalesce col successivo (fisicamente adiacente). */
    if (b->next && !b->next->used) {
        block_t *n = b->next;
        b->size += sizeof(block_t) + n->size;
        b->next  = n->next;
        if (n->next) n->next->prev = b; else heap_tail = b;
    }
    /* Coalesce col precedente. */
    if (b->prev && !b->prev->used) {
        block_t *p = b->prev;
        p->size += sizeof(block_t) + b->size;
        p->next  = b->next;
        if (b->next) b->next->prev = p; else heap_tail = p;
    }
}

/* ── Statistiche ──────────────────────────────────────────────────────────── */
uint64_t kmalloc_bytes_used(void) {
    uint64_t n = 0;
    for (block_t *b = heap_head; b; b = b->next) if (b->used) n += b->size;
    return n;
}

uint64_t kmalloc_bytes_free(void) {
    uint64_t n = 0;
    for (block_t *b = heap_head; b; b = b->next) if (!b->used) n += b->size;
    return n;
}

uint64_t kmalloc_nframes(void) { return n_frames; }

/* ── krealloc (usato da stb_image) ─────────────────────────────────────────── */
void *krealloc_malloc(uint64_t sz) { return kmalloc(sz); }
void  krealloc_free(void *p)       { kfree(p); }

void *krealloc(void *ptr, uint64_t newsize) {
    if (!ptr) return kmalloc(newsize);
    if (newsize == 0) { kfree(ptr); return NULL; }

    block_t *b = (block_t *)ptr - 1;
    uint64_t old_size = b->size;
    if (newsize <= old_size) return ptr;          /* entra già */

    void *newp = kmalloc(newsize);
    if (!newp) return NULL;
    uint8_t *s = (uint8_t *)ptr, *d = (uint8_t *)newp;
    for (uint64_t i = 0; i < old_size; i++) d[i] = s[i];
    kfree(ptr);
    return newp;
}
