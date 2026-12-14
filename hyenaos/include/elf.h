#pragma once
#include <stdint.h>

/* Minimal ELF64 structures — only what the loader needs. */

#define ELF_MAGIC   0x464C457FU   /* 0x7f 'E' 'L' 'F' (little-endian u32) */
#define ET_EXEC     2
#define EM_X86_64   62
#define PT_LOAD     1

typedef struct {
    uint8_t  e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} __attribute__((packed)) Elf64_Phdr;

/* elf_load: parse an ELF64 executable from memory and build a user address
 * space for it.
 *
 *   data           — pointer to the raw ELF image (in kernel memory / initrd)
 *   size           — byte length of the image
 *   pml4_out       — on success, set to the new PML4 physical pointer
 *   argc           — argument count (>=1; argv[0] is the program name)
 *   argv           — argument strings (kernel virtual pointers)
 *   initial_rsp_out— virtual RSP to use when the task first runs
 *   argv_virt_out  — virtual address of the argv[] array in the user stack
 *
 * Returns the entry-point virtual address, or 0 on any error.
 *
 * The function:
 *   1. Validates the ELF header (magic, ET_EXEC, EM_X86_64).
 *   2. Calls vmm_alloc_pml4() to create a fresh address space with the
 *      kernel identity map (0–2 MB huge page).
 *   3. Allocates and maps a user stack at VMM_USER_STACK_BASE (0x400000).
 *      Writes argv strings + argv[] array at the top of the stack frame and
 *      computes initial_rsp (16-byte aligned, below the argv data).
 *   4. For every PT_LOAD segment: allocates 4 KB PMM frames, copies file
 *      data, zeroes BSS tail, and maps each frame via vmm_map_page().
 */
uint64_t elf_load(const uint8_t *data, uint64_t size, uint64_t **pml4_out,
                  int argc, const char * const *argv,
                  uint64_t *initial_rsp_out, uint64_t *argv_virt_out,
                  uint64_t *heap_brk_out);
