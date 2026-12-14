#pragma once
#include <stdint.h>

/* Inizializza il controller PS/2 8042, abilita il mouse ausiliario,
 * registra IRQ12 e disegna il cursore iniziale al centro dello schermo.
 * Deve essere chiamato dopo fb_init() e wm_init(), con interrupts OFF. */
void mouse_init(void);

/* Handler IRQ12 — chiamato da isr_stubs.asm */
void irq12_c_handler(void);

/* Posizione corrente del cursore (pixel) */
int32_t mouse_get_x(void);
int32_t mouse_get_y(void);

/* Bitmask pulsanti: bit0=sinistro, bit1=destro, bit2=centrale */
uint8_t mouse_get_buttons(void);

/* Returns 1 if IntelliMouse (4-byte packets / scroll wheel) was detected. */
int mouse_intellimouse(void);

/* Inietta un evento mouse da un driver alternativo (es. USB HID mouse).
 * dx/dy = spostamento relativo in pixel; btns = bitmask pulsanti (bit0=L, bit1=R, bit2=M).
 * Aggiorna cursore e invia a wm_mouse_event. */
void mouse_feed(int32_t dx, int32_t dy, uint8_t btns);

/* Ridisegna il cursore nel backbuffer dopo una full_redraw() che lo ha
 * cancellato.  No-op se il cursore non è ancora stato posizionato. */
void cursor_refresh(void);
