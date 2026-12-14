/* user/cut.c — extract sections from each line.
 * Usage:
 *   exec cut -fN          field N (1-indexed), tab-delimited
 *   exec cut -fN -dC      field N with delimiter char C
 *   exec cut -cM-N        characters M..N (1-indexed, inclusive)
 *   exec cut -cN          character N only
 *
 * Reads stdin, writes stdout — designed for pipes.
 *
 * Examples:
 *   exec ls | exec cut -c1-4
 *   exec seq 9 | exec tr 13579 'a b c' | exec cut -f2
 *   write data "alice:30\nbob:25\n"; exec cat data | exec cut -d: -f2     */
#include "syscall.h"
#include "ulib.h"

static long parse_long(const char *s) {
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

void _start(long argc, const char **argv) {
    int  mode_field = 0;   /* -f */
    int  mode_char  = 0;   /* -c */
    long field      = 1;
    char delim      = '\t';
    long cstart     = 1, cend = -1;   /* -1 = same as cstart */

    /* Parse arguments */
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == 'f') {
            mode_field = 1;
            field = parse_long(a + 2);
            if (field < 1) field = 1;
        } else if (a[0] == '-' && a[1] == 'd') {
            delim = a[2] ? a[2] : ' ';   /* -d alone → space delimiter */
        } else if (a[0] == '-' && a[1] == 'c') {
            mode_char = 1;
            const char *p = a + 2;
            cstart = parse_long(p);
            if (cstart < 1) cstart = 1;
            /* scan for '-' */
            while (*p >= '0' && *p <= '9') p++;
            if (*p == '-') {
                p++;
                if (*p >= '0' && *p <= '9')
                    cend = parse_long(p);
                else
                    cend = -1;  /* open-ended: treat as very large */
            } else {
                cend = cstart;
            }
        }
    }

    if (!mode_field && !mode_char) {
        uputs("usage: cut -fN [-dC]  or  cut -cM[-N]\n");
        sys_exit();
    }

    char buf[256];
    char out[512];
    long bpos = 0;

    for (;;) {
        long got = sys_read_fd(0, buf + bpos, (long)(sizeof(buf) - 1) - bpos);
        if (got <= 0) break;
        bpos += got;

        long start = 0;
        for (long i = 0; i < bpos; i++) {
            if (buf[i] == '\n') {
                long llen = i - start;          /* line without '\n' */
                long oi = 0;

                if (mode_char) {
                    /* -c: extract character range (1-indexed) */
                    long lo = cstart - 1;        /* 0-indexed */
                    long hi = (cend < 0) ? llen - 1 : cend - 1;
                    if (hi >= llen) hi = llen - 1;
                    for (long j = lo; j <= hi && j < llen; j++)
                        out[oi++] = buf[start + j];
                } else {
                    /* -f: extract field by delimiter */
                    long f    = 1;
                    long fst  = start;
                    for (long j = start; j <= i; j++) {
                        if (buf[j] == delim || j == i) {
                            if (f == field) {
                                long flen = j - fst;
                                for (long k = 0; k < flen; k++)
                                    out[oi++] = buf[fst + k];
                                break;
                            }
                            f++;
                            fst = j + 1;
                        }
                    }
                }

                out[oi++] = '\n';
                sys_write(out, oi);
                start = i + 1;
            }
        }
        /* shift remaining partial line */
        long rem = bpos - start;
        for (long i = 0; i < rem; i++) buf[i] = buf[start + i];
        bpos = rem;
    }
    sys_exit();
}
