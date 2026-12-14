#include "../include/vmm.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include <stdint.h>
#include <stddef.h>

/* ── VMM higher-half ────────────────────────────────────────────────────────
 * Il PMM restituisce puntatori del DIRECT MAP (dereferenziabili).  Le entry
 * delle page table contengono indirizzi FISICI: si scrivono con v2p(ptr) e si
 * seguono con p2v(entry & PG_MASK).                                           */

static void zero_frame(uint64_t *p) { for (int i = 0; i < 512; i++) p[i] = 0; }

/* PDPT di boot (boot.asm): VMA basso == fisico.  Condivise da ogni PML4. */
extern char pdpt_high[];    /* kernel image      (PML4[511]) */
extern char pdpt_dm[];      /* direct map RAM    (PML4[256]) */

#define PML4_KHI  511
#define PML4_DM   256
#define PG_MASK   0x000FFFFFFFFFF000ULL
#define BOOT_PHYS(sym)  ((uint64_t)(uintptr_t)(sym))   /* fisico di una tab. boot */
#define BOOT_PTR(sym)   ((uint64_t *)p2v(BOOT_PHYS(sym)))

/* ── Copy-on-write (CoW) ─────────────────────────────────────────────────────
 * Al fork le pagine utente NON vengono più copiate eagerly: parent e figlio
 * condividono i frame fisici, marcati read-only.  Bit software nelle PTE:
 *   PTE_SHARED (bit 9)  — il frame è condiviso e conteggiato in frame_ref[]
 *   PTE_COW    (bit 10) — la pagina era scrivibile → alla write-fault va copiata
 * Una pagina SHARED senza COW è read-only reale (scriverci è un errore).
 * frame_ref[fnum] = numero di riferimenti al frame condiviso (0 = non
 * condiviso / privato, implicitamente 1 riferimento).                          */
#define PTE_WRITE   0x2ULL
#define PTE_SHARED  (1ULL << 9)
#define PTE_COW     (1ULL << 10)
#define COW_MAX_FRAMES  (1UL * 1024 * 1024)   /* copre 4 GB di RAM; oltre → copia */
static uint8_t frame_ref[COW_MAX_FRAMES];

static inline void cow_share(uint64_t fnum) {
    if (fnum >= COW_MAX_FRAMES) return;
    if (frame_ref[fnum] == 0) frame_ref[fnum] = 2;   /* parent + 1 figlio */
    else if (frame_ref[fnum] < 255) frame_ref[fnum]++;
}
static inline void invlpg_addr(uint64_t v) {
    __asm__ volatile("invlpg (%0)" :: "r"(v) : "memory");
}

/* Mapping kernel condivisi (direct map + codice higher-half) in ogni PML4:
 * il kernel resta raggiungibile sotto qualsiasi CR3 (syscall/interrupt ring-3).
 * La metà bassa (PML4[0..255]) resta libera per lo spazio utente.             */
static void pml4_set_kernel(uint64_t *pml4) {
    pml4[PML4_DM]  = BOOT_PHYS(pdpt_dm)   | 0x7;   /* direct map RAM  */
    pml4[PML4_KHI] = BOOT_PHYS(pdpt_high) | 0x7;   /* codice/dati kernel */
}

/* ── vmm_create_user_space ────────────────────────────────────────────────
 * Nuova PML4 col direct map/kernel condiviso + una pagina di stack utente a
 * VMM_USER_STACK_BASE.  stack_phys = indirizzo FISICO del frame stack.        */
uint64_t *vmm_create_user_space(uint64_t stack_phys) {
    uint64_t *pml4 = (uint64_t *)pmm_alloc_frame();
    if (!pml4) return NULL;
    zero_frame(pml4);
    pml4_set_kernel(pml4);
    if (vmm_map_page(pml4, VMM_USER_STACK_BASE, stack_phys, 0x7) < 0)
        return NULL;
    return pml4;
}

/* ── vmm_alloc_pml4 ─────────────────────────────────────────────────────── */
uint64_t *vmm_alloc_pml4(void) {
    uint64_t *pml4 = (uint64_t *)pmm_alloc_frame();
    if (!pml4) return NULL;
    zero_frame(pml4);
    pml4_set_kernel(pml4);
    return pml4;
}

/* ── vmm_clone_pml4 ───────────────────────────────────────────────────────
 * Deep-copy dello spazio utente (metà bassa, PML4[idx utente]) da parent.     */
