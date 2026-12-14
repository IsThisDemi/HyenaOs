/* gfx.h — HyenaOS 2D graphics library (compositor + in-kernel clients).
 *
 * Operates on SURFACES (0x00RRGGBB pixel buffers with stride and clip), so the
 * same primitives draw into the screen backbuffer, a window buffer or an icon.
 * Everything is anti-aliased: rounded rects, circles, soft shadows (analytic
 * gaussian approximation), "glass" blur (downsample + 3 box blurs) and text from
 * pre-rasterized atlases (Inter / JetBrains Mono, see tools/gen_fonts.py). */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t *px;          /* 0x00RRGGBB pixels                    */
    int w, h, stride;      /* stride in pixels                     */
    int cx0, cy0, cx1, cy1;/* clip [cx0,cx1) × [cy0,cy1)           */
} gfx_surface_t;

/* ── Font ──────────────────────────────────────────────────────────────── */
typedef struct { int16_t w, h, xoff, yoff; int32_t adv64; uint32_t off; } gfx_glyph_t;
typedef struct {
    const char *name; int px, ascent, descent;
    const gfx_glyph_t *g; const uint8_t *bits;
} gfx_font_t;
extern const gfx_font_t gfx_fonts[];
extern const int gfx_nfonts;
extern const uint16_t gfx_font_cps[];
extern const int gfx_font_ncps;

enum {
    FONT_UI11 = 0, FONT_UI12, FONT_UI13, FONT_UI14, FONT_UI12M, FONT_UI13M,
    FONT_UI13S, FONT_UI14S, FONT_UI14B, FONT_UI16, FONT_UI16S, FONT_UI20,
    FONT_UI20S, FONT_UI24, FONT_UI28B, FONT_UI40B, FONT_DISP96,
    FONT_MONO14, FONT_MONO15, FONT_MONO15B,
};

/* ── Colors ────────────────────────────────────────────────────────────── */
#define RGB(r,g,b) ((uint32_t)(((uint32_t)(r)<<16)|((uint32_t)(g)<<8)|(uint32_t)(b)))
static inline uint32_t gfx_mix(uint32_t bg, uint32_t fg, uint32_t a) {
    uint32_t rb = (((bg & 0xFF00FFu) * (255u - a) + (fg & 0xFF00FFu) * a + 0x800080u) >> 8) & 0xFF00FFu;
    uint32_t g  = (((bg & 0x00FF00u) * (255u - a) + (fg & 0x00FF00u) * a + 0x008000u) >> 8) & 0x00FF00u;
    return rb | g;
}

/* ── Surfaces and clipping ──────────────────────────────────────────────── */
void gfx_surface(gfx_surface_t *s, uint32_t *px, int w, int h, int stride);
void gfx_clip(gfx_surface_t *s, int x, int y, int w, int h);   /* intersects */
void gfx_noclip(gfx_surface_t *s);

/* ── Primitives ────────────────────────────────────────────────────────── */
void gfx_fill(gfx_surface_t *s, int x, int y, int w, int h, uint32_t c);
void gfx_fill_a(gfx_surface_t *s, int x, int y, int w, int h, uint32_t c, int a);
void gfx_grad_v(gfx_surface_t *s, int x, int y, int w, int h, uint32_t top, uint32_t bot);
void gfx_hline(gfx_surface_t *s, int x, int y, int w, uint32_t c, int a);
void gfx_rrect(gfx_surface_t *s, int x, int y, int w, int h, int r, uint32_t c, int a);
void gfx_rrect_grad(gfx_surface_t *s, int x, int y, int w, int h, int r,
                    uint32_t top, uint32_t bot, int a);
void gfx_rrect_stroke(gfx_surface_t *s, int x, int y, int w, int h, int r, uint32_t c, int a);
void gfx_circle(gfx_surface_t *s, float cx, float cy, float r, uint32_t c, int a);
void gfx_ring(gfx_surface_t *s, float cx, float cy, float r, float th, uint32_t c, int a);
void gfx_line(gfx_surface_t *s, float x0, float y0, float x1, float y1, float th, uint32_t c, int a);
/* Soft drop shadow of a rounded rect: blur = falloff radius,
 * dy = vertical offset, a = peak opacity. */
void gfx_shadow(gfx_surface_t *s, int x, int y, int w, int h, int r, int blur, int dy, int a);
/* In-place "glass" blur of a region (sigma ≈ radius). */
void gfx_blur(gfx_surface_t *s, int x, int y, int w, int h, int radius);

/* ── Images ────────────────────────────────────────────────────────────── */
/* Opaque 1:1 copy of an XRGB buffer. */
void gfx_blit(gfx_surface_t *s, int dx, int dy, const uint32_t *src, int sw, int sh, int sstride);
/* 1:1 copy with a rounded-corner mask (r) and opacity a. */
/* Premultiplied ARGB over the surface, scaled to dw×dh (bilinear), times
 * the global alpha `a`: windows whose clients draw their own shape. */
void gfx_blit_premul(gfx_surface_t *s, int dx, int dy, int dw, int dh,
                     const uint32_t *src, int sw, int sh, int sstride, int a);
void gfx_blit_rr(gfx_surface_t *s, int dx, int dy, const uint32_t *src, int sw, int sh,
                 int sstride, int r, int a);
/* Bilinear scaled blit of an ARGB image (0xAARRGGBB, straight alpha). */
void gfx_blit_argb(gfx_surface_t *s, int dx, int dy, int dw, int dh,
                   const uint32_t *src, int sw, int sh, int a);
/* Bilinear scaled blit of an opaque XRGB buffer, opacity a, corner radius r. */
void gfx_blit_scaled(gfx_surface_t *s, int dx, int dy, int dw, int dh,
                     const uint32_t *src, int sw, int sh, int sstride, int r, int a);

/* ── Text (UTF-8) ──────────────────────────────────────────────────────── */
/* y = top of the line (ascender).  Returns the final x. */
int  gfx_text(gfx_surface_t *s, int font, int x, int y, const char *str, uint32_t c, int a);
int  gfx_text_w(int font, const char *str);
int  gfx_text_n(gfx_surface_t *s, int font, int x, int y, const char *str, int nbytes, uint32_t c, int a);
int  gfx_text_wn(int font, const char *str, int nbytes);
/* Text truncated with "…" to max_w pixels. */
int  gfx_text_fit(gfx_surface_t *s, int font, int x, int y, const char *str, int max_w, uint32_t c, int a);
int  gfx_font_h(int font);       /* line height (ascent+descent) */
int  gfx_font_asc(int font);
/* Single glyph (codepoint) at (x, y-top); returns advance in px. */
int  gfx_glyph(gfx_surface_t *s, int font, int x, int y, uint32_t cp, uint32_t c, int a);
int  gfx_mono_adv(int font);     /* cell advance of a monospace font */
