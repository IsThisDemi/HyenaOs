/* user/cat.c — print a file.
 * If argc >= 2, uses argv[1] as the filename directly.
 * Otherwise, prompts the user to type a filename. */
#include "syscall.h"
#include "ulib.h"

void _start(long argc, const char **argv) {
    const char *name;
    char namebuf[32];

    if (argc >= 2) {
        name = argv[1];
    } else {
        sys_write("file: ", 6);
        long nlen = sys_read(namebuf, 31);
        if (nlen <= 0) sys_exit();
        namebuf[nlen] = '\0';
        name = namebuf;
    }

    int fd = sys_open(name);
    if (fd < 0) {
        uprintf("cat: not found: %s\n", name);
        sys_exit();
    }

    char buf[128];
    long n;
    while ((n = sys_read_fd(fd, buf, 128)) > 0)
        sys_write(buf, n);

    sys_close(fd);
    sys_exit();
}
