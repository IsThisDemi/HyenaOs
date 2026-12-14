#pragma once
#include <stdint.h>

/* Dimensioni della cella di testo (monospace).  Il font moderno è TrueType
 * anti-aliased (DejaVu Sans Mono @26px, vedi font_aa.c); la cella 16×28 rispetta
 * l'aspect ratio reale del font (~0.6) invece del quadrato del vecchio bitmap.
 * Fallback bitmap (font8x8 raddoppiato) usato solo prima del caricamento AA.   */
#define FONT_W  16
#define FONT_H  28

/* Mappa una regione MMIO fisica (fuori dalla identity map del kernel 0-128 MB)
 * usando le hugepage 2 MB del pdt_fb_table.  Deve essere chiamata PRIMA di
 * accedere a qualsiasi BAR MMIO che non sia già nell'identity map.           */
void fb_map_mmio(uint64_t phys, uint32_t size);

/* Inizializza il framebuffer con i dati provenienti dal tag Multiboot2.
 * Supporta 16 bpp (RGB565), 24 bpp (BGR) e 32 bpp (BGRX).
 * r/g/b_pos e r/g/b_sz sono i campi colore dal tag Multiboot2 (tipo 1). */
void fb_init(uint64_t addr, uint32_t width, uint32_t height,
             uint32_t pitch, uint8_t bpp,
             uint8_t r_pos, uint8_t r_sz,
             uint8_t g_pos, uint8_t g_sz,
             uint8_t b_pos, uint8_t b_sz);

/* Ritorna 1 se il framebuffer è stato inizializzato correttamente. */
int      fb_ready(void);
/* Ritorna 1 se ci sono regioni dirty in attesa di flush (controlla PRIMA
 * di chiamare fb_flush_pending per decidere se fare anche virtgpu_flush). */
int      fb_has_dirty(void);
uint32_t fb_width(void);
uint32_t fb_height(void);
uint32_t fb_bpp(void);
/* Esposizione per /dev/fb0 (mmap + ioctl fbdev evdev) */
uint64_t fb_phys(void);
uint32_t fb_pitch(void);
uint32_t fb_size(void);
uint8_t  fb_rpos(void); uint8_t fb_rsz(void);
uint8_t  fb_gpos(void); uint8_t fb_gsz(void);
uint8_t  fb_bpos(void); uint8_t fb_bsz(void);
void     fb_set_user_mapped(int on);
int      fb_user_mapped(void);
void     fb_set_app_present(int on);
int      fb_app_present(void);

/* Double buffering: copia la regione sporca dal back buffer → VRAM.
 * fb_flush() equivale a fb_flush_rect(0,0,width,height).
 * No-op se il double buffering non è disponibile (risoluzione > 4 MB).    */
void fb_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void fb_flush(void);

/* Dirty-rectangle queue: accumula regioni modificate e le scrive in un
 * unico flush per iterazione del loop idle.
 * • fb_mark_dirty() — accodare da IRQ o da task (thread-safe con CLI/STI)
 * • fb_flush_pending() — chiamare solo dal loop idle (kernel.c)           */
void fb_mark_dirty(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void fb_flush_pending(void);
/* Come fb_flush_pending ma scrive in rect[4]={x,y,w,h} la regione flushata e
 * ritorna 1 se c'era qualcosa (per presentare al host solo quella regione). */
int  fb_flush_pending_rect(uint32_t rect[4]);

/* Disegno primitivo */
uint32_t fb_get_pixel(uint32_t x, uint32_t y);
void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color);
void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);
void fb_draw_hline(uint32_t x, uint32_t y, uint32_t len, uint32_t color);
void fb_draw_vline(uint32_t x, uint32_t y, uint32_t len, uint32_t color);
void fb_draw_rect_outline(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color);

/* Cerchio pieno (midpoint algorithm) */
void fb_fill_circle(int32_t cx, int32_t cy, int32_t r, uint32_t color);

