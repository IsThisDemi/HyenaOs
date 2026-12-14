/* arm64_stubs.c — stub temporanei per funzioni non ancora portate sul core ARM
 * (audio, cursore hardware, spawn di app client).  Verranno sostituiti quando si
 * porteranno audio.c / mouse.c / il layer di processi. */
#include <stdint.h>
#include "arm64.h"

/* Console seriale su ARM → UART PL011 (usata da vga.c per il mirror su serial). */
void serial_putchar(char c) {
    if (c == '\n') klog_putc('\r');
    klog_putc((unsigned char)c);
}
void serial_init(void) { }

void audio_beep(uint32_t freq_hz, uint32_t duration_ms) { (void)freq_hz; (void)duration_ms; }
/* shell_spawn_path/_arg li fornisce ora kernel/shell.c (nel build ARM). */
