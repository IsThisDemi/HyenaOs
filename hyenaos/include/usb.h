#pragma once
#include <stdint.h>

/* Probe per un controller UHCI su PCI e, se trovato, enumera il
 * primo dispositivo HID keyboard connesso.
 * Ritorna 1 se una tastiera USB è stata trovata e inizializzata, 0 altrimenti.
 * Chiamare da kmain() dopo pci_init (nessun prerequisito tranne PCI). */
int usb_init(void);

/* Polling del report HID boot keyboard.
 * Da chiamare ogni ~10 ms (dall'idle loop o dal timer IRQ).
 * Traduce i key code USB in ASCII e li inserisce nel buffer kb_putchar. */
void usb_kbd_poll(void);
