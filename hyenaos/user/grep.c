/* user/grep.c — print lines from stdin that contain a substring.
 * Usage: exec grep <pattern>
 * Reads lines from stdin (pipe or keyboard); prints those containing <pattern>.
 * Returns number of matching lines via exit (not captured yet).             */
#include "syscall.h"
#include "ulib.h"

/* Returns 1 if 'needle' appears anywhere in 'haystack'. */
static int contains(const char *haystack, long hlen,
                    const char *needle,   long nlen) {
    if (nlen == 0) return 1;
    if (nlen > hlen) return 0;
    for (long i = 0; i <= hlen - nlen; i++) {
        int ok = 1;
        for (long j = 0; j < nlen; j++) {
            if (haystack[i + j] != needle[j]) { ok = 0; break; }
        }
        if (ok) return 1;
    }
    return 0;
}

void _start(long argc, const char **argv) {
    if (argc < 2) {
        uputs("usage: exec grep <pattern>\n");
        sys_exit();
    }

    const char *pat  = argv[1];
    long        plen = ustrlen(pat);
    long        matches = 0;

    for (;;) {
        char line[256];
        long n = sys_read(line, 255);
        if (n <= 0) break;          /* EOF or error */

        /* Strip trailing newline for the match, but re-add when printing */
        long len = n;
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r'))
            len--;

        if (contains(line, len, pat, plen)) {
            sys_write(line, n);     /* write original line (with newline) */
            matches++;
        }
    }

    /* Print summary only when reading from a pipe (non-interactive).
     * Omitted for now to keep output clean for downstream pipes.          */
    (void)matches;
    sys_exit();
}
