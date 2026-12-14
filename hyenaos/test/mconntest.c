/* mconntest.c — test multi-connessione: 2 socket TCP simultanei. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static int open_conn(const char *ip, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET; sa.sin_port = htons(port);
    sa.sin_addr.s_addr = inet_addr(ip);
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) return -1;
    return fd;
}

int main(void) {
    printf("MC: apro 2 connessioni simultanee a 104.20.23.154:80 ...\n");
    int fd1 = open_conn("104.20.23.154", 80);
    int fd2 = open_conn("104.20.23.154", 80);   /* entrambe aperte insieme */
    printf("MC: fd1=%d fd2=%d\n", fd1, fd2);
    if (fd1 < 0 || fd2 < 0) { printf("MC: connect fallito\n"); return 1; }
    const char *req = "GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    write(fd1, req, strlen(req));
    write(fd2, req, strlen(req));           /* invio interleaved sulle due */
    char b1[256], b2[256]; char *e;
    int n1 = (int)read(fd1, b1, 255); if (n1 > 0) { b1[n1]=0; e=strstr(b1,"\r\n"); if(e)*e=0; }
    int n2 = (int)read(fd2, b2, 255); if (n2 > 0) { b2[n2]=0; e=strstr(b2,"\r\n"); if(e)*e=0; }
    printf("MC: conn1 (%d B) -> %s\n", n1, n1>0?b1:"(vuoto)");
    printf("MC: conn2 (%d B) -> %s\n", n2, n2>0?b2:"(vuoto)");
    close(fd1); close(fd2);
    printf("MC: done\n");
    return 0;
}
