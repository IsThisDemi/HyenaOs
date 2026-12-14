/* armtest.c — vero programma Linux (musl statico) per HyenaOS ARM64.
 * Prova libc reale: printf, malloc, stringhe, matematica intera. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    printf("=== armtest: programma musl STATICO su HyenaOS ARM64 ===\n");
    printf("argc=%d argv[0]=%s\n", argc, argc > 0 ? argv[0] : "?");

    char *buf = malloc(256);
    if (!buf) { printf("malloc FALLITO\n"); return 1; }
    strcpy(buf, "malloc + strcpy funzionano");
    printf("heap: %s (len=%d)\n", buf, (int)strlen(buf));

    int sum = 0;
    for (int i = 1; i <= 100; i++) sum += i;
    printf("somma 1..100 = %d (atteso 5050)\n", sum);

    printf("Userspace Linux REALE, nativo su Apple Silicon.\n");
    free(buf);
    return 0;
}
