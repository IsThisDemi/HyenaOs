#pragma once
/* Minimal stdlib.h stub for stb_image in a freestanding kernel.
 * malloc/realloc/free are replaced by STBI_MALLOC/STBI_REALLOC/STBI_FREE macros. */
#include <stddef.h>
#include <stdint.h>

static inline int abs(int x) { return x < 0 ? -x : x; }
static inline long labs(long x) { return x < 0 ? -x : x; }

/* These are provided by STBI_MALLOC/FREE/REALLOC macros but stb_image may still
 * reference the bare symbols through function pointers in some code paths. */
void *malloc(size_t sz);
void  free(void *p);
void *realloc(void *p, size_t newsz);
