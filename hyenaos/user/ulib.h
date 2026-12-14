/* user/ulib.h — minimal user-space runtime for HyenaOS ring-3 programs.
 *
 * Include after syscall.h.  All functions are static / static inline so
 * every program gets its own copy with no separate compilation unit.
 *
 * Provides:
 *   ustrlen, ustrcmp, ustrcpy, ustrncpy, uisspace
 *   uputchar, uputs
 *   uprintf(fmt, ...)          — formatted stdout
 *   usnprintf(buf,sz,fmt,...) — formatted into buffer, returns byte count
 *   ufprintf(fd,fmt,...)      — formatted to file descriptor
 *   Format conversions (all accept optional decimal width):
 *     %[N]s / %[N]c / %[N]d / %[N]ld / %[N]u / %[N]lu
 *     %[N]x / %[N]lx / %[N]X / %[N]lX / %%
 *
 * All printf variants buffer into a 256-byte stack array and emit one
 * syscall at the end — no syscalls inside the format loop.
 */
#pragma once
#include <stdarg.h>
#include <stdint.h>

/* ── String helpers ────────────────────────────────────────────────────── */

static inline long ustrlen(const char *s) {
    long n = 0;
    while (s[n]) n++;
    return n;
}

static inline int ustrcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (unsigned char)*a - (unsigned char)*b;
}

static inline char *ustrcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++));
    return dst;
}

static inline char *ustrncpy(char *dst, const char *src, long n) {
    long i = 0;
    while (i < n && src[i]) { dst[i] = src[i]; i++; }
    while (i < n) dst[i++] = '\0';
    return dst;
}

static inline int uisspace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* ── Output ────────────────────────────────────────────────────────────── */

static inline void uputchar(char c) {
    char tmp[2]; tmp[0] = c; tmp[1] = '\0';
    sys_write(tmp, 1);
}

static inline void uputs(const char *s) {
    long n = ustrlen(s);
    if (n > 0) sys_write(s, n);
}

/* ── _ufmt_va ──────────────────────────────────────────────────────────── *
 * Core format engine shared by uprintf / usnprintf / ufprintf.
 * Writes into buf[0..cap-1], always NUL-terminates, returns byte count
 * (not counting NUL).  cap must be >= 1.
 *
 * Supported conversions (all accept an optional decimal width N):
 *   %[N]s / %[N]c / %[N]d / %[N]ld / %[N]u / %[N]lu
 *   %[N]x / %[N]lx / %[N]X / %[N]lX / %%
 */
static int _ufmt_va(char *buf, int cap, const char *fmt, va_list ap) {
    int pos = 0;
    int lim = cap - 1;   /* leave room for NUL */

#define _PC(c)   do { if (pos < lim) buf[pos++] = (char)(c); } while (0)
#define _PS(s,n) do { for (int _i = 0; _i < (n) && pos < lim; _i++) \
                          buf[pos++] = (s)[_i]; } while (0)

    for (; *fmt; fmt++) {
        if (*fmt != '%') { _PC(*fmt); continue; }
        fmt++;

        int width = 0;
        while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt - '0'); fmt++; }

        int lng = 0;
        if (*fmt == 'l') { lng = 1; fmt++; }

        if (*fmt == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            int slen = (int)ustrlen(s);
            int pad  = (width > slen) ? (width - slen) : 0;
            for (int i = 0; i < pad; i++) _PC(' ');
            _PS(s, slen);

        } else if (*fmt == 'c') {
            _PC((char)va_arg(ap, int));

        } else if (*fmt == 'd') {
            long v = lng ? va_arg(ap, long) : (long)va_arg(ap, int);
            char nbuf[22]; int nlen = 0;
            int  neg = (v < 0);
            uint64_t u = neg ? (uint64_t)(-v) : (uint64_t)v;
            if (u == 0) { nbuf[nlen++] = '0'; }
            else { char tmp[20]; int t = 0;
                   while (u) { tmp[t++] = (char)('0' + u % 10); u /= 10; }
                   for (int j = t - 1; j >= 0; j--) nbuf[nlen++] = tmp[j]; }
            int pad = (width > nlen + neg) ? (width - nlen - neg) : 0;
            for (int i = 0; i < pad; i++) _PC(' ');
            if (neg) _PC('-');
            _PS(nbuf, nlen);

        } else if (*fmt == 'u') {
            uint64_t u = lng ? (uint64_t)va_arg(ap, unsigned long)
                             : (uint64_t)va_arg(ap, unsigned int);
            char nbuf[22]; int nlen = 0;
            if (u == 0) { nbuf[nlen++] = '0'; }
            else { char tmp[20]; int t = 0;
                   while (u) { tmp[t++] = (char)('0' + u % 10); u /= 10; }
                   for (int j = t - 1; j >= 0; j--) nbuf[nlen++] = tmp[j]; }
            int pad = (width > nlen) ? (width - nlen) : 0;
            for (int i = 0; i < pad; i++) _PC(' ');
            _PS(nbuf, nlen);

        } else if (*fmt == 'x' || *fmt == 'X') {
            uint64_t u = lng ? (uint64_t)va_arg(ap, unsigned long)
                             : (uint64_t)va_arg(ap, unsigned int);
            const char *hex = (*fmt == 'X') ? "0123456789ABCDEF"
                                            : "0123456789abcdef";
            char nbuf[22]; int nlen = 0;
            if (u == 0) { nbuf[nlen++] = '0'; }
            else { char tmp[16]; int t = 0;
                   while (u) { tmp[t++] = hex[u & 15]; u >>= 4; }
                   for (int j = t - 1; j >= 0; j--) nbuf[nlen++] = tmp[j]; }
            int pad = (width > nlen) ? (width - nlen) : 0;
            for (int i = 0; i < pad; i++) _PC(' ');
            _PS(nbuf, nlen);

        } else if (*fmt == '%') {
            _PC('%');
        } else {
            _PC('%'); if (lng) _PC('l'); _PC(*fmt);
        }
    }

