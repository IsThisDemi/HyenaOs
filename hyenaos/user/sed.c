/* user/sed.c — stream editor: s/OLD/NEW/[g] substitution.
 * Usage:
 *   exec sed s/OLD/NEW/          replace first occurrence per line
 *   exec sed s/OLD/NEW/g         replace all occurrences per line
 *   exec sed s|OLD|NEW|g         any delimiter char works (not just '/')
 *   exec sed s/OLD/NEW/ file     read from file instead of stdin
 *
 * OLD and NEW are literal strings (no regex).
 * Reads stdin (or file), writes stdout — designed for pipes.
 *
 * Examples:
 *   exec echo hello world | exec sed s/world/hyena/
 *   exec cat readme.txt  | exec sed s/HyenaOS/HYENAOS/g             */
#include "syscall.h"
#include "ulib.h"

/* Parse s<SEP>OLD<SEP>NEW<SEP>[g].
 * Returns 1 on success, 0 on parse error.                             */
static int parse_subst(const char *expr,
                       char *old_s, int *old_len,
                       char *new_s, int *new_len,
                       int *global) {
    if (expr[0] != 's') return 0;
    char sep = expr[1];
    if (!sep) return 0;
    const char *p = expr + 2;

    *old_len = 0;
    while (*p && *p != sep && *old_len < 63) old_s[(*old_len)++] = *p++;
    old_s[*old_len] = '\0';
    if (*p != sep) return 0;
    p++;

    *new_len = 0;
    while (*p && *p != sep && *new_len < 63) new_s[(*new_len)++] = *p++;
    new_s[*new_len] = '\0';
    if (*p == sep) p++;

    *global = (*p == 'g');
    return 1;
}

/* Apply substitution to one line (no trailing newline in src).
 * Writes result + '\n' to dst[dsz].  Returns bytes written.           */
static long apply_subst(const char *src, long slen,
                        char *dst,       long dsz,
                        const char *old_s, int old_len,
                        const char *new_s, int new_len,
                        int global) {
    long di = 0, si = 0;
    while (si < slen && di + 1 < dsz) {
        /* Try to match old_s at src[si] */
        int match = (old_len > 0);
        if (match) {
            for (int k = 0; k < old_len; k++) {
                if (si + k >= slen || src[si + k] != old_s[k]) { match = 0; break; }
            }
        }
        if (match) {
            for (int k = 0; k < new_len && di + 1 < dsz; k++)
                dst[di++] = new_s[k];
            si += old_len;
            if (!global) {
                /* copy remainder verbatim */
                while (si < slen && di + 1 < dsz) dst[di++] = src[si++];
                break;
            }
        } else {
            dst[di++] = src[si++];
        }
    }
    if (di + 1 < dsz) dst[di++] = '\n';
    return di;
}

void _start(long argc, const char **argv) {
    if (argc < 2) { uputs("usage: sed s/OLD/NEW/[g] [file]\n"); sys_exit(); }

    char old_s[64], new_s[64];
    int  old_len, new_len, global;
    if (!parse_subst(argv[1], old_s, &old_len, new_s, &new_len, &global)) {
        uputs("sed: invalid expression\n"); sys_exit();
    }

    char buf[512];
    char out[512];
    long bpos = 0;
    int  fd   = (argc >= 3) ? sys_open(argv[2]) : 0;
    if (argc >= 3 && fd < 0) {
        uputs("sed: not found: "); uputs(argv[2]); uputs("\n"); sys_exit();
    }

    for (;;) {
        long got = (fd == 0) ? sys_read(buf + bpos, (long)(sizeof(buf) - 1) - bpos)
                             : sys_read_fd(fd, buf + bpos, (long)(sizeof(buf) - 1) - bpos);
        if (got <= 0) break;
        bpos += got;

        long start = 0;
        for (long i = 0; i < bpos; i++) {
            if (buf[i] == '\n') {
                long llen = i - start;
                long olen = apply_subst(buf + start, llen,
                                        out, (long)sizeof(out),
                                        old_s, old_len, new_s, new_len, global);
                sys_write(out, olen);
                start = i + 1;
            }
        }
        long rem = bpos - start;
        for (long i = 0; i < rem; i++) buf[i] = buf[start + i];
        bpos = rem;
    }

    /* flush last partial line without newline */
    if (bpos > 0) {
        long olen = apply_subst(buf, bpos, out, (long)sizeof(out),
                                old_s, old_len, new_s, new_len, global);
        sys_write(out, olen);
    }

    if (fd > 0) sys_close(fd);
    sys_exit();
}
