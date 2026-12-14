/* httpstest.c — test HTTPS/TLS: BearSSL sopra i socket di HyenaOS.
 * DNS + TCP:443 + handshake TLS + GET + stampa. Cert validati coi root CA. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "bearssl.h"
#include "trust_anchors.c"   /* TAs[], TAs_NUM (root CA generati con brssl) */

#define LOG(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

static long g_rx = 0, g_tx = 0;
static int sock_read(void *ctx, unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t r = read(fd, buf, len);
    if (r <= 0) { printf("  [sock_read r=%ld dopo rx=%ld tx=%ld]\n", (long)r, g_rx, g_tx); fflush(stdout); return -1; }
    g_rx += r;
    return (int)r;
}
static int sock_write(void *ctx, const unsigned char *buf, size_t len) {
    int fd = *(int *)ctx;
    ssize_t w = write(fd, buf, len);
    if (w <= 0) { printf("  [sock_write w=%ld]\n", (long)w); fflush(stdout); return -1; }
    g_tx += w;
    return (int)w;
}

int main(int argc, char **argv) {
    const char *host = (argc > 1) ? argv[1] : "example.com";

    struct addrinfo hints, *res = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    LOG("HTTPS: risolvo %s ...\n", host);
    if (getaddrinfo(host, "443", &hints, &res) != 0 || !res) { LOG("HTTPS: DNS fallito\n"); return 1; }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) < 0) { LOG("HTTPS: connect fallito\n"); return 1; }
    freeaddrinfo(res);
    LOG("HTTPS: TCP connesso, handshake TLS...\n");

    br_ssl_client_context sc;
    br_x509_minimal_context xc;
    static unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
    br_sslio_context ioc;

    br_ssl_client_init_full(&sc, &xc, TAs, TAs_NUM);
    /* Forza solo ChaCha20-Poly1305 (veloce in software, no AES-NI su TCG),
     * con fallback AES-128-GCM.  ECDHE per forward secrecy. */
    static const uint16_t suites[] = {
        BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
        BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
        BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    };
    br_ssl_engine_set_suites(&sc.eng, suites, sizeof suites / sizeof suites[0]);
    br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof iobuf, 1);

    /* Inietta entropia (non ci fidiamo di getrandom): mescola clock_gettime. */
    unsigned char seed[32];
    for (int i = 0; i < 4; i++) {
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        unsigned long v = (unsigned long)ts.tv_nsec ^ ((unsigned long)ts.tv_sec << 20) ^ ((unsigned long)i * 0x9E3779B9u);
        memcpy(seed + i * 8, &v, 8);
    }
    br_ssl_engine_inject_entropy(&sc.eng, seed, sizeof seed);
    br_ssl_client_reset(&sc, host, 0);
    br_sslio_init(&ioc, &sc.eng, sock_read, &fd, sock_write, &fd);

    char req[256];
    snprintf(req, sizeof req, "GET / HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", host);
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    LOG("HTTPS: handshake TLS in corso...\n");
    br_sslio_write_all(&ioc, req, strlen(req));
    br_sslio_flush(&ioc);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long hs_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
    LOG("HTTPS: handshake completato in %ld ms (rx=%ld tx=%ld err=%d)\n",
        hs_ms, g_rx, g_tx, br_ssl_engine_last_error(&sc.eng));

    unsigned char buf[800]; int total = 0, n;
    while (total < (int)sizeof(buf) - 1 &&
           (n = br_sslio_read(&ioc, buf + total, sizeof(buf) - 1 - total)) > 0)
        total += n;
    buf[total] = 0;

    int err = br_ssl_engine_last_error(&sc.eng);
    if (total > 0) {
        char *e = strchr((char *)buf, '\r'); if (e) *e = 0;
        printf("HTTPS: %d byte cifrati, status: %s\n", total, buf);
    } else {
        printf("HTTPS: nessun dato\n");
    }
    printf("HTTPS: errore TLS = %d (0 = OK)\n", err);
    printf("HTTPS: done\n");
    close(fd);
    return 0;
}