/* Alpha blending (0=trasparente, 255=opaco).
 * fb_put_pixel_alpha legge il pixel corrente dal backbuffer e blenda. */
void fb_put_pixel_alpha(uint32_t x, uint32_t y, uint32_t color, uint8_t alpha);
void fb_fill_rect_alpha(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        uint32_t color, uint8_t alpha);
void fb_fill_rounded_rect_alpha(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                uint32_t r, uint32_t color, uint8_t alpha);
/* Cattura/ripristina una regione del backbuffer (per sfondi cachati). */
void fb_capture_region(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *buf);
void fb_restore_region(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *buf);
uint32_t fb_bytes_pp(void);

/* Ombra morbida a 3 strati semitrasparenti attorno a un rettangolo.
 * Chiamare PRIMA di disegnare la finestra su cui proietta l'ombra. */
void fb_draw_shadow(uint32_t x, uint32_t y, uint32_t w, uint32_t h);

/* Gradiente verticale lineare (interpolazione intera, nessun float) */
void fb_fill_rect_grad_v(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint32_t col_top, uint32_t col_bot);

/* Rettangolo arrotondato pieno (angoli = quarti di cerchio, raggio r) */
void fb_fill_rounded_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t r, uint32_t color);

/* Contorno di rettangolo arrotondato (solo perimetro) */
void fb_draw_rounded_rect_outline(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                   uint32_t r, uint32_t color);

/* Helper compile-time: colore medio tra due colori 0x00RRGGBB */
#define FB_MID_COL(a, b) FB_RGB( \
    ((((a) >> 16) & 0xFFu) + (((b) >> 16) & 0xFFu)) / 2u, \
    ((((a) >>  8) & 0xFFu) + (((b) >>  8) & 0xFFu)) / 2u, \
    ((((a)      ) & 0xFFu) + (((b)      ) & 0xFFu)) / 2u)

/* Testo con font 8×16 (generato da 8×8 con raddoppio verticale in fb_init) */
void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg);
void fb_draw_string(uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg);
/* Varianti a sfondo trasparente (blendano il glifo sul contenuto corrente). */
void fb_draw_char_t(uint32_t x, uint32_t y, char c, uint32_t fg);
void fb_draw_string_t(uint32_t x, uint32_t y, const char *s, uint32_t fg);

/* ── Image decoding (PNG / JPEG / BMP via stb_image) ─────────────────────
 * fb_decode_image() decodes raw file bytes into a heap-allocated RGBA buffer.
 * The caller must free the result with fb_decode_image_free().
 * Returns NULL on failure.  *out_w / *out_h are set on success.
 *
 * fb_blit_rgba() blits an RGBA buffer onto the framebuffer (ignores alpha).
 * fb_blit_rgba_scaled() scales the image to fill [dw × dh] using nearest
 * neighbour — useful for wallpapers and thumbnails.                         */
uint8_t *fb_decode_image(const uint8_t *data, uint32_t size,
                         uint32_t *out_w, uint32_t *out_h);
void     fb_decode_image_free(uint8_t *img);
void     fb_blit_rgba(uint32_t dx, uint32_t dy,
                      const uint8_t *rgba, uint32_t iw, uint32_t ih);
void     fb_blit_rgba_scaled(uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
                              const uint8_t *rgba, uint32_t iw, uint32_t ih);

/* Helper colori — 0x00RRGGBB (R=bits16-23, G=8-15, B=0-7) */
#define FB_RGB(r,g,b)  ((uint32_t)(((uint32_t)(r)<<16)|((uint32_t)(g)<<8)|(uint32_t)(b)))
#define FB_BLACK    0x00000000U
#define FB_WHITE    0x00FFFFFFU
#define FB_GRAY     0x00808080U
#define FB_LGRAY    0x00CCCCCCU
#define FB_RED      0x00CC0000U
#define FB_GREEN    0x0027AE60U
#define FB_BLUE     0x002980B9U
#define FB_DBLUE    0x001A2744U
#define FB_CYAN     0x0016A085U
#define FB_YELLOW   0x00F39C12U
