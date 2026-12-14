/* futextest.c — futex semantics and wake-up reliability.
 * Build: aarch64-linux-musl-gcc -static -O2 -pthread -o test/futextest test/futextest.c */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-48s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)

static long fx(volatile int *a, int op, int v, const struct timespec *ts, volatile int *a2, int v3) {
    return syscall(SYS_futex, a, op, v, ts, a2, v3);
}
static double now_s(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* 1. ping-pong: each side waits for its turn; a lost wake-up hangs forever */
static volatile int turn;
#define ROUNDS 20000
static void *pong(void *x) {
    (void)x;
    for (int i = 0; i < ROUNDS; i++) {
        while (turn != 1) fx(&turn, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
        turn = 0; fx(&turn, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
    }
    return 0;
}

/* 2. condition variable: producers and consumers */
static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static int items, consumed;
static void *consumer(void *x) {
    (void)x;
    for (int k = 0; k < 500; k++) {
        pthread_mutex_lock(&mu);
        while (!items) pthread_cond_wait(&cv, &mu);
        items--; consumed++;
        pthread_mutex_unlock(&mu);
    }
    return 0;
}

/* 6. bitset: a waiter on bit 1 is not woken by bit 2 */
static volatile int bitword, bit_woken;
static void *bitwaiter(void *x) {
    (void)x;
    fx(&bitword, FUTEX_WAIT_BITSET_PRIVATE, 0, 0, 0, 1);
    bit_woken = 1;
    return 0;
}

int main(void) {
    printf("HyenaOS futex test\n");
    pthread_t t;
    pthread_create(&t, 0, pong, 0);
    double t0 = now_s(CLOCK_MONOTONIC);
    for (int i = 0; i < ROUNDS; i++) {
        turn = 1; fx(&turn, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0);
        while (turn != 0) fx(&turn, FUTEX_WAIT_PRIVATE, 1, 0, 0, 0);
    }
    pthread_join(t, 0);
    char msg[80]; snprintf(msg, sizeof msg, "ping-pong x%d (%.2f s)", ROUNDS, now_s(CLOCK_MONOTONIC) - t0);
    CHECK(msg, 1);

    pthread_t cs[8];
    for (int i = 0; i < 8; i++) pthread_create(&cs[i], 0, consumer, 0);
    for (int k = 0; k < 4000; k++) {
        pthread_mutex_lock(&mu); items++; pthread_cond_signal(&cv); pthread_mutex_unlock(&mu);
        if (k % 64 == 0) sched_yield();
    }
    for (int i = 0; i < 8; i++) pthread_join(cs[i], 0);
    CHECK("condvar: 8 consumers took 4000 items", consumed == 4000);

    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 300000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    pthread_mutex_lock(&mu);
    t0 = now_s(CLOCK_MONOTONIC);
    int r = pthread_cond_timedwait(&cv, &mu, &ts);
    double el = now_s(CLOCK_MONOTONIC) - t0;
    pthread_mutex_unlock(&mu);
    snprintf(msg, sizeof msg, "cond_timedwait REALTIME 0.3 s -> %.2f s", el);
    CHECK(msg, r == ETIMEDOUT && el > 0.25 && el < 0.6);

    volatile int w = 0;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_nsec += 200000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    t0 = now_s(CLOCK_MONOTONIC);
    long rr = fx(&w, FUTEX_WAIT_BITSET_PRIVATE, 0, &ts, 0, FUTEX_BITSET_MATCH_ANY);
    el = now_s(CLOCK_MONOTONIC) - t0;
    snprintf(msg, sizeof msg, "WAIT_BITSET MONOTONIC 0.2 s -> %.2f s", el);
    CHECK(msg, rr == -1 && errno == ETIMEDOUT && el > 0.15 && el < 0.5);

    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += 200000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
    t0 = now_s(CLOCK_MONOTONIC);
    rr = fx(&w, FUTEX_WAIT_BITSET_PRIVATE | FUTEX_CLOCK_REALTIME, 0, &ts, 0, FUTEX_BITSET_MATCH_ANY);
    el = now_s(CLOCK_MONOTONIC) - t0;
    snprintf(msg, sizeof msg, "WAIT_BITSET REALTIME 0.2 s -> %.2f s", el);
    CHECK(msg, rr == -1 && errno == ETIMEDOUT && el > 0.15 && el < 0.5);

    CHECK("WAIT with a stale value: EAGAIN", fx(&w, FUTEX_WAIT_PRIVATE, 5, 0, 0, 0) == -1 && errno == EAGAIN);

    volatile int a = 0, b = 7;
    rr = fx(&a, FUTEX_WAKE_OP_PRIVATE, 1, (void *)1, &b, FUTEX_OP(FUTEX_OP_ADD, 5, FUTEX_OP_CMP_EQ, 7));
    CHECK("WAKE_OP adds to the second word", rr == 0 && b == 12);
    rr = fx(&a, FUTEX_WAKE_OP_PRIVATE, 1, (void *)1, &b, FUTEX_OP(FUTEX_OP_SET, 3, FUTEX_OP_CMP_EQ, 12));
    CHECK("WAKE_OP sets it", rr == 0 && b == 3);

    pthread_create(&t, 0, bitwaiter, 0);
    usleep(100000);
    fx(&bitword, FUTEX_WAKE_BITSET_PRIVATE, 1, 0, 0, 2);
    usleep(100000);
    int early = bit_woken;
    fx(&bitword, FUTEX_WAKE_BITSET_PRIVATE, 1, 0, 0, 1);
    pthread_join(t, 0);
    CHECK("WAKE_BITSET wakes only matching waiters", !early && bit_woken);

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails != 0;
}
