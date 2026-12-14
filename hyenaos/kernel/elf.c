#include "../include/elf.h"
#include "../include/vmm.h"
#include "../include/pmm.h"
#include "../include/mm.h"
#include <stdint.h>

static void memcpy8(uint8_t *dst, const uint8_t *src, uint64_t n) {
    for (uint64_t i = 0; i < n; i++) dst[i] = src[i];
}

static void memzero8(uint8_t *dst, uint64_t n) {
    for (uint64_t i = 0; i < n; i++) dst[i] = 0;
}

/* ── elf_load ─────────────────────────────────────────────────────────────
 * Parse ELF64, build address space, return entry point.                  */
uint64_t elf_load(const uint8_t *data, uint64_t size, uint64_t **pml4_out,
                  int argc, const char * const *argv,
                  uint64_t *initial_rsp_out, uint64_t *argv_virt_out,
                  uint64_t *heap_brk_out) {
    if (size < sizeof(Elf64_Ehdr)) return 0;

    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)data;

    /* Validate header */
    if (*(const uint32_t *)eh->e_ident != ELF_MAGIC) return 0;
    if (eh->e_type    != ET_EXEC)   return 0;
    if (eh->e_machine != EM_X86_64) return 0;
    if (eh->e_phoff == 0 || eh->e_phnum == 0) return 0;

    /* Create bare address space (kernel huge page only) */
    uint64_t *pml4 = vmm_alloc_pml4();
    if (!pml4) return 0;

    /* Allocate and map user stack at VMM_USER_STACK_BASE */
    uint8_t *ustack = (uint8_t *)pmm_alloc_frame();
    if (!ustack) return 0;
    memzero8(ustack, 4096);

    /* ── Write argv strings + argv[] array into the top of the stack ──────
     * Layout (physical frame, written from top downward):
     *   [top] argv[argc-1] string ... argv[0] string   (null-terminated)
     *         (aligned to 8)
     *         argv[0] virt ptr, argv[1] virt ptr, ..., NULL  (argv array)
     *   [initial_rsp, 16-byte aligned]
     * rdi = argc, rsi = virtual addr of argv[] are passed via registers.   */
    uint8_t *wr = ustack + 4096;
    uint64_t str_virt[8];
    int ac = argc < 8 ? argc : 8;

    for (int i = ac - 1; i >= 0; i--) {
        const char *s = argv[i];
        int n = 0;
        while (s[n]) n++;
        n++;            /* include '\0' */
        wr -= n;
        for (int j = 0; j < n; j++) wr[j] = (uint8_t)s[j];
        str_virt[i] = VMM_USER_STACK_BASE + (uint64_t)(wr - ustack);
    }

    /* Align pointer down to 8 bytes */
    uint64_t off = (uint64_t)(wr - ustack) & ~(uint64_t)7;
    wr = ustack + off;

    /* Write argv[] array: ac pointers + NULL sentinel */
    wr -= (uint64_t)(ac + 1) * 8;
    uint64_t *arr = (uint64_t *)wr;
    for (int i = 0; i < ac; i++) arr[i] = str_virt[i];
    arr[ac] = 0;

    uint64_t argv_virt = VMM_USER_STACK_BASE + (uint64_t)((uint8_t *)arr - ustack);

    /* initial RSP: 16-byte aligned, just below the argv array */
    uint64_t rsp_off = ((uint64_t)((uint8_t *)arr - ustack)) & ~(uint64_t)15;
    uint64_t initial_rsp = VMM_USER_STACK_BASE + rsp_off;

    *initial_rsp_out = initial_rsp;
    *argv_virt_out   = argv_virt;

    if (vmm_map_page(pml4, VMM_USER_STACK_BASE, v2p(ustack), 0x7) < 0)
        return 0;

    /* Process PT_LOAD segments */
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (eh->e_phoff + (uint64_t)(i + 1) * eh->e_phentsize > size) break;

        const Elf64_Phdr *ph =
            (const Elf64_Phdr *)(data + eh->e_phoff +
                                 (uint64_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD) continue;

        uint64_t vaddr  = ph->p_vaddr;
        uint64_t filesz = ph->p_filesz;
        uint64_t memsz  = ph->p_memsz;
        uint64_t offset = ph->p_offset;
        uint64_t npages = (memsz + 4095) / 4096;

        for (uint64_t p = 0; p < npages; p++) {
            uint8_t *frame = (uint8_t *)pmm_alloc_frame();
            if (!frame) return 0;
            memzero8(frame, 4096);

            uint64_t page_vaddr  = vaddr  + p * 4096;
            uint64_t page_offset = p * 4096;

            /* Copy the file image bytes that fall on this page */
            if (page_offset < filesz) {
                uint64_t copy_src = offset + page_offset;
                uint64_t copy_len = filesz - page_offset;
                if (copy_len > 4096) copy_len = 4096;
                if (copy_src + copy_len <= size)
                    memcpy8(frame, data + copy_src, copy_len);
            }
            /* BSS tail is already zeroed by memzero8 above */

            if (vmm_map_page(pml4, page_vaddr, v2p(frame), 0x7) < 0)
                return 0;
        }
    }

    *pml4_out    = pml4;
    *heap_brk_out = VMM_USER_HEAP_BASE;
    return eh->e_entry;
}
