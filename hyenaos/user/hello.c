/* user/hello.c — prints a message and exits. */
#include "syscall.h"

void _start(void) {
    sys_write("Hello from ELF userspace!\n", 26);
    sys_exit();
}
