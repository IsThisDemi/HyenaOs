/* kernel/font_aa.c — rendering font TrueType anti-aliased (grayscale AA).
 * I glifi sono pre-rasterizzati sull'host in un atlante (kernel/font_atlas.c);
 * qui facciamo solo alpha-blend INTERO sul framebuffer → niente float/SSE nel
 * kernel.  Approccio validato dai desktop moderni (grayscale AA + atlante +
 * alpha blend) — vedi ricerca in CHANGELOG M131.                             */

#include <stdint.h>
#include "../include/font_aa.h"
#include "../include/fb.h"

#define GF 32
#define GL 126

int  font_aa_ready(void) { return 1; }   /* atlante sempre disponibile (baked) */
void font_aa_init(int pixel_height) { (void)pixel_height; }

/* Blenda un glifo dell'atlante indicato con origine (penx, y-top-cella). */
static void blit_glyph(const glyph_meta_t *m, const uint8_t *data,
                       int ascent, int penx, uint32_t y, uint32_t fg) {
    const uint8_t *bmp = data + m->offset;
    int px = penx + m->xoff;
    int py = (int)y + ascent + m->yoff;              /* posiziona sulla baseline */
    for (int row = 0; row < m->h; row++) {
        int fy = py + row;
        if (fy < 0) continue;
        const uint8_t *srow = bmp + (uint32_t)row * m->w;
        for (int col = 0; col < m->w; col++) {
            uint8_t a = srow[col];
            if (a) fb_put_pixel_alpha((uint32_t)(px + col), (uint32_t)fy, fg, a);
        }
    }
}

void font_aa_draw_glyph(uint32_t x, uint32_t y, char c, uint32_t fg) {
    int uc = (unsigned char)c;
    if (uc < GF || uc > GL) return;
    blit_glyph(&font_atlas_meta[uc - GF], font_atlas_data, font_atlas_ascent,
               (int)x, y, fg);
}

/* ── Testo proporzionale (atlante UI) ─────────────────────────────────────── */
void font_ui_draw(uint32_t x, uint32_t y, const char *s, uint32_t fg) {
    if (!s) return;
    int penx = (int)x;
    for (; *s; s++) {
        int uc = (unsigned char)*s;
        if (uc < GF || uc > GL) continue;
        const glyph_meta_t *m = &font_ui_meta[uc - GF];
        blit_glyph(m, font_ui_data, font_ui_ascent, penx, y, fg);
        penx += m->advance;
    }
}

uint32_t font_ui_width(const char *s) {
    uint32_t w = 0;
    if (!s) return 0;
    for (; *s; s++) {
        int uc = (unsigned char)*s;
        if (uc >= GF && uc <= GL) w += (uint32_t)font_ui_meta[uc - GF].advance;
    }
    return w;
}

int font_ui_text_h(void) { return font_ui_height; }
