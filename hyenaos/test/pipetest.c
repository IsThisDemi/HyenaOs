/* Pipeline reale a 2 processi: echo PIPELINE-OK | cat  (esattamente cmd1|cmd2) */
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
int main(void) {
    int fds[2];
    if (pipe(fds) != 0) { printf("pipe FAILED\n"); return 1; }
    if (fork() == 0) {                    /* scrittore: echo → pipe */
        dup2(fds[1], 1); close(fds[0]); close(fds[1]);
        execl("/data/bin/busybox", "busybox", "echo", "PIPELINE-OK", (char*)0);
        _exit(1);
    }
    if (fork() == 0) {                    /* lettore: cat ← pipe → stdout reale */
        dup2(fds[0], 0); close(fds[0]); close(fds[1]);
        execl("/data/bin/busybox", "busybox", "cat", (char*)0);
        _exit(1);
    }
    close(fds[0]); close(fds[1]);
    wait(0); wait(0);                     /* attende ENTRAMBI i figli */
    printf("pipeline done\n");
    return 0;
}
