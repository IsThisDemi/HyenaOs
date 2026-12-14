#pragma once
#include <stdint.h>

void    kb_putchar(char c);          /* called from IRQ1 handler — fills the buffer */
char    kb_getchar(void);            /* blocking: hlt-waits until a key is available */
void    kb_flush(void);              /* discard all pending characters in the buffer */

/* Ctrl+C support: register/clear the current foreground task.
 * When Ctrl+C is detected in irq1_c_handler, the registered task is killed. */
void    kb_set_foreground(int32_t tid);   /* tid >= 0 to arm, -1 to disarm */
int32_t kb_get_foreground(void);          /* current fg tid (-1 if none)    */

/* Keyboard layout switching (0 = US, 1 = IT).  Default: IT. */
#define KB_LAYOUT_US  0
#define KB_LAYOUT_IT  1
void        kb_set_layout(int layout);       /* switch active layout */
const char *kb_get_layout_name(void);        /* "us" or "it"         */
