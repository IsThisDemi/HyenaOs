#pragma once
#include <stdint.h>

/* Font TrueType anti-aliased (grayscale).  I glifi ASCII 32..126 sono
 * pre-rasterizzati sull'HOST (tools/gen_font_atlas.c con stb_truetype) in un
 * atlante di bitmap di copertura (alpha 0..255) → il kernel fa solo alpha-blend
 * INTERO, senza float/SSE.  È ciò che rende il testo "moderno" (smooth).      */

/* Metrica di un glifo nell'atlante (advance = larghezza avanzamento in px,
 * per il testo proporzionale). */
typedef struct { int w, h, xoff, yoff, offset, advance; } glyph_meta_t;

/* Atlante monospace (kernel/font_atlas.c) — terminale e testo a griglia. */
extern const unsigned char font_atlas_data[];
extern const glyph_meta_t  font_atlas_meta[];   /* indicizzato da (c-32) */
extern const int font_atlas_ascent;
extern const int font_atlas_advance;
extern const int font_atlas_height;

/* Atlante proporzionale (kernel/font_ui_atlas.c) — titoli/UI, DejaVu Sans. */
extern const unsigned char font_ui_data[];
extern const glyph_meta_t  font_ui_meta[];
extern const int font_ui_ascent;
extern const int font_ui_height;

void font_aa_init(int pixel_height);            /* no-op (atlante già pronto) */
int  font_aa_ready(void);

/* Testo PROPORZIONALE (atlante UI): disegna/misura una stringa avanzando per
 * l'advance di ogni glifo.  Sfondo trasparente (blend sul contenuto). */
void     font_ui_draw(uint32_t x, uint32_t y, const char *s, uint32_t fg);
uint32_t font_ui_width(const char *s);
int      font_ui_text_h(void);

/* Disegna il glifo `c` con l'angolo alto-sinistra della cella a (x,y), colore
 * `fg`, dentro una cella già riempita di sfondo.  Blenda l'anti-aliasing sul
 * contenuto corrente del framebuffer.                                        */
void font_aa_draw_glyph(uint32_t x, uint32_t y, char c, uint32_t fg);
