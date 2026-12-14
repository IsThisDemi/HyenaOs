#include <stdio.h>
#include <signal.h>
static volatile int got = 0;
static void handler(int sig) { got = sig; }
int main(void) {
    signal(SIGINT, handler);
    printf("prima del segnale: got=%d\n", got);
    raise(SIGINT);                 /* → delivery → handler → rt_sigreturn */
    printf("dopo il segnale: got=%d (atteso 2)\n", got);
    return 0;
}
