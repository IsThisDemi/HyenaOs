#pragma once
#include <stdint.h>

/* Cerca un dispositivo virtio-gpu su PCI e, se trovato, alloca un
 * framebuffer in memoria e lo registra su fb.c via fb_init().
 *
 * Ritorna 1 se il driver è stato inizializzato (e fb.c è pronto).
 * Ritorna 0 se il dispositivo non è stato trovato o init fallita.
 *
 * Chiamare PRIMA di controllare il tag MB2 framebuffer in kernel.c:
 * se virtgpu_init() ritorna 1, saltare l'inizializzazione VBE. */
int virtgpu_init(void);

/* Spinlock-free flush: invia TRANSFER_TO_HOST_2D + RESOURCE_FLUSH
 * per l'intera area del framebuffer alla GPU virtio.
 * Da chiamare dall'idle loop ogni ~25 tick (stesso cadenza di wm_cursor_tick).
 * No-op se virtgpu_init() non è stato chiamato o è fallito. */
void virtgpu_flush_pending(void);
void virtgpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Ritorna 1 se il driver virtio-gpu è attivo. */
int virtgpu_ready(void);
