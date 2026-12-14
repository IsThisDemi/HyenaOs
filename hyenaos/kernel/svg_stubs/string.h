#pragma once
typedef unsigned long size_t;
#ifndef NULL
#define NULL ((void *)0)
#endif
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
static inline size_t k_strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
#define strlen k_strlen
static inline int k_strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (unsigned char)*a - (unsigned char)*b; }
#define strcmp k_strcmp
static inline int k_strncmp(const char *a, const char *b, size_t n) {
    for (; n; n--, a++, b++) { if (*a != *b) return (unsigned char)*a - (unsigned char)*b; if (!*a) return 0; }
    return 0;
}
#define strncmp k_strncmp
static inline char *k_strncpy(char *d, const char *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; }
#define strncpy k_strncpy
static inline char *k_strchr(const char *s, int c) { for (;; s++) { if (*s == (char)c) return (char *)s; if (!*s) return 0; } }
#define strchr k_strchr
static inline char *k_strstr(const char *h, const char *n) {
    if (!*n) return (char *)h;
    for (; *h; h++) { const char *a = h, *b = n; while (*a && *a == *b) { a++; b++; } if (!*b) return (char *)h; }
    return 0;
}
#define strstr k_strstr
