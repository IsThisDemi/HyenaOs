#pragma once
#include <stdint.h>

/* Inizializza il controller AC97 via PCI (Intel ICH AC97).
 * Ritorna 1 se trovato e inizializzato, 0 altrimenti.
 * Chiamare da kmain() dopo net_init(), prima dello scheduler. */
int audio_init(void);

/* Emette un beep sintetico (onda quadra) alla frequenza indicata.
 * freq_hz: frequenza in Hz (es. 880 per A5, 1000 per beep generico).
 * duration_ms: durata in millisecondi (max ~500 ms per buffer singolo).
 * Non-bloccante: il DMA suona in background, il chiamante ritorna subito.
 * Ignora la chiamata se audio non inizializzato o playback già in corso. */
void audio_beep(uint32_t freq_hz, uint32_t duration_ms);

/* Ritorna 1 se audio_init() ha avuto successo. */
int audio_ready(void);
