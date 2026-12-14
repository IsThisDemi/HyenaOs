#pragma once
#include <stdint.h>

#define WM_TERM_COLS_MAX  128
#define WM_TERM_ROWS_MAX  100
#define WM_MAX_WINDOWS      8

/* Inizializza il desktop e la prima finestra terminale (shell). */
void wm_init(void);

/* Crea una nuova finestra terminale con il titolo dato.
 * Ritorna l'ID finestra (0..WM_MAX_WINDOWS-1) o -1 se pieno. */
int  wm_new_terminal(const char *title);

/* Scrive un carattere nella finestra shell (sempre wins[shell_w]). */
void wm_terminal_putchar(char c);

/* Gestisce un evento mouse: posizione corrente + bitmask pulsanti.
 * prev = bitmask pulsanti al tick precedente (per rilevare press/release).
 * Ritorna 1 se ha eseguito un full-redraw (il cursore va ridisegnato). */
int  wm_mouse_event(int32_t x, int32_t y, uint8_t buttons, uint8_t prev);

/* Blink cursore — chiamato dall'idle loop ogni ~25 tick PIT. */
void wm_cursor_tick(void);

/* Dimensioni del terminale shell (in caratteri). */
uint32_t wm_cols(void);
uint32_t wm_rows(void);

/* Evento scroll (da mouse IntelliMouse): delta>0 = scroll giù, delta<0 = su.
 * Scrolla il contenuto della finestra focalizzata (FILES, TEXT). */
void wm_scroll_event(int delta);

/* Routing tastiera: invia un tasto alla finestra focalizzata (es. calcolatrice).
 * Gestisce: cifre/operatori/= per CALC, frecce su/giù per FILES e TEXT. */
void wm_key_event(char c);

/* Ritorna 1 se la finestra focalizzata è il terminale shell (o nessuna finestra
 * è aperta): il tasto deve essere processato dalla shell.
 * Ritorna 0 se il focus è su un'altra app (calcolatrice, file browser, …). */
int  wm_focused_is_shell(void);

/* Apre una finestra editor GUI sul file indicato (o nuova finestra vuota
 * se path è NULL o stringa vuota). Ritorna l'ID finestra o -1. */

/* Mostra un popup di notifica nell'angolo in basso a destra per duration_ms
 * millisecondi. Massimo 79 caratteri nel messaggio. */
void wm_notify(const char *msg, int duration_ms);

/* Ridimensiona il terminale shell alla risoluzione corrente del framebuffer.
 * Utile dopo un cambio di modalità VBE. */
void wm_resize_desktop(void);

/* Apre una finestra visualizzatore immagini BMP per il file indicato.
 * path deve puntare a un file FAT32 (/mnt/...) oppure NULL per una finestra
 * vuota (mostra "No image data").  Ritorna l'ID finestra o -1. */

/* Apre una finestra browser web testuale.  Se url non è NULL/vuoto, esegue
 * subito il fetch HTTP; altrimenti la finestra si apre con l'address bar
 * pronta per l'input.  Ritorna l'ID finestra o -1. */

/* Processa operazioni WM deferred (es. fetch browser pendente).
 * Chiamare dal loop idle della tastiera — NON da handler IRQ. */
void wm_service(void);

/* Cerca e carica il wallpaper "wallpaper.bmp" dalla root FAT32.
 * Chiamare dopo fat32_init() e wm_init(). No-op se il file non esiste. */
void wm_try_wallpaper(void);

/* Apre una finestra file manager nella directory indicata (es. "/mnt").
 * Ritorna l'ID finestra o -1. */

/* ── Display server (device /dev/wm) ──────────────────────────────────────
 * Una finestra client = surface con buffer RGBA condiviso (semantica Wayland).
 *  wm_client_create  → crea la finestra, ritorna l'handle (o -1).
 *  wm_client_phys    → indirizzo fisico del buffer (per mmap dal client).
 *  wm_client_bufsize → dimensione del buffer in byte.
 *  wm_client_present → commit: ricompone la finestra (blit del buffer).
 *  wm_client_read_events → drains up to max events (16 bytes each), returns the count.
 *  wm_client_destroy → distrugge la finestra e libera il buffer.            */
int      wm_client_create(uint32_t bw, uint32_t bh, const char *title);
uint64_t wm_client_phys(int id);
uint32_t wm_client_bufsize(int id);
void     wm_client_present(int id);
int      wm_client_read_events(int id, uint8_t *out, int max);
void     wm_client_destroy(int id);
