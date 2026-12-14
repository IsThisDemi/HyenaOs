/* user/uniq.c — filter adjacent duplicate lines (standard uniq behaviour).
 * Usage:
 *   exec uniq              read from stdin
 *   exec uniq <file>       read from file
 * Typically used after sort:  exec ls | exec sort | exec uniq            */
#include "syscall.h"
#include "ulib.h"

#define LINE_MAX 512

/* Return 1 if a[0..alen) == b[0..blen), else 0. */
static int lines_eq(const char *a, long alen, const char *b, long blen) {
    if (alen != blen) return 0;
    for (long i = 0; i < alen; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static void do_uniq(int fd) {
    char prev[LINE_MAX];
    char cur[LINE_MAX];
    long prev_len = -1;   /* -1 = no previous line yet */
    long cur_len  = 0;
    char buf[256];
    long bpos = 0;

    for (;;) {
        long got = sys_read_fd(fd, buf + bpos, (long)(sizeof(buf) - 1) - bpos);
        if (got <= 0) {
            /* flush pending partial line */
            if (cur_len > 0) {
                if (prev_len < 0 || !lines_eq(cur, cur_len, prev, prev_len))
                    sys_write(cur, cur_len);
            }
            break;
        }
        bpos += got;

        long start = 0;
        for (long i = 0; i < bpos; i++) {
            if (buf[i] == '\n') {
                long len = i - start + 1;

                /* append to cur */
                for (long j = 0; j < len && cur_len < LINE_MAX - 1; j++)
                    cur[cur_len++] = buf[start + j];

                /* emit if different from previous line */
                if (prev_len < 0 || !lines_eq(cur, cur_len, prev, prev_len)) {
                    sys_write(cur, cur_len);
                    /* save as prev */
                    for (long j = 0; j < cur_len; j++) prev[j] = cur[j];
                    prev_len = cur_len;
                }
                cur_len = 0;
                start   = i + 1;
            }
        }
        /* shift leftover */
        long rem = bpos - start;
        for (long i = 0; i < rem; i++) buf[i] = buf[start + i];
        /* append leftover to cur */
        for (long i = 0; i < rem && cur_len < LINE_MAX - 1; i++)
            cur[cur_len++] = buf[i];
        bpos = 0;
    }
}

void _start(long argc, const char **argv) {
    int fd     = 0;
    int opened = 0;

    if (argc >= 2) {
        fd = sys_open(argv[1]);
        if (fd < 0) {
            uprintf("uniq: not found: %s\n", argv[1]);
            sys_exit();
        }
        opened = 1;
    }

    do_uniq(fd);
    if (opened) sys_close(fd);
    sys_exit();
}
