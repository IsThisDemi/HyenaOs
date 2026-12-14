#include "../include/keyboard.h"
#include "../include/serial.h"
#include "../include/sched.h"
#include "../include/wm.h"
#include <stdint.h>

/* ── Ring buffer ──────────────────────────────────────────────────────────── */
#define KB_BUF_SIZE 64

static volatile char    kb_buf[KB_BUF_SIZE];
static volatile uint8_t kb_head = 0;   /* written by IRQ1 (interrupt context) */
static volatile uint8_t kb_tail = 0;   /* read by shell task                  */

/* Called from IRQ1 handler (interrupts disabled). */
void kb_putchar(char c) {
    uint8_t next = (uint8_t)((kb_head + 1) % KB_BUF_SIZE);
    if (next != kb_tail) {          /* drop silently if full */
        kb_buf[kb_head] = c;
        kb_head = next;
    }
}

/* Drain any pending characters — call before handing keyboard to a new task. */
void kb_flush(void) {
    kb_tail = kb_head;
}

/* ── Foreground-task tracking for Ctrl+C ─────────────────────────────────── */
static volatile int32_t fg_tid = -1;

void kb_set_foreground(int32_t tid) { fg_tid = tid; }
int32_t kb_get_foreground(void)     { return fg_tid; }

/* ── Serial input: ANSI escape sequence state machine ────────────────────
 * Translates terminal sequences to the same synthetic keycodes that the
 * PS/2 IRQ1 handler produces:
 *   \x1b[A → KEY_UP   (\x11)    \x03 → Ctrl+C (kill foreground task)
 *   \x1b[B → KEY_DOWN (\x12)    \r   → \n     \x7f → \b              */
#define KEY_UP    '\x11'
#define KEY_DOWN  '\x12'
#define KEY_LEFT  '\x1C'
#define KEY_RIGHT '\x1D'

static volatile int serial_esc    = 0;   /* 0=normal  1=got ESC  2=got ESC[ */
static volatile int serial_got_cr = 0;   /* CR seen: swallow the following LF */

static void serial_process(char c) {
    switch (serial_esc) {
    case 0:
        if (c == '\x1b') { serial_esc = 1; serial_got_cr = 0; return; }
        if (c == '\r')   { serial_got_cr = 1; kb_putchar('\n'); return; }
        if (c == '\n')   {
            /* swallow LF that immediately follows CR (CRLF → single LF) */
            if (serial_got_cr) { serial_got_cr = 0; return; }
            kb_putchar('\n'); return;
        }
        serial_got_cr = 0;
        if (c == '\x7f') { kb_putchar('\b'); return; }
        if (c == '\x03') {
            int32_t tid = kb_get_foreground();
            if (tid >= 0) sched_kill_async((uint32_t)tid);
            return;
        }
        kb_putchar(c);
        return;
    case 1:
        if (c == '[') { serial_esc = 2; return; }
        serial_esc = 0;
        kb_putchar('\x1b'); kb_putchar(c);   /* unknown — emit raw */
        return;
    case 2:
        serial_esc = 0;
        if (c == 'A') { kb_putchar(KEY_UP);    return; }
        if (c == 'B') { kb_putchar(KEY_DOWN);  return; }
        if (c == 'C') { kb_putchar(KEY_RIGHT); return; }
        if (c == 'D') { kb_putchar(KEY_LEFT);  return; }
        /* other sequences silently ignored */
        return;
    }
}

/* Blocking read: hlt until a key arrives, then return it.
 * Before halting, polls COM1 serial so that input piped via
 * 'make run-serial' works identically to PS/2 keyboard input. */
char kb_getchar(void) {
    for (;;) {
        if (kb_head != kb_tail) {
            char c = kb_buf[kb_tail];
            kb_tail = (uint8_t)((kb_tail + 1) % KB_BUF_SIZE);
            return c;
        }
        if (serial_data_ready()) {
            serial_process(serial_read());
            continue;
        }
        wm_service();   /* esegue fetch browser deferred (mai da IRQ) */
        __asm__ volatile("hlt");
    }
}
