/* user/wc.c — word count: lines, words, bytes.
 * Usage:
 *   exec wc <filename>   count from file
 *   exec wc              count from stdin (pipe or keyboard)
 * Output: "<lines> <words> <bytes> [<filename>|-]"                        */
#include "syscall.h"
#include "ulib.h"

static void count(const char *buf, long n,
                  long *lines, long *words, long *bytes, int *in_word) {
    *bytes += n;
    for (long i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\n') (*lines)++;
        if (uisspace(c)) {
            *in_word = 0;
        } else if (!*in_word) {
            *in_word = 1;
            (*words)++;
        }
    }
}

void _start(long argc, const char **argv) {
    long lines = 0, words = 0, bytes = 0;
    int  in_word = 0;
    char buf[256];

    /* Parse flags: -l (lines only), -w (words only), -c (bytes only) */
    int show_l = 0, show_w = 0, show_c = 0;
    const char *filename = (void *)0;

    for (long i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] == 'l' && !a[2]) { show_l = 1; }
        else if (a[0] == '-' && a[1] == 'w' && !a[2]) { show_w = 1; }
        else if (a[0] == '-' && a[1] == 'c' && !a[2]) { show_c = 1; }
        else { filename = a; }
    }
    /* No flag given: show all three */
    if (!show_l && !show_w && !show_c) { show_l = show_w = show_c = 1; }

    long n;
    if (filename) {
        int fd = sys_open(filename);
        if (fd < 0) { uprintf("wc: not found: %s\n", filename); sys_exit(); }
        while ((n = sys_read_fd(fd, buf, 256)) > 0)
            count(buf, n, &lines, &words, &bytes, &in_word);
        sys_close(fd);
    } else {
        while ((n = sys_read(buf, 255)) > 0)
            count(buf, n, &lines, &words, &bytes, &in_word);
    }

    /* Print only requested fields */
    int first = 1;
    if (show_l) { if (!first) uprintf(" "); uprintf("%ld", lines); first = 0; }
    if (show_w) { if (!first) uprintf(" "); uprintf("%ld", words); first = 0; }
    if (show_c) { if (!first) uprintf(" "); uprintf("%ld", bytes); first = 0; }
    if (filename) uprintf(" %s", filename);
    uprintf("\n");

    sys_exit();
}
