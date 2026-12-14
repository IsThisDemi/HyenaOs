/* user/tr.c — translate or delete characters.
 * Usage:
 *   exec tr SET1 SET2    translate: chars in SET1 → corresponding in SET2
 *   exec tr -d SET1      delete: remove all chars in SET1
 *
 * SET is a literal string of characters (no ranges, no escapes).
 * Reads stdin, writes stdout — designed for pipes.
 *
 * Examples:
 *   exec seq 5 | exec tr 2345 abcd
 *   exec echo hello | exec tr aeiou *****
 *   exec cat readme.txt | exec tr -d ' '      (delete spaces)             */
#include "syscall.h"
#include "ulib.h"

static int set_contains(const char *set, long slen, char c) {
    for (long i = 0; i < slen; i++)
        if (set[i] == c) return (int)i;
    return -1;
}

void _start(long argc, const char **argv) {
    int  del  = 0;
    const char *set1 = (void *)0;
    const char *set2 = (void *)0;
    long        len1 = 0, len2 = 0;

    if (argc >= 2 && argv[1][0] == '-' && argv[1][1] == 'd') {
        del  = 1;
        /* -d and the set can be joined (-dXY) or separate (-d XY) */
        if (argv[1][2]) {
            set1 = argv[1] + 2;
        } else if (argc >= 3) {
            set1 = argv[2];
        } else {
            sys_exit();
        }
        len1 = ustrlen(set1);
    } else if (argc >= 3) {
        set1 = argv[1];  len1 = ustrlen(set1);
        set2 = argv[2];  len2 = ustrlen(set2);
    } else {
        uputs("usage: tr SET1 SET2  or  tr -d SET\n");
        sys_exit();
    }

    char buf[256];
    char out[256];
    for (;;) {
        long got = sys_read(buf, 255);
        if (got <= 0) break;

        long oi = 0;
        for (long i = 0; i < got; i++) {
            char c = buf[i];
            int  p = set_contains(set1, len1, c);
            if (del) {
                if (p < 0) out[oi++] = c;   /* keep if NOT in set1 */
            } else {
                if (p >= 0 && set2) {
                    /* map to corresponding position in set2 (clamp at last) */
                    long q = (long)p < len2 ? (long)p : len2 - 1;
                    out[oi++] = set2[q];
                } else {
                    out[oi++] = c;
                }
            }
        }
        if (oi > 0) sys_write(out, oi);
    }
    sys_exit();
}
