/* user/sleep.c — sleep for N seconds.
 * Usage:
 *   exec sleep N
 * During the sleep the task yields via hlt so other tasks continue to run.
 * Useful for demos:  exec sleep 2; exec ls               */
#include "syscall.h"

static long parse_long(const char *s) {
    long v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return v;
}

void _start(long argc, const char **argv) {
    if (argc < 2) {
        sys_exit();
    }
    long secs = parse_long(argv[1]);
    if (secs > 0)
        sys_sleep(secs * 100);   /* 100 Hz timer → 100 ticks = 1 second */
    sys_exit();
}
