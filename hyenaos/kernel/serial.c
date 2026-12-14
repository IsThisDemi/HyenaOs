/* kernel/serial.c — UART 16550A driver (COM1, 0x3F8).
 * Provides serial output (mirrored from VGA) and serial input
 * (polled in kb_getchar as fallback to PS/2 keyboard).
 * Allows running HyenaOS headless via  make run-serial  and interacting
 * through stdio — useful for automated testing.                          */
#include "../include/serial.h"
#include "../include/io.h"
#include <stdint.h>

#define COM1        0x3F8
#define COM1_DATA   (COM1 + 0)
#define COM1_IER    (COM1 + 1)   /* interrupt enable */
#define COM1_FCR    (COM1 + 2)   /* FIFO control (write) */
#define COM1_LCR    (COM1 + 3)   /* line control */
#define COM1_MCR    (COM1 + 4)   /* modem control */
#define COM1_LSR    (COM1 + 5)   /* line status */
#define COM1_DLAB_LO (COM1 + 0)  /* when DLAB=1: divisor LSB */
#define COM1_DLAB_HI (COM1 + 1)  /* when DLAB=1: divisor MSB */

#define LSR_DR   0x01   /* data ready */
#define LSR_THRE 0x20   /* transmit holding register empty */

static int serial_initialized = 0;

void serial_init(void) {
    outb(COM1_IER, 0x00);   /* disable all interrupts          */
    outb(COM1_LCR, 0x80);   /* enable DLAB to set baud divisor */
    outb(COM1_DLAB_LO, 3);  /* divisor = 3 → 38400 baud        */
    outb(COM1_DLAB_HI, 0);
    outb(COM1_LCR, 0x03);   /* 8-N-1, clear DLAB               */
    outb(COM1_FCR, 0xC7);   /* enable FIFO, clear, 14-byte threshold */
    outb(COM1_MCR, 0x0B);   /* RTS + DTR + OUT2                */
    serial_initialized = 1;
}

/* Wait until transmitter is ready, then send one raw byte. */
static void serial_raw(char c) {
    while (!(inb(COM1_LSR) & LSR_THRE));
    outb(COM1_DATA, (uint8_t)c);
}

/* Cooked output: translates control chars for terminal display.
 *   '\n'  →  '\r' '\n'   (move to col 0 and advance line)
 *   '\b'  →  '\b' ' ' '\b'  (erase previous character)
 *   '\r'  →  '\r'        (carriage return, pass through)
 *   other →  as-is                                                       */
void serial_putchar(char c) {
    if (!serial_initialized) return;
    if (c == '\n') { serial_raw('\r'); serial_raw('\n'); return; }
    if (c == '\b') { serial_raw('\b'); serial_raw(' '); serial_raw('\b'); return; }
    serial_raw(c);
}

int serial_data_ready(void) {
    if (!serial_initialized) return 0;
    return inb(COM1_LSR) & LSR_DR;
}

char serial_read(void) {
    while (!serial_data_ready());
    return (char)inb(COM1_DATA);
}
