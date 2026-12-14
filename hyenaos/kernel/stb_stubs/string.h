#pragma once
/* Minimal string.h stub for stb_image in a freestanding kernel. */
#include <stddef.h>

void *memset(void *s, int c, size_t n);
void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
char *strchr(const char *s, int c);
int   strcmp(const char *a, const char *b);
size_t strlen(const char *s);