uint64_t *vmm_clone_pml4(uint64_t *parent_pml4) {
    uint64_t *child = vmm_alloc_pml4();
    if (!child) return (void *)0;
    uint64_t ui = (VMM_USER_BASE >> 39) & 0x1FF;   /* PML4 idx dello spazio utente */
    if (!(parent_pml4[ui] & 1)) return child;      /* nessuno spazio utente */

    uint64_t *ppdpt = (uint64_t *)p2v(parent_pml4[ui] & PG_MASK);
    uint64_t *cpdpt = (uint64_t *)pmm_alloc_frame();
    if (!cpdpt) return child;
    zero_frame(cpdpt);
    child[ui] = v2p(cpdpt) | 0x7;

    for (int pi = 0; pi < 512; pi++) {
        if (!(ppdpt[pi] & 1)) continue;
        uint64_t *ppdt = (uint64_t *)p2v(ppdpt[pi] & PG_MASK);
        uint64_t *cpdt = (uint64_t *)pmm_alloc_frame();
        if (!cpdt) return child;
        zero_frame(cpdt);
        cpdpt[pi] = v2p(cpdt) | 0x7;

        for (int di = 0; di < 512; di++) {
            if (!(ppdt[di] & 1)) continue;
            uint64_t *ppt = (uint64_t *)p2v(ppdt[di] & PG_MASK);
            uint64_t *cpt = (uint64_t *)pmm_alloc_frame();
            if (!cpt) return child;
            zero_frame(cpt);
            cpdt[di] = v2p(cpt) | 0x7;

            for (int ti = 0; ti < 512; ti++) {
                if (!(ppt[ti] & 1)) continue;
                uint64_t ppte = ppt[ti];
                uint64_t phys = ppte & PG_MASK;
                uint64_t fnum = phys / 4096;

                if (fnum < COW_MAX_FRAMES) {
                    /* CoW: condividi il frame invece di copiarlo. */
                    int writable = (ppte & PTE_WRITE) || (ppte & PTE_COW);
                    uint64_t nf = (ppte & 0xFFFULL) | PTE_SHARED;
                    if (writable) nf = (nf & ~PTE_WRITE) | PTE_COW;  /* RO + CoW */
                    cpt[ti] = phys | nf;
                    if (ppte != (phys | nf)) {
                        ppt[ti] = phys | nf;                 /* aggiorna anche il parent */
                        if (ppte & PTE_WRITE) {              /* tolto il write → flush TLB */
                            uint64_t va = ((uint64_t)ui << 39) | ((uint64_t)pi << 30) |
                                          ((uint64_t)di << 21) | ((uint64_t)ti << 12);
                            invlpg_addr(va);
                        }
                    }
                    cow_share(fnum);
                } else {
                    /* Frame oltre il range CoW: copia eager (fallback). */
                    uint8_t *pf = (uint8_t *)p2v(phys);
                    uint8_t *cf = (uint8_t *)pmm_alloc_frame();
                    if (!cf) return child;
                    for (int b = 0; b < 4096; b++) cf[b] = pf[b];
                    cpt[ti] = v2p(cf) | (ppte & 0xFFFULL);
                }
            }
        }
    }
    return child;
}

/* ── vmm_free_pml4 ─────────────────────────────────────────────────────────
 * Libera lo spazio utente (PML4[0..255]): frame foglia, PT, PDT, PDPT, e la
 * PML4.  Salta i mapping kernel condivisi (PML4[256] direct map, PML4[511]
 * codice) — sono le tabelle di boot, non vanno liberate.                     */
void vmm_free_pml4(uint64_t *pml4) {
    if (!pml4) return;
    for (int i4 = 0; i4 < 256; i4++) {           /* solo la metà bassa (utente) */
        if (!(pml4[i4] & 1)) continue;
        uint64_t *pdpt = (uint64_t *)p2v(pml4[i4] & PG_MASK);
        for (int i3 = 0; i3 < 512; i3++) {
            if (!(pdpt[i3] & 1) || (pdpt[i3] & (1u << 7))) continue;
            uint64_t *pdt = (uint64_t *)p2v(pdpt[i3] & PG_MASK);
            for (int i2 = 0; i2 < 512; i2++) {
                if (!(pdt[i2] & 1) || (pdt[i2] & (1u << 7))) continue;
                uint64_t *pt = (uint64_t *)p2v(pdt[i2] & PG_MASK);
                for (int i1 = 0; i1 < 512; i1++) {
                    if (!(pt[i1] & 1)) continue;
                    uint64_t phys = pt[i1] & PG_MASK;
                    uint64_t fnum = phys / 4096;
                    if ((pt[i1] & PTE_SHARED) && fnum < COW_MAX_FRAMES) {
                        /* Frame condiviso (CoW): libera solo all'ultimo riferimento. */
                        if (frame_ref[fnum] > 0) frame_ref[fnum]--;
                        if (frame_ref[fnum] == 0) pmm_free_frame(p2v(phys));
                    } else {
                        pmm_free_frame(p2v(phys));           /* frame utente privato */
                    }
                }
                pmm_free_frame(pt);
            }
            pmm_free_frame(pdt);
        }
        pmm_free_frame(pdpt);
    }
    pmm_free_frame(pml4);
}

