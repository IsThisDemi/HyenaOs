#pragma once
#include "string.h"
/* No files in the kernel's nanosvg: nsvgParseFromFile is never called. */
typedef struct k_file FILE;
#define SEEK_SET 0
#define SEEK_END 2
static inline FILE *fopen(const char *p, const char *m) { (void)p; (void)m; return 0; }
static inline size_t fread(void *b, size_t s, size_t n, FILE *f) { (void)b; (void)s; (void)n; (void)f; return 0; }
static inline int fseek(FILE *f, long o, int w) { (void)f; (void)o; (void)w; return -1; }
static inline long ftell(FILE *f) { (void)f; return -1; }
static inline int fclose(FILE *f) { (void)f; return 0; }
/* sscanf for nanosvg's colour parsing only: literals, whitespace, %Nx and %u. */
static inline int sscanf(const char *s, const char *fmt, ...) {
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int n = 0;
    while (*fmt) {
        if (*fmt == ' ') { while (*s == ' ' || *s == '\t') s++; fmt++; continue; }
        if (*fmt != '%') { if (*s != *fmt) break; s++; fmt++; continue; }
        fmt++;
        int width = 0; while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        char conv = *fmt++;
        if (conv == 'u' || conv == 'd') while (*s == ' ' || *s == '\t') s++;
        int base = conv == 'x' ? 16 : 10, got = 0; unsigned v = 0;
        while (*s && (!width || got < width)) {
            int d = *s >= '0' && *s <= '9' ? *s - '0' : base == 16 && *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 :
                    base == 16 && *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : 99;
            if (d >= base) break;
            v = v * base + d; s++; got++;
        }
        if (!got) break;
        *__builtin_va_arg(ap, unsigned *) = v; n++;
    }
    __builtin_va_end(ap);
    return n;
}
