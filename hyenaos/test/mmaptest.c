#include <stdio.h>
#include <sys/mman.h>
int main(void) {
    size_t sz = 256UL*1024*1024;                 /* 256 MB */
    char *p = mmap(0, sz, PROT_READ|PROT_WRITE,
                   MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { printf("mmap FAILED\n"); return 1; }
    p[0] = 'X';                                  /* tocca 3 pagine sparse */
    p[100UL*1024*1024] = 'Y';
    p[255UL*1024*1024] = 'Z';
    printf("mmap 256MB lazy ok: %c%c%c\n",
           p[0], p[100UL*1024*1024], p[255UL*1024*1024]);
    return 0;
}
