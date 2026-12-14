/* nettest.c — test socket TCP: connette a example.com:80 (per IP), GET, stampa. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

int main(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { printf("NET: socket FAILED\n"); return 1; }
    struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons(80);
    sa.sin_addr.s_addr = inet_addr("104.20.23.154");   /* example.com */
    printf("NET: connecting 104.20.23.154:80 ...\n");
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) { printf("NET: connect FAILED\n"); return 1; }
    printf("NET: connected!\n");
    const char *req = "GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    write(fd, req, strlen(req));
    char buf[512]; int n = read(fd, buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = 0; char *e = strstr(buf, "\r\n"); if (e) *e = 0;
                 printf("NET: reply %d bytes, status: %s\n", n, buf); }
    else printf("NET: no data (n=%d)\n", n);
    close(fd);
    printf("NET: done\n");
    return 0;
}
