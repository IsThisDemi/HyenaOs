/* user/rm.c — remove a ramfs file.
 * Usage: exec rm <file>
 */
#include "syscall.h"
#include "ulib.h"

void _start(long argc, const char **argv) {
    if (argc < 2) {
        uputs("usage: rm <file>\n");
        sys_exit();
    }
    long r = sys_remove(argv[1]);
    if (r < 0)
        uprintf("rm: not found: %s\n", argv[1]);
    sys_exit();
}
