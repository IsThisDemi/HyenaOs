#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    printf("=== Real musl-libc program on HyenaOS ===\n");
    printf("argc = %d\n", argc);
    for (int i = 0; i < argc; i++)
        printf("  argv[%d] = %s\n", i, argv[i]);

    char *buf = malloc(64);
    strcpy(buf, "heap allocation works");
    printf("malloc: %s (len %zu)\n", buf, strlen(buf));
    free(buf);

    long sum = 0;
    for (int i = 1; i <= 100; i++) sum += i;
    printf("sum(1..100) = %ld\n", sum);

    printf("printf with floats: %.2f\n", 3.14159);
    return 0;
}
