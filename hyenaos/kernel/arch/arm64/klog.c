/* klog.c — the kernel log.
 *
 * Every kernel message goes through klog_putc(): it is kept in a ring of the
 * last KLOG_SIZE bytes (read back by dmesg through syslog(2)) and written to
 * the UART, the console of last resort. */
#include <stdint.h>
#include "arm64.h"

#define KLOG_SIZE (64u * 1024u)
static char     g_klog[KLOG_SIZE];
static uint64_t g_klog_end, g_klog_clear;               /* bytes ever logged; clear mark */

#define UART_FR   (*(volatile uint32_t *)(g_uart + 0x18))
#define FR_TXFF   (1u << 5)

static void uart_out(char ch) {
    if (!g_uart) return;                                 /* not known yet: the ring keeps it */
    while (UART_FR & FR_TXFF) { }
    UART0_DR_REG = (uint8_t)ch;
}
void klog_putc(uint32_t c) {
    char ch = (char)c;
    if (ch != '\r') g_klog[g_klog_end++ % KLOG_SIZE] = ch;
    uart_out(ch);
}
/* The serial port has just become known: what was logged before it, out. */
void klog_replay(void) {
    uint64_t start = g_klog_end > KLOG_SIZE ? g_klog_end - KLOG_SIZE : 0;
    for (uint64_t i = start; i < g_klog_end; i++) { char ch = g_klog[i % KLOG_SIZE]; if (ch == '\n') uart_out('\r'); uart_out(ch); }
}

/* syslog(2) actions: 2 read, 3 read all, 4 read all and clear, 5 clear,
 * 9 unread size, 10 buffer size; console level changes are accepted. */
long klog_syslog(long type, char *buf, long len) {
    uint64_t start = g_klog_end > KLOG_SIZE ? g_klog_end - KLOG_SIZE : 0;
    if (g_klog_clear > start) start = g_klog_clear;
    switch (type) {
    case 2: case 3: case 4: {
        if (!buf || len < 0) return -22;
        uint64_t n = g_klog_end - start;
        if (n > (uint64_t)len) { start = g_klog_end - (uint64_t)len; n = (uint64_t)len; }
        for (uint64_t i = 0; i < n; i++) buf[i] = g_klog[(start + i) % KLOG_SIZE];
        if (type != 3) g_klog_clear = g_klog_end;
        return (long)n;
    }
    case 5: g_klog_clear = g_klog_end; return 0;
    case 9: return (long)(g_klog_end - start);
    case 10: return KLOG_SIZE;
    case 0: case 1: case 6: case 7: case 8: return 0;
    default: return -22;
    }
}
