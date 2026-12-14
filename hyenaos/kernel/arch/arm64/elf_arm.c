/* elf_arm.c — loader minimale di ELF64 AArch64 (M-ARM.5).
 * Copia i segmenti PT_LOAD al loro indirizzo virtuale (il programma utente è
 * linkato a 0x8000_0000, blocco già mappato Normal + EL0) e ritorna l'entry.
 * Il blob ELF è embeddato nell'immagine del kernel (vedi user_blob.S). */
#include <stdint.h>

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type, e_machine;
    uint32_t e_version;
    uint64_t e_entry, e_phoff, e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type, p_flags;
    uint64_t p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64_Phdr;

#define PT_LOAD 1

uint64_t arm64_elf_load(const void *elf) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)elf;
    const uint8_t *base  = (const uint8_t *)elf;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff);

    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD) continue;
        uint8_t       *dst = (uint8_t *)(uintptr_t)ph[i].p_vaddr;
        const uint8_t *src = base + ph[i].p_offset;
        uint64_t f = ph[i].p_filesz, m = ph[i].p_memsz;
        for (uint64_t k = 0; k < f; k++) dst[k] = src[k];   /* segmento */
        for (uint64_t k = f; k < m; k++) dst[k] = 0;         /* .bss     */
    }

    /* Abbiamo scritto codice in memoria dati: rendi coerente la I-cache. */
    __asm__ volatile("dsb ish; ic iallu; dsb ish; isb" ::: "memory");
    return eh->e_entry;
}