/* ── vmm_cow_fault ───────────────────────────────────────────────────────────
 * Gestisce una #PF di SCRITTURA nell'address space corrente.  Ritorna 1 se era
 * una pagina copy-on-write ed è stata risolta (il chiamante ripete l'accesso),
 * 0 se non è una pagina CoW (fault reale → il chiamante termina il task).      */
int vmm_cow_fault(uint64_t vaddr) {
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    uint64_t *pml4 = (uint64_t *)p2v(cr3 & PG_MASK);
    uint64_t i4 = (vaddr >> 39) & 0x1FF, i3 = (vaddr >> 30) & 0x1FF;
    uint64_t i2 = (vaddr >> 21) & 0x1FF, i1 = (vaddr >> 12) & 0x1FF;

    if (!(pml4[i4] & 1)) return 0;
    uint64_t *pdpt = (uint64_t *)p2v(pml4[i4] & PG_MASK);
    if (!(pdpt[i3] & 1) || (pdpt[i3] & (1u << 7))) return 0;
    uint64_t *pdt = (uint64_t *)p2v(pdpt[i3] & PG_MASK);
    if (!(pdt[i2] & 1) || (pdt[i2] & (1u << 7))) return 0;
    uint64_t *pt = (uint64_t *)p2v(pdt[i2] & PG_MASK);

    uint64_t pte = pt[i1];
    if (!(pte & 1) || !(pte & PTE_COW)) return 0;   /* non è una pagina CoW */

    uint64_t phys = pte & PG_MASK;
    uint64_t fnum = phys / 4096;
    /* flag da mantenere: presenti tranne SHARED/COW, con WRITE riacceso. */
    uint64_t keep = ((pte & 0xFFFULL) & ~(PTE_SHARED | PTE_COW)) | PTE_WRITE;

    if (fnum >= COW_MAX_FRAMES || frame_ref[fnum] <= 1) {
        /* Ultimo (o unico) proprietario: rendi scrivibile in place, niente copia. */
        pt[i1] = phys | keep;
        if (fnum < COW_MAX_FRAMES) frame_ref[fnum] = 0;
    } else {
        /* Condiviso: copia in un frame nuovo e privatizza. */
        uint8_t *nf = (uint8_t *)pmm_alloc_frame();
        if (!nf) return 0;                          /* OOM → fault reale */
        uint8_t *of = (uint8_t *)p2v(phys);
        for (int b = 0; b < 4096; b++) nf[b] = of[b];
        frame_ref[fnum]--;
        pt[i1] = v2p(nf) | keep;
    }
    invlpg_addr(vaddr);
    return 1;
}

/* ── vmm_extend_identity_map ──────────────────────────────────────────────
 * Estende il DIRECT MAP (PML4[256] → pdpt_dm) da 1 GB (bootstrap) fino a
 * coprire top_phys byte di RAM, huge page da 2 MB.  Ricarica CR3.             */
void vmm_extend_identity_map(uint64_t top_phys) {
    uint64_t *pdpt = BOOT_PTR(pdpt_dm);
    uint64_t gb = (top_phys + 0x40000000ULL - 1) / 0x40000000ULL;   /* ceil GB */
    if (gb > 512) gb = 512;
    for (uint64_t g = 1; g < gb; g++) {          /* g=0 già mappato dal bootstrap */
        if (pdpt[g] & 1) continue;
        uint64_t *pdt = (uint64_t *)pmm_alloc_frame();
        if (!pdt) break;                          /* OOM: mappa quel che si può */
        for (int i = 0; i < 512; i++)
            pdt[i] = ((g * 0x40000000ULL) + ((uint64_t)i * 0x200000ULL)) | 0x87ULL;
        pdpt[g] = v2p(pdt) | 0x7;
    }
    uint64_t cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
    __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
}

