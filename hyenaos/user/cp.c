/* user/cp.c — copy a file into ramfs.
 * Usage: exec cp <src> <dst>
 * Reads up to 32 KB from src (initrd or ramfs), writes it to dst (ramfs).
 */
#include "syscall.h"
#include "ulib.h"

/* Static buffer in BSS — zero-filled by ELF loader, lives outside the stack */
static char buf[32768];

void _start(long argc, const char **argv) {
    if (argc < 3) {
        uputs("usage: cp <src> <dst>\n");
        sys_exit();
    }
    const char *src = argv[1];
    const char *dst = argv[2];

    int fd = sys_open(src);
    if (fd < 0) {
        uprintf("cp: cannot open '%s'\n", src);
        sys_exit();
    }

    long n = sys_read_fd(fd, buf, (long)sizeof(buf));
    sys_close(fd);

    if (n <= 0) {
        uprintf("cp: read error (n=%ld)\n", n);
        sys_exit();
    }

    long r = sys_write_file(dst, buf, n);
    if (r < 0)
        uprintf("cp: write error\n");

    sys_exit();
}
