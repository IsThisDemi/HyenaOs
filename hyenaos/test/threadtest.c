/* threadtest.c — kernel conformance test for threads and signals (static musl).
 * Prints one line per check and a final summary; exit status = failures. */
#include <pthread.h>
#include <signal.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <time.h>

static int fails;
#define CHECK(name, cond) do { int ok_ = (cond); printf("  %-44s %s\n", name, ok_ ? "ok" : "FAILED"); if (!ok_) fails++; } while (0)

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  cnd = PTHREAD_COND_INITIALIZER;
static long counter;
static int  ready;

static void *worker(void *arg) {
    long id = (long)arg;
    for (int i = 0; i < 100000; i++) { pthread_mutex_lock(&mtx); counter++; pthread_mutex_unlock(&mtx); }
    pthread_mutex_lock(&mtx); ready++; pthread_cond_broadcast(&cnd); pthread_mutex_unlock(&mtx);
    return (void *)(id * 10);
}

static __thread int tls_value = 7;
static void *tls_worker(void *arg) { tls_value = (int)(long)arg; usleep(20000); return (void *)(long)tls_value; }

static volatile sig_atomic_t got_usr1, got_info_pid;
static void on_usr1(int sig, siginfo_t *si, void *uc) { (void)uc; got_usr1 = sig; got_info_pid = si ? si->si_signo : -1; }

static sigjmp_buf segv_jmp;
static void on_segv(int sig) { (void)sig; siglongjmp(segv_jmp, 1); }

static volatile sig_atomic_t got_usr2;
static void on_usr2(int sig) { (void)sig; got_usr2 = 1; }

int main(void) {
    printf("HyenaOS threads & signals test\n");

    /* threads + mutex + condition variable (futex) */
    pthread_t th[4];
    for (long i = 0; i < 4; i++) pthread_create(&th[i], 0, worker, (void *)i);
    pthread_mutex_lock(&mtx);
    while (ready < 4) pthread_cond_wait(&cnd, &mtx);
    pthread_mutex_unlock(&mtx);
    long sum = 0;
    for (int i = 0; i < 4; i++) { void *r; pthread_join(th[i], &r); sum += (long)r; }
    CHECK("4 threads, 400000 locked increments", counter == 400000);
    CHECK("pthread_join return values", sum == 60);

    /* thread-local storage per thread */
    pthread_t a, b; void *ra, *rb;
    pthread_create(&a, 0, tls_worker, (void *)11);
    pthread_create(&b, 0, tls_worker, (void *)22);
    pthread_join(a, &ra); pthread_join(b, &rb);
    CHECK("thread-local storage is per thread", (long)ra == 11 && (long)rb == 22 && tls_value == 7);

    /* handler with SA_SIGINFO */
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_usr1; sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, 0);
    raise(SIGUSR1);
    CHECK("raise(SIGUSR1) runs the SA_SIGINFO handler", got_usr1 == SIGUSR1 && got_info_pid == SIGUSR1);

    /* blocked signal stays pending until unblocked */
    got_usr1 = 0;
    sigset_t set, old; sigemptyset(&set); sigaddset(&set, SIGUSR1);
    sigprocmask(SIG_BLOCK, &set, &old);
    kill(getpid(), SIGUSR1);
    int while_blocked = got_usr1;
    sigprocmask(SIG_SETMASK, &old, 0);
    CHECK("sigprocmask defers delivery", while_blocked == 0 && got_usr1 == SIGUSR1);

    /* recover from a segmentation fault */
    signal(SIGSEGV, on_segv);
    int recovered = 0;
    if (sigsetjmp(segv_jmp, 1) == 0) { volatile int *bad = (int *)16; *bad = 1; }
    else recovered = 1;
    CHECK("SIGSEGV handler + siglongjmp", recovered);

    /* signal from another process interrupts nanosleep (EINTR) */
    signal(SIGUSR2, on_usr2);
    pid_t parent = getpid(), child = fork();
    if (child == 0) { usleep(100000); kill(parent, SIGUSR2); _exit(0); }
    struct timespec ts = { 5, 0 };
    int rc = nanosleep(&ts, 0);
    int st; waitpid(child, &st, 0);
    CHECK("cross-process kill interrupts nanosleep", rc == -1 && got_usr2 == 1);

    /* child killed by a signal reports it via wait status */
    pid_t victim = fork();
    if (victim == 0) { for (;;) pause(); }
    usleep(50000);
    kill(victim, SIGTERM);
    waitpid(victim, &st, 0);
    CHECK("WIFSIGNALED/WTERMSIG after SIGTERM", WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM);

    printf("%s: %d failure(s)\n", fails ? "FAIL" : "PASS", fails);
    return fails;
}