/* ── vmm_split_hugepage ─────────────────────────────────────────────────── */
int vmm_split_hugepage(uint64_t *pdt, uint32_t idx) {
    uint64_t huge = pdt[idx];
    if (!(huge & (1u << 7))) return 0;   /* già un puntatore a PT */

    uint64_t *pt = (uint64_t *)pmm_alloc_frame();
    if (!pt) return -1;

    uint64_t base_phys = huge & ~0x1FFFFFULL;
    uint64_t flags     = (huge & 0xFFFULL) & ~(uint64_t)(1u << 7);
    for (int i = 0; i < 512; i++)
        pt[i] = (base_phys + (uint64_t)i * 4096) | flags;

    pdt[idx] = v2p(pt) | (flags & 0xFFFULL) | 0x7;
    return 0;
}

/* ── vmm_map_page_linux ─────────────────────────────────────────────────── */
int vmm_map_page_linux(uint64_t *pml4, uint64_t virt, uint64_t phys,
                       uint64_t flags) {
    uint64_t pml4x = (virt >> 39) & 0x1FF;
    uint64_t pdptx = (virt >> 30) & 0x1FF;
    uint64_t pdtx  = (virt >> 21) & 0x1FF;
    uint64_t ptx   = (virt >> 12) & 0x1FF;

    if (!(pml4[pml4x] & 1)) {
        uint64_t *t = (uint64_t *)pmm_alloc_frame();
        if (!t) return -1; zero_frame(t);
        pml4[pml4x] = v2p(t) | 0x7;
    }
    uint64_t *pdpt = (uint64_t *)p2v(pml4[pml4x] & PG_MASK);

    if (!(pdpt[pdptx] & 1)) {
        uint64_t *t = (uint64_t *)pmm_alloc_frame();
        if (!t) return -1; zero_frame(t);
        pdpt[pdptx] = v2p(t) | 0x7;
    }
    uint64_t *pdt = (uint64_t *)p2v(pdpt[pdptx] & PG_MASK);

    if (pdt[pdtx] & (1u << 7)) {
        if (vmm_split_hugepage(pdt, (uint32_t)pdtx) < 0) return -1;
    }

    if (!(pdt[pdtx] & 1)) {
        uint64_t *t = (uint64_t *)pmm_alloc_frame();
        if (!t) return -1; zero_frame(t);
        pdt[pdtx] = v2p(t) | 0x7;
    }
    uint64_t *pt = (uint64_t *)p2v(pdt[pdtx] & PG_MASK);
    pt[ptx] = phys | flags;
    /* Se stiamo modificando l'address space CORRENTE, invalida il TLB per virt.
     * Necessario quando si RImmappa una pagina già mappata (es. mmap MAP_FIXED
     * del dynamic linker): senza flush la CPU continuerebbe a usare la vecchia
     * traduzione → contenuto stale e fault intermittenti. */
    uint64_t cur_cr3;
    __asm__ volatile("mov %%cr3, %0" : "=r"(cur_cr3));
    if ((cur_cr3 & PG_MASK) == v2p(pml4))
        __asm__ volatile("invlpg (%0)" :: "r"(virt) : "memory");
    return 0;
}

/* ── vmm_map_page ─────────────────────────────────────────────────────────
 * Installa un mapping 4 KB virt → phys (phys = indirizzo FISICO).            */
int vmm_map_page(uint64_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t pml4x = (virt >> 39) & 0x1FF;
    uint64_t pdptx = (virt >> 30) & 0x1FF;
    uint64_t pdtx  = (virt >> 21) & 0x1FF;
    uint64_t ptx   = (virt >> 12) & 0x1FF;

    if (!(pml4[pml4x] & 1)) {
        uint64_t *t = (uint64_t *)pmm_alloc_frame();
        if (!t) return -1;
        zero_frame(t);
        pml4[pml4x] = v2p(t) | 0x7;
    }
    uint64_t *pdpt = (uint64_t *)p2v(pml4[pml4x] & PG_MASK);

    if (!(pdpt[pdptx] & 1)) {
        uint64_t *t = (uint64_t *)pmm_alloc_frame();
        if (!t) return -1;
        zero_frame(t);
        pdpt[pdptx] = v2p(t) | 0x7;
    }
    uint64_t *pdt = (uint64_t *)p2v(pdpt[pdptx] & PG_MASK);

    if (pdt[pdtx] & (1 << 7)) return -1;   /* rifiuta split di huge page */

    if (!(pdt[pdtx] & 1)) {
        uint64_t *t = (uint64_t *)pmm_alloc_frame();
        if (!t) return -1;
        zero_frame(t);
        pdt[pdtx] = v2p(t) | 0x7;
    }
    uint64_t *pt = (uint64_t *)p2v(pdt[pdtx] & PG_MASK);

    pt[ptx] = phys | flags;
    return 0;
}
