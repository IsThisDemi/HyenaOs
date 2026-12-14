/* user/tee.c — read lines from stdin, write accumulated text to argv[1].
 * Usage: exec tee <filename>
 * Type lines and press Enter after each; submit an empty line to finish.
 * The result is stored as a new (or overwritten) ramfs file.             */
#include "syscall.h"
#include "ulib.h"

void _start(long argc, const char **argv) {
    if (argc < 2) {
        uputs("usage: exec tee <filename>\n");
        sys_exit();
    }
    const char *path = argv[1];

    /* Accumulate up to 1 KB of input in a stack buffer. */
    char buf[1024];
    long total = 0;

    uputs("type lines, empty line to finish:\n");

    for (;;) {
        char line[128];
        long n = sys_read(line, 127);
        if (n <= 0) break;          /* EOF / error */
        if (n == 0) break;          /* blank line */

        /* Append line + newline to buf */
        for (long i = 0; i < n && total < 1023; i++)
            buf[total++] = line[i];
        if (total < 1023) buf[total++] = '\n';
    }

    if (total == 0) {
        uputs("nothing to write\n");
        sys_exit();
    }

    long ret = sys_write_file(path, buf, total);
    if (ret < 0) {
        uputs("error: write failed\n");
    } else {
        uprintf("wrote %ld bytes to %s\n", total, path);
    }

    sys_exit();
}
