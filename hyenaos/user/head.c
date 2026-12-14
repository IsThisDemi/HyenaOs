/* user/head.c — print first N lines of stdin or a file.
 * Usage:
 *   exec head              first 10 lines of stdin
 *   exec head -nN          first N lines of stdin   (e.g. -n5)
 *   exec head <file>       first 10 lines of file   */
#include "syscall.h"
#include "ulib.h"

static long atol_s(const char *s) {
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

/* Print first n lines from fd (0 = stdin). */
static void do_head(int fd, long n) {
    char  buf[256];
    long  count = 0;

    while (count < n) {
        long got = sys_read_fd(fd, buf, 255);
        if (got <= 0) break;

        /* Scan buf for newlines; output up to and including the nth. */
        long out = got;
        for (long i = 0; i < got; i++) {
            if (buf[i] == '\n') {
                count++;
                if (count >= n) { out = i + 1; break; }
            }
        }
        sys_write(buf, out);
    }
}

void _start(long argc, const char **argv) {
    long n       = 10;
    int  file_fd = 0;   /* 0 = stdin */
    int  opened  = 0;

    if (argc >= 2 && argv[1][0] == '-' && argv[1][1] == 'n') {
        /* -nN  (e.g. -n5) */
        n = atol_s(argv[1] + 2);
        if (n <= 0) n = 10;
        /* no file argument supported in combination with -n */
    } else if (argc >= 2) {
        /* positional: filename */
        file_fd = sys_open(argv[1]);
        if (file_fd < 0) {
            uprintf("head: not found: %s\n", argv[1]);
            sys_exit();
        }
        opened = 1;
    }

    do_head(file_fd, n);
    if (opened) sys_close(file_fd);
    sys_exit();
}
