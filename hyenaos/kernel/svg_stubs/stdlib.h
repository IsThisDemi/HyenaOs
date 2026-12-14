#pragma once
#include "string.h"
void *krealloc_malloc(unsigned long);
void *krealloc(void *, unsigned long);
void  krealloc_free(void *);
#define malloc(n)     krealloc_malloc(n)
#define realloc(p, n) krealloc((p), (n))
#define free(p)       krealloc_free(p)
static inline long long k_strtoll(const char *s, char **end, int base) {
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    int neg = 0; if (*s == '-' || *s == '+') neg = *s++ == '-';
    if (base == 0) base = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10;
    if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
    long long v = 0;
    for (;; s++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'z' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'Z' ? *s - 'A' + 10 : 99;
        if (d >= base) break;
        v = v * base + d;
    }
    if (end) *end = (char *)s;
    return neg ? -v : v;
}
#define strtoll k_strtoll
#define strtol(s, e, b) ((long)k_strtoll((s), (e), (b)))
/* qsort: insertion sort — nanosvg sorts a handful of gradient stops and edges */
static inline void k_qsort(void *base, size_t n, size_t sz, int (*cmp)(const void *, const void *)) {
    unsigned char *b = base, tmp[64];
    if (sz > sizeof tmp) return;
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && cmp(b + (j - 1) * sz, b + j * sz) > 0; j--) {
            memcpy(tmp, b + j * sz, sz); memcpy(b + j * sz, b + (j - 1) * sz, sz); memcpy(b + (j - 1) * sz, tmp, sz);
        }
}
#define qsort k_qsort
