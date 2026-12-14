/* user/seq.c — print a sequence of integers, one per line.
 * Usage:
 *   exec seq N        print 1 .. N
 *   exec seq M N      print M .. N
 * Negative ranges (M > N) are silently empty.
 * Typical use: exec seq 20 | exec grep 1 | exec wc   */
#include "syscall.h"
#include "ulib.h"

static long parse_long(const char *s) {
    int  neg = 0;
    long v   = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}

void _start(long argc, const char **argv) {
    long from = 1, to = 0;

    if (argc == 2) {
        to = parse_long(argv[1]);
    } else if (argc >= 3) {
        from = parse_long(argv[1]);
        to   = parse_long(argv[2]);
    } else {
        uputs("usage: seq N  or  seq M N\n");
        sys_exit();
    }

    for (long i = from; i <= to; i++)
        uprintf("%ld\n", i);

    sys_exit();
}
