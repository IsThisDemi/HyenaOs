#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>
static char buf[16384];   /* 4 pagine: CoW dopo il fork */
int main(void) {
    for (int i = 0; i < 16384; i++) buf[i] = 'A';
    pid_t p = fork();
    if (p == 0) {
        for (int i = 0; i < 16384; i++) buf[i] = 'C';   /* write-fault → CoW */
        printf("child: buf[0]=%c buf[16383]=%c\n", buf[0], buf[16383]);
        fflush(stdout);
        _exit(0);
    }
    int st; wait(&st);
    printf("parent: buf[0]=%c buf[16383]=%c (atteso A A)\n", buf[0], buf[16383]);
    printf("cowtest done\n");                            /* marker finale deterministico */
    fflush(stdout);
    return 0;
}
