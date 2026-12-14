#pragma once
#include <stdint.h>

/* ── Address-space layout (x86-64) ──────────────────────────────────────────
 *
 * Design ispirato ai veri OS (Linux/OSDev): il kernel mantiene un "direct map"
 * di TUTTA la RAM fisica e lo spazio utente è nettamente separato.  HyenaOS usa
 * un identity map (direct map a offset 0) nella metà bassa canonica:
 *
 *   Kernel direct map: PML4[0]  → 0 .. (RAM fisica), 2 MB huge pages, dinamico.
 *                      Bootstrap 0–1 GB in boot.asm; esteso a tutta la RAM
 *                      rilevata da vmm_extend_identity_map() dopo pmm_init.
 *                      Condiviso (stessa PDPT) da ogni PML4 → visibile ovunque.
 *   User space:        PML4[1] (512 GB virtuale in su), mai toccato dal direct
 *                      map (che resta in PML4[0], ≤ 512 GB) → nessuna collisione
 *                      fino a 512 GB di RAM.  Separazione utente/kernel come nei
 *                      veri OS, senza rilinkare il kernel in higher-half.
 *
 * Stack:    [VMM_USER_STACK_BASE, VMM_USER_STACK_TOP)  — 4 KB page
 * ELF code: [VMM_USER_ELF_BASE,  ...)                  — mapped by elf_load
 * Heap:     [VMM_USER_HEAP_BASE, ...)                   — grows via sys_brk    */
#define VMM_USER_BASE        0x40000000ULL   /* 1.00 GB — PML4[0], metà bassa  */
#define VMM_USER_STACK_BASE  0x40000000ULL   /* 1.00 GB                        */
#define VMM_USER_STACK_TOP   0x40001000ULL   /* 1.00 GB + 4 KB                 */
#define VMM_USER_ELF_BASE    0x60000000ULL   /* 1.50 GB (indirizzi standard,   */
#define VMM_USER_HEAP_BASE   0x80000000ULL   /* 2.00 GB  small code model)     */
#define VMM_USER_END         0x100000000ULL  /* tetto validazione (4 GB)       */

/* vmm_create_user_space: crea una PML4 con il direct map kernel condiviso e
 * mappa una pagina di stack utente a VMM_USER_STACK_BASE → stack_phys.
 * Returns PML4 pointer or NULL on OOM.                                       */
uint64_t *vmm_create_user_space(uint64_t stack_phys);

/* vmm_alloc_pml4: alloca una PML4 con il direct map kernel condiviso (PML4[0]
 * → PDPT di boot).  Nessuna pagina utente mappata.  NULL su OOM.            */
uint64_t *vmm_alloc_pml4(void);

/* vmm_clone_pml4: deep-copy dello spazio utente (PML4[1]) da parent_pml4; il
 * direct map kernel (PML4[0]) è condiviso.  Ritorna la PML4 figlia o NULL.   */
uint64_t *vmm_clone_pml4(uint64_t *parent_pml4);

/* vmm_free_pml4: libera lo spazio UTENTE (PML4[0..255]) — page table e frame —
 * e la PML4 stessa.  I mapping kernel condivisi (PML4[256] direct map,
 * PML4[511] codice) NON vengono toccati.  `pml4` è un puntatore direct-map.   */
void vmm_free_pml4(uint64_t *pml4);

/* vmm_cow_fault: risolve una #PF di scrittura su pagina copy-on-write nell'AS
 * corrente. Ritorna 1 se gestita (ripetere l'accesso), 0 se fault reale.       */
int vmm_cow_fault(uint64_t vaddr);

/* vmm_extend_identity_map: estende il direct map kernel (PML4[0]) da 1 GB fino
 * a coprire `top_phys` byte di RAM fisica, allocando PDT da PMM e riempiendole
 * di huge page da 2 MB.  Chiamato una volta dopo pmm_init.  Ricarica CR3.     */
void vmm_extend_identity_map(uint64_t top_phys);

/* vmm_split_hugepage: split a 2 MB huge-page PDT entry into 512 × 4 KB PTEs.
 * Required before vmm_map_page can be used within an identity-mapped region.
 * Returns 0 on success, -1 on OOM.                                          */
int vmm_split_hugepage(uint64_t *pdt, uint32_t idx);

/* vmm_map_page_linux: like vmm_map_page but auto-splits huge pages.
 * Used by the Linux ELF loader.                                              */
int vmm_map_page_linux(uint64_t *pml4, uint64_t virt, uint64_t phys,
                       uint64_t flags);

/* vmm_map_page: insert one 4 KB mapping into an existing PML4.
 *   virt  — virtual address (4 KB aligned)
 *   phys  — physical frame address (4 KB aligned)
 *   flags — page-table entry flags, e.g. 0x7 = P|RW|U/S
 * Intermediate tables are allocated from PMM as needed.
 * Returns 0 on success, -1 on OOM or if virt falls in a huge-page region. */
int vmm_map_page(uint64_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags);
