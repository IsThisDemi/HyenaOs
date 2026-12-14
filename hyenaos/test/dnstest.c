/* dnstest.c — test DNS: getaddrinfo (musl → resolv.conf → UDP) + connect. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

int main(void) {
    struct addrinfo hints, *res = 0;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    printf("DNS: resolving example.com ...\n");
    int r = getaddrinfo("example.com", "80", &hints, &res);
    if (r != 0 || !res) { printf("DNS: getaddrinfo FAILED (r=%d)\n", r); return 1; }
    struct sockaddr_in *sa = (struct sockaddr_in *)res->ai_addr;
    printf("DNS: resolved to %s\n", inet_ntoa(sa->sin_addr));
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) { printf("DNS: connect FAILED\n"); return 1; }
    printf("DNS: connected!\n");
    const char *req = "GET / HTTP/1.0\r\nHost: example.com\r\nConnection: close\r\n\r\n";
    write(fd, req, strlen(req));
    char buf[512]; int n = read(fd, buf, sizeof(buf) - 1);
    if (n > 0) { buf[n] = 0; char *e = strstr(buf, "\r\n"); if (e) *e = 0; printf("DNS: %s\n", buf); }
    close(fd); freeaddrinfo(res);
    printf("DNS: done\n");
    return 0;
}
