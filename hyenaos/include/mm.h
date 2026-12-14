#ifndef MM_H
#define MM_H
#include <stdint.h>

/* ── Traduzioni indirizzo virtuale ↔ fisico (higher-half) ───────────────────
 *
 * Layout dello spazio virtuale:
 *   • Metà bassa  (0 .. 0x00007FFFFFFFFFFF) — SPAZIO UTENTE (indirizzi standard).
 *   • Direct map  (DIRECTMAP_BASE ..)       — tutta la RAM fisica, p2v(p)=p+base.
 *   • Kernel image (KERNEL_VMA ..)          — codice/dati del kernel (-mcmodel=kernel).
 *
 * Convenzione (stile Linux): il PMM restituisce puntatori del DIRECT MAP (già
 * dereferenziabili dal kernel).  Il FISICO di un puntatore si ottiene con v2p()
 * e serve solo per: entry delle page table e indirizzi dati all'hardware (DMA).
 */
#define KERNEL_VMA      0xFFFFFFFF80000000ULL
#define DIRECTMAP_BASE  0xFFFF800000000000ULL

/* fisico → puntatore direct-map (dereferenziabile) */
static inline void *p2v(uint64_t p) {
    return (void *)(uintptr_t)(p + DIRECTMAP_BASE);
}

/* puntatore → fisico (direct map, kernel image, o già fisico) */
static inline uint64_t v2p(const void *v) {
    uint64_t a = (uint64_t)(uintptr_t)v;
    if (a >= KERNEL_VMA)     return a - KERNEL_VMA;      /* kernel image        */
    if (a >= DIRECTMAP_BASE) return a - DIRECTMAP_BASE;  /* direct map          */
    return a;                                            /* già fisico (raro)   */
}

#endif /* MM_H */