#undef _PC
#undef _PS

    buf[pos] = '\0';
    return pos;
}

/* ── uprintf  — formatted output to stdout ─────────────────────────────── */
static void uprintf(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = _ufmt_va(line, (int)sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) sys_write(line, n);
}

/* ── usnprintf — formatted output into a caller buffer ─────────────────── *
 * Writes at most sz-1 chars + NUL into buf.  Returns byte count (no NUL). */
static int usnprintf(char *buf, int sz, const char *fmt, ...) {
    if (sz <= 0) return 0;
    va_list ap;
    va_start(ap, fmt);
    int n = _ufmt_va(buf, sz, fmt, ap);
    va_end(ap);
    return n;
}

/* ── ufprintf — formatted output to a file descriptor ──────────────────── *
 * Uses a 256-byte stack buffer and one sys_write_fd call.                  */
static void ufprintf(int fd, const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = _ufmt_va(line, (int)sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) sys_write_fd(fd, line, n);
}

/* ── Heap allocator ────────────────────────────────────────────────────── *
 * umalloc / ufree — simple segregated free-list backed by sys_brk.
 *
 * Each allocation is preceded by a 16-byte header:
 *   { uint64_t size;   — usable bytes (header not included)
 *     void    *next; } — next free block (when on free list)
 *
 * sys_brk(n) maps ceil(n/4096) new pages from the current heap break and
 * returns the old break (pointer to the start of the new region).
 * Static variables live in BSS and are zero-initialised by the ELF loader.
 */

typedef struct _umblk { uint64_t size; struct _umblk *next; } _umblk_t;

static _umblk_t *_um_free  = (void *)0; /* free-list head          */
static uint8_t  *_um_bump  = (void *)0; /* next byte in cur slab   */
static uint8_t  *_um_limit = (void *)0; /* end of cur slab         */

static __attribute__((unused)) uint8_t *_um_slab(uint64_t need) {
    /* Round up to a whole number of pages. */
    uint64_t bytes = (need + 4095) & ~(uint64_t)4095;
    long ptr = sys_brk((long)bytes);
    if (ptr < 0) return (void *)0;
    _um_bump  = (uint8_t *)(uint64_t)ptr;
    _um_limit = _um_bump + bytes;
    return _um_bump;
}

static __attribute__((unused)) void *umalloc(uint64_t sz) {
    /* Align size to 16 bytes. */
    sz = (sz + 15) & ~(uint64_t)15;
    uint64_t total = sz + sizeof(_umblk_t);

    /* Search free list for a large-enough block (first fit). */
    _umblk_t **pp = &_um_free;
    while (*pp) {
        if ((*pp)->size >= sz) {
            _umblk_t *b = *pp;
            *pp = b->next;
            return (void *)(b + 1);
        }
        pp = &(*pp)->next;
    }

    /* Bump-allocate from the current slab; get a new slab if needed. */
    if (!_um_bump || _um_bump + total > _um_limit) {
        if (!_um_slab(total)) return (void *)0;
    }
    _umblk_t *b = (_umblk_t *)_um_bump;
    b->size = sz;
    b->next = (void *)0;
    _um_bump += total;
    return (void *)(b + 1);
}

static __attribute__((unused)) void ufree(void *p) {
    if (!p) return;
    _umblk_t *b = (_umblk_t *)p - 1;
    b->next  = _um_free;
    _um_free = b;
}
