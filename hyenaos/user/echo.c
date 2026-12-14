/* user/echo.c — print arguments to stdout, separated by spaces.
 * Usage:
 *   exec echo                  print empty line
 *   exec echo hello            print "hello\n"
 *   exec echo hello world      print "hello world\n"
 * Designed for use in pipes:
 *   exec echo hello | exec tr aeiou *****                                 */
#include "syscall.h"
#include "ulib.h"

void _start(long argc, const char **argv) {
    for (long i = 1; i < argc; i++) {
        if (i > 1) sys_write(" ", 1);
        uputs(argv[i]);
    }
    sys_write("\n", 1);
    sys_exit();
}
