#pragma once
#include <stdint.h>

/* ── PE detection ─────────────────────────────────────────────────────────── */

/* Returns 1 if data looks like a valid PE32+ (AMD64) executable. */
int pe_is_win64(const uint8_t *data, uint64_t size);

/* ── PE loading ───────────────────────────────────────────────────────────── */

/* Load a PE32+ binary into a fresh address space.
 *
 * Allocates a new PML4, maps the PE image sections at their preferred VA
 * (or with base relocation if ASLR is needed), patches the IAT, builds a
 * minimal Windows user-mode stack, and returns the entry-point VA.
 *
 * Parameters (mirrors elf_load_linux interface):
 *   data         — raw PE file bytes (already in kernel memory)
 *   size         — byte count of data
 *   pml4_out     — receives the new PML4 physical address
 *   argc/argv    — command-line arguments (converted to Win32 command line)
 *   initial_rsp_out — receives the initial user stack pointer
 *   heap_brk_out    — receives the initial heap break address
 *
 * Returns the entry-point VA, or 0 on failure.                              */
uint64_t pe_load(const uint8_t *data, uint64_t size,
                 uint64_t **pml4_out,
                 int argc, const char * const *argv,
                 uint64_t *initial_rsp_out,
                 uint64_t *heap_brk_out);

/* ── Win32 compatibility init ─────────────────────────────────────────────── */

/* Called once at kernel startup to register Win32 syscall stubs.
 * (Currently a no-op — Win32 calls are handled via IAT patching, not MSRs.)  */
void pe_compat_init(void);
