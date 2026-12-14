/* kernel/stb_mem.c — minimal libc-style memory/string functions for stb_image.
 *
 * Also provides malloc/free/realloc wrappers that route through krealloc_malloc
 * so stb_image's internal allocations (not covered by STBI_MALLOC macro paths)
 * work correctly.
 */

#include "../include/kmalloc.h"
#include <stddef.h>
#include <stdint.h>

void *memset(void *s, int c, size_t n) {
    uint8_t *p = (uint8_t *)s;
    uint8_t  v = (uint8_t)c;
    for (size_t i = 0; i < n; i++) p[i] = v;
    return s;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t       *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else {
        for (size_t i = n; i > 0; i--) d[i-1] = s[i-1];
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++)
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    return 0;
}

char *strchr(const char *s, int c) {
    for (; *s; s++) if ((int)(uint8_t)*s == c) return (char *)s;
    if (c == 0) return (char *)s;
    return (void *)0;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) n++;
    return n;
}

/* malloc/free/realloc — used if stb_image takes non-macro paths */
void *malloc(size_t sz)               { return krealloc_malloc((uint64_t)sz); }
void  free(void *p)                   { krealloc_free(p); }
void *realloc(void *p, size_t newsz)  { return krealloc(p, (uint64_t)newsz); }
