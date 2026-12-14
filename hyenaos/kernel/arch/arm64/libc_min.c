/* libc_min.c — the few libc routines a freestanding GCC build may call
 * implicitly (struct copies/initialisation) or that vendored code (stb_image)
 * needs.  Word-sized fast paths matter: the compositor moves megabytes. */
#include <stdint.h>
typedef unsigned long size_t;

void *memset(void *d, int c, size_t n) {
    uint8_t *p = (uint8_t *)d;
    while (n && ((uintptr_t)p & 7)) { *p++ = (uint8_t)c; n--; }
    uint64_t v = (uint8_t)c; v |= v << 8; v |= v << 16; v |= v << 32;
    uint64_t *q = (uint64_t *)p;
    while (n >= 8) { *q++ = v; n -= 8; }
    p = (uint8_t *)q;
    while (n--) *p++ = (uint8_t)c;
    return d;
}
void *memcpy(void *d, const void *s, size_t n) {
    uint8_t *a = (uint8_t *)d; const uint8_t *b = (const uint8_t *)s;
    if ((((uintptr_t)a ^ (uintptr_t)b) & 7) == 0) {
        while (n && ((uintptr_t)a & 7)) { *a++ = *b++; n--; }
        uint64_t *qa = (uint64_t *)a; const uint64_t *qb = (const uint64_t *)b;
        while (n >= 8) { *qa++ = *qb++; n -= 8; }
        a = (uint8_t *)qa; b = (const uint8_t *)qb;
    }
    while (n--) *a++ = *b++;
    return d;
}
void *memmove(void *d, const void *s, size_t n) {
    uint8_t *a = (uint8_t *)d; const uint8_t *b = (const uint8_t *)s;
    if (a < b || a >= b + n) return memcpy(d, s, n);
    a += n; b += n;
    while (n--) *--a = *--b;
    return d;
}
int memcmp(const void *x, const void *y, size_t n) {
    const uint8_t *a = x, *b = y;
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return (int)a[i] - (int)b[i];
    return 0;
}
