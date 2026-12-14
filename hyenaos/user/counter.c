/* user/counter.c — counts to 5 with 1-second pauses, then exits.
 * Demonstrates SYS_SLEEP and SYS_GETPID from ring-3 user space. */
#include "syscall.h"

static void write_num(long n) {
    char buf[21];
    int  i = 20;
    buf[20] = '\0';
    if (n == 0) { sys_write("0", 1); return; }
    while (n > 0 && i > 0) { buf[--i] = (char)('0' + n % 10); n /= 10; }
    sys_write(buf + i, (long)(20 - i));
}

void _start(void) {
    long pid = sys_getpid();

    sys_write("counter [pid=", 13);
    write_num(pid);
    sys_write("] counting to 5...\n", 19);

    for (long i = 1; i <= 5; i++) {
        write_num(i);
        sys_write("\n", 1);
        sys_sleep(100);   /* 100 ticks @ 100 Hz = 1 second */
    }

    sys_write("done\n", 5);
    sys_exit();
}
