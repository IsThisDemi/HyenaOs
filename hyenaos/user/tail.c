/* user/tail.c — print last N lines of stdin or a file.
 * Usage:
 *   exec tail              last 10 lines of stdin
 *   exec tail -nN          last N lines of stdin   (e.g. -n5)
 *   exec tail <file>       last 10 lines of file   */
#include "syscall.h"
#include "ulib.h"

#define MAX_LINES 512

static long atol_s(const char *s) {
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

/* Collect all lines from fd into a umalloc'd ring, then print last n. */
static void do_tail(int fd, long n) {
    char  *lines[MAX_LINES];
    int    nlines = 0;
    char   buf[256];
    long   bpos = 0;    /* pending bytes at start of buf */

    for (;;) {
        long got = sys_read_fd(fd, buf + bpos, (long)(sizeof(buf) - 1) - bpos);
        if (got <= 0) {
            /* flush any partial last line (no trailing newline) */
            if (bpos > 0) {
                char *copy = (char *)umalloc((uint64_t)(bpos + 1));
                if (copy) {
                    for (long i = 0; i < bpos; i++) copy[i] = buf[i];
                    copy[bpos] = '\0';
                    if (nlines < MAX_LINES) lines[nlines++] = copy;
                }
            }
            break;
        }
        bpos += got;

        /* extract complete newline-terminated lines */
        long start = 0;
        for (long i = 0; i < bpos; i++) {
            if (buf[i] == '\n') {
                long len  = i - start + 1;
                char *copy = (char *)umalloc((uint64_t)(len + 1));
                if (copy) {
                    for (long j = 0; j < len; j++) copy[j] = buf[start + j];
                    copy[len] = '\0';
                    if (nlines < MAX_LINES) lines[nlines++] = copy;
                }
                start = i + 1;
            }
        }
        /* shift remaining partial line to front */
        long rem = bpos - start;
        for (long i = 0; i < rem; i++) buf[i] = buf[start + i];
        bpos = rem;
    }

    int first = nlines - (int)n;
    if (first < 0) first = 0;
    for (int i = first; i < nlines; i++) {
        if (lines[i]) uputs(lines[i]);
    }
}

void _start(long argc, const char **argv) {
    long n       = 10;
    int  file_fd = 0;
    int  opened  = 0;

    if (argc >= 2 && argv[1][0] == '-' && argv[1][1] == 'n') {
        n = atol_s(argv[1] + 2);
        if (n <= 0) n = 10;
    } else if (argc >= 2) {
        file_fd = sys_open(argv[1]);
        if (file_fd < 0) {
            uprintf("tail: not found: %s\n", argv[1]);
            sys_exit();
        }
        opened = 1;
    }

    do_tail(file_fd, n);
    if (opened) sys_close(file_fd);
    sys_exit();
}
