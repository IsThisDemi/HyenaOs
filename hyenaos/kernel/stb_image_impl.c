/* kernel/stb_image_impl.c
 * Single compilation unit that activates stb_image with kernel-safe allocators.
 *
 * Constraints:
 *   • No stdio (no fopen/fread/fclose)
 *   • No SIMD (kernel built with -mno-sse)
 *   • Custom malloc/realloc/free routed through krealloc_malloc/krealloc/krealloc_free
 *     which fall back to pmm_alloc_frames for allocations > 4 KB
 */

#include "../include/kmalloc.h"

/* ── Kernel allocator shims for stb_image ───────────────────────────────── */
#define STBI_NO_STDIO
#define STBI_NO_SIMD
#define STBI_NO_HDR          /* no float HDR images — avoids SSE float ABI issues */
#define STBI_NO_LINEAR       /* disable ldr->hdr float conversion */
#define STBI_ASSERT(x)  ((void)(x))
#define STBI_MALLOC(sz)        krealloc_malloc((uint64_t)(sz))
#define STBI_REALLOC(p,newsz)  krealloc((p), (uint64_t)(newsz))
#define STBI_FREE(p)           krealloc_free((p))

/* Niente thread-local: stb userebbe _Thread_local via %fs, ma nel contesto
 * kernel (soprattutto al boot, kmain) %fs non è un TCB valido → deref non
 * canonico → #GP.  Le variabili diventano globali normali (chiamate seriali). */
#define STBI_NO_THREAD_LOCALS

/* Disable formats we don't need to keep code size down */
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_ONLY_BMP

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
