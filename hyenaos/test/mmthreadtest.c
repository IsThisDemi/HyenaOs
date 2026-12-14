/* mmthreadtest.c — threads of one process changing its address space at once:
 * no two mmap() may return overlapping ranges, and page faults must see the
 * mappings other threads create.  (Without an mm lock, two preempted mmap()
 * calls could pick the same free range.)
 * Build: aarch64-linux-musl-gcc -static -O2 -pthread -o test/mmthreadtest test/mmthreadtest.c */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define THREADS 8
#define ROUNDS  6000
static volatile int bad, mapfail;

static void *worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;
    void *keep[16] = { 0 }; size_t klen[16] = { 0 };
    for (int r = 0; r < ROUNDS; r++) {
        size_t len = 4096 * (1 + (r * 7 + id) % 9);
        unsigned char *p = mmap(0, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { mapfail++; continue; }
        memset(p, (int)(id + 1), len);                 /* faults in every page */
        sched_yield();
        for (size_t i = 0; i < len; i += 512) if (p[i] != (unsigned char)(id + 1)) { bad++; break; }
        int k = r % 16;                                /* keep a few alive, so ranges interleave */
        if (keep[k]) {
            unsigned char *q = keep[k];
            for (size_t i = 0; i < klen[k]; i += 512) if (q[i] != (unsigned char)(id + 1)) { bad++; break; }
            munmap(keep[k], klen[k]);
        }
        keep[k] = p; klen[k] = len;
    }
    for (int k = 0; k < 16; k++) if (keep[k]) munmap(keep[k], klen[k]);
    return 0;
}

int main(void) {
    printf("HyenaOS concurrent address-space test\n");
    pthread_t t[THREADS];
    for (uintptr_t i = 0; i < THREADS; i++) pthread_create(&t[i], 0, worker, (void *)i);
    for (int i = 0; i < THREADS; i++) pthread_join(t[i], 0);
    printf("  %-58s %s\n", "8 threads x 6000 mmap/munmap: no overlap", bad == 0 ? "ok" : "FAILED");
    printf("  %-58s %s\n", "every mmap succeeded", mapfail == 0 ? "ok" : "FAILED");
    int fails = (bad != 0) + (mapfail != 0);
    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
