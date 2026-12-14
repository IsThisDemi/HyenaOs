/* serial.c — a login shell on the serial port (PL011 UART).
 *
 * The UART already carries the kernel log; this adds the receive side, so the
 * serial port is also a terminal: bytes typed on it go through a tty (line
 * discipline, job control, ^C) to a shell whose output comes back on the
 * UART.  It is the console of last resort when the desktop is unusable, and
 * the channel the test tools drive (tools/arm-vm.sh run) without depending
 * on which window has the keyboard focus.
 *
 * The receive FIFO is polled once per scheduler tick.  QEMU holds input back
 * while the FIFO is full, so nothing is lost at this rate.  The shell is
 * started again when it exits (like getty). */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

#define UART_REG(off) (*(volatile uint32_t *)(g_uart + (off)))
#define UART_DR    0x00
#define UART_FR    0x18
#define UART_LCR_H 0x2C
#define LCR_FEN    (1u << 4)                     /* FIFOs on */
#define LCR_WLEN8  (3u << 5)                     /* 8 data bits */
#define FR_RXFE    (1u << 4)                     /* receive FIFO empty */
#define FR_TXFF    (1u << 5)                     /* transmit FIFO full */

extern struct tty *tty_create(void (*out)(void *, const char *, int), void *ctx, int cols, int rows);
extern void tty_input_byte(struct tty *t, char c);
extern int  proc_spawn(const char *, char *const[], char *const[], struct tty *, const char *, int *);
extern int  task_create_named(void (*)(void), const char *);
extern void task_sleep_ticks(uint64_t);

static struct tty *g_serial_tty;

static void serial_out(void *ctx, const char *s, int n) {
    (void)ctx;
    if (!g_uart) return;
    for (int i = 0; i < n; i++) {
        while (UART_REG(UART_FR) & FR_TXFF) { }
        UART_REG(UART_DR) = (uint32_t)(uint8_t)s[i];
    }
}

static int shell_alive(int pid) {
    proc_t *p = pid > 0 ? proc_by_pid(pid) : 0;
    return p && p->state == P_RUN;
}

static int start_shell(void) {
    char *argv[] = { "-sh", 0 };                     /* leading '-' → login shell */
    int pid = 0;
    if (proc_spawn("/bin/sh", argv, 0, g_serial_tty, "/root", &pid) &&
        proc_spawn("/bin/busybox.static", argv, 0, g_serial_tty, "/root", &pid)) return 0;
    return pid;
}

static void serial_task(void) {
    int pid = 0;
    uint64_t retry = 0;
    for (;;) {
        while (!(UART_REG(UART_FR) & FR_RXFE))
            tty_input_byte(g_serial_tty, (char)(UART_REG(UART_DR) & 0xFF));
        if (!shell_alive(pid)) {
            if (retry) retry--;                      /* do not spin when no shell can start */
            else { pid = start_shell(); if (!pid) retry = 500; }
        }
        task_sleep_ticks(1);
    }
}

void serial_console_start(void) {
    if (!g_uart) return;                             /* no serial port known */
    UART_REG(UART_LCR_H) = LCR_FEN | LCR_WLEN8;
    g_serial_tty = tty_create(serial_out, 0, 120, 40);
    if (g_serial_tty) task_create_named(serial_task, "serial");
}
