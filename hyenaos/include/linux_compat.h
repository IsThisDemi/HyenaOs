#pragma once
#include <stdint.h>

/* ── Linux ELF / syscall compatibility layer ─────────────────────────────── *
 *                                                                             *
 * Enables running static x86-64 Linux ELF binaries (compiled with musl-libc  *
 * --static or similar) directly on HyenaOS.                                  *
 *                                                                             *
 * Architecture:                                                               *
 *   • MSR_LSTAR → linux_syscall_entry (isr_stubs.asm)                        *
 *   • linux_syscall_c_handler() maps Linux syscall numbers to kernel prims    *
 *   • elf_load_linux() loads at native VAs using vmm_map_page_linux()         *
 * ──────────────────────────────────────────────────────────────────────────── */

/* Called once at boot to configure MSR_LSTAR, MSR_STAR, MSR_FMASK. */
void linux_compat_init(void);

/* Returns 1 if data[] is a static Linux x86-64 ELF binary.
 * Checks: ELF magic, ET_EXEC, EM_X86_64, EI_OSABI ∈ {0,3}, no PT_INTERP,
 * entry point < 0x60000000 (HyenaOS ELFs load at ≥ 0x60000000).             */
int elf_is_linux(const uint8_t *data, uint64_t size);

/* Load a static Linux ELF into a fresh address space.
 * Maps segments at their native p_vaddr using vmm_map_page_linux().
 * Sets up Linux-compatible stack layout: [argc][argv][NULL][envp=NULL][auxv].
 * Returns entry point or 0 on failure.                                        */
uint64_t elf_load_linux(const uint8_t *data, uint64_t size,
                        uint64_t **pml4_out,
                        int argc, const char * const *argv,
                        uint64_t *initial_rsp_out,
                        uint64_t *heap_brk_out);

/* C handler called from linux_syscall_entry asm stub.
 * Signature matches Linux x86-64 syscall ABI register mapping.               */
uint64_t linux_syscall_c_handler(uint64_t nr,
                                 uint64_t a1, uint64_t a2, uint64_t a3,
                                 uint64_t a4, uint64_t a5, uint64_t a6);

/* Storage declared in isr_stubs.asm — pointer-sized BSS cells. */
extern uint64_t linux_syscall_user_rsp;
extern uint64_t linux_syscall_kstack_top;
