/* user/sort.c — read lines from stdin, sort them, write to stdout.
 * Usage: exec sort   (standalone or in a pipeline)
 * Uses umalloc to store up to MAX_LINES lines dynamically.                */
#include "syscall.h"
#include "ulib.h"

#define MAX_LINES 256
#define MAX_LINE  256

void _start(long argc, const char **argv) {
    (void)argc; (void)argv;

    /* Accumulate all lines into a dynamically-allocated pointer array. */
    char  *lines[MAX_LINES];
    int    nlines = 0;

    for (;;) {
        char tmp[MAX_LINE];
        long n = sys_read(tmp, MAX_LINE - 1);
        if (n <= 0) break;

        /* Strip trailing newline */
        long len = n;
        while (len > 0 && (tmp[len-1] == '\n' || tmp[len-1] == '\r'))
            len--;
        tmp[len] = '\0';

        if (len == 0 && nlines > 0) break;   /* blank line = EOF on keyboard */

        /* Allocate a copy */
        char *copy = (char *)umalloc((uint64_t)(len + 1));
        if (!copy) { uputs("sort: out of memory\n"); sys_exit(); }
        for (long i = 0; i <= len; i++) copy[i] = tmp[i];

        lines[nlines++] = copy;
        if (nlines == MAX_LINES) break;
    }

    /* Insertion sort (stable, good for small N) */
    for (int i = 1; i < nlines; i++) {
        char *key = lines[i];
        int   j   = i - 1;
        while (j >= 0 && ustrcmp(lines[j], key) > 0) {
            lines[j + 1] = lines[j];
            j--;
        }
        lines[j + 1] = key;
    }

    /* Output sorted lines */
    for (int i = 0; i < nlines; i++) {
        uputs(lines[i]);
        uputs("\n");
        ufree(lines[i]);
    }

    sys_exit();
}
