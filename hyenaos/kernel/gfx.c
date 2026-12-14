/* gfx.c — HyenaOS anti-aliased 2D graphics library.  See include/gfx.h.
 *
 * Built WITH the FP unit (the ARM64 exception vectors save q0-q31 in every
 * frame), so AA coverage, distances and shadows use hardware float/fsqrt. */
#include "../include/gfx.h"

#define MIN(a,b) ((a) < (b) ? (a) : (b))
#define MAX(a,b) ((a) > (b) ? (a) : (b))
static inline float fclamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }
static inline float fsq(float v) { return __builtin_sqrtf(v); }

/* ── Surfaces ──────────────────────────────────────────────────────────── */
void gfx_surface(gfx_surface_t *s, uint32_t *px, int w, int h, int stride) {
    s->px = px; s->w = w; s->h = h; s->stride = stride;
    gfx_noclip(s);
}
void gfx_noclip(gfx_surface_t *s) { s->cx0 = 0; s->cy0 = 0; s->cx1 = s->w; s->cy1 = s->h; }
void gfx_clip(gfx_surface_t *s, int x, int y, int w, int h) {
    s->cx0 = MAX(s->cx0, x); s->cy0 = MAX(s->cy0, y);
    s->cx1 = MIN(s->cx1, x + w); s->cy1 = MIN(s->cy1, y + h);
    if (s->cx1 < s->cx0) s->cx1 = s->cx0;
    if (s->cy1 < s->cy0) s->cy1 = s->cy0;
}

static inline void put(gfx_surface_t *s, int x, int y, uint32_t c, int a) {
    if (x < s->cx0 || y < s->cy0 || x >= s->cx1 || y >= s->cy1 || a <= 0) return;
    uint32_t *p = &s->px[(int64_t)y * s->stride + x];
    *p = a >= 255 ? c : gfx_mix(*p, c, (uint32_t)a);
}

/* ── Rectangles ────────────────────────────────────────────────────────── */
void gfx_fill(gfx_surface_t *s, int x, int y, int w, int h, uint32_t c) {
    int x0 = MAX(x, s->cx0), y0 = MAX(y, s->cy0);
    int x1 = MIN(x + w, s->cx1), y1 = MIN(y + h, s->cy1);
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        for (int xx = x0; xx < x1; xx++) p[xx] = c;
    }
}
void gfx_fill_a(gfx_surface_t *s, int x, int y, int w, int h, uint32_t c, int a) {
    if (a >= 255) { gfx_fill(s, x, y, w, h, c); return; }
    if (a <= 0) return;
    int x0 = MAX(x, s->cx0), y0 = MAX(y, s->cy0);
    int x1 = MIN(x + w, s->cx1), y1 = MIN(y + h, s->cy1);
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        for (int xx = x0; xx < x1; xx++) p[xx] = gfx_mix(p[xx], c, (uint32_t)a);
    }
}
void gfx_hline(gfx_surface_t *s, int x, int y, int w, uint32_t c, int a) { gfx_fill_a(s, x, y, w, 1, c, a); }

void gfx_grad_v(gfx_surface_t *s, int x, int y, int w, int h, uint32_t top, uint32_t bot) {
    for (int yy = 0; yy < h; yy++) {
        uint32_t c = gfx_mix(top, bot, h > 1 ? (uint32_t)(yy * 255 / (h - 1)) : 0);
        gfx_fill(s, x, y + yy, w, 1, c);
    }
}

/* Coverage (0..1) of the pixel centred at (px,py) for rrect [x0,x1)×[y0,y1), radius r. */
static inline float rr_cov(float px, float py, float x0, float y0, float x1, float y1, float r) {
    float dx = 0.f, dy = 0.f;
    if (px < x0 + r) dx = x0 + r - px; else if (px > x1 - r) dx = px - (x1 - r);
    if (py < y0 + r) dy = y0 + r - py; else if (py > y1 - r) dy = py - (y1 - r);
    float d;
    if (dx > 0.f && dy > 0.f) d = fsq(dx * dx + dy * dy) - r;
    else d = -MIN(MIN(px - x0, x1 - px), MIN(py - y0, y1 - py));
    return fclamp01(0.5f - d);
}

/* Fills a rrect with a per-row colour (vertical gradient) or a constant. */
static void rrect_fill(gfx_surface_t *s, int x, int y, int w, int h, int r,
                       uint32_t top, uint32_t bot, int a) {
    if (w <= 0 || h <= 0 || a <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int y0 = MAX(y, s->cy0), y1 = MIN(y + h, s->cy1);
    int cx0 = MAX(x, s->cx0), cx1 = MIN(x + w, s->cx1);
    float fx0 = (float)x, fy0 = (float)y, fx1 = (float)(x + w), fy1 = (float)(y + h), fr = (float)r;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t c = (top == bot) ? top : gfx_mix(top, bot, h > 1 ? (uint32_t)((yy - y) * 255 / (h - 1)) : 0);
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        int band = (yy - y < r) || (y + h - 1 - yy < r);
        int lx = band ? x + r : x, rx = band ? x + w - r : x + w;   /* fully covered span */
        if (band) {
            for (int xx = cx0; xx < MIN(lx, cx1); xx++) {
                int cv = (int)(rr_cov(xx + .5f, yy + .5f, fx0, fy0, fx1, fy1, fr) * (float)a + .5f);
                if (cv > 0) p[xx] = cv >= 255 ? c : gfx_mix(p[xx], c, (uint32_t)cv);
            }
            for (int xx = MAX(rx, cx0); xx < cx1; xx++) {
                int cv = (int)(rr_cov(xx + .5f, yy + .5f, fx0, fy0, fx1, fy1, fr) * (float)a + .5f);
                if (cv > 0) p[xx] = cv >= 255 ? c : gfx_mix(p[xx], c, (uint32_t)cv);
            }
        }
        int sx0 = MAX(lx, cx0), sx1 = MIN(rx, cx1);
        if (a >= 255) for (int xx = sx0; xx < sx1; xx++) p[xx] = c;
        else for (int xx = sx0; xx < sx1; xx++) p[xx] = gfx_mix(p[xx], c, (uint32_t)a);
    }
}
void gfx_rrect(gfx_surface_t *s, int x, int y, int w, int h, int r, uint32_t c, int a) {
    rrect_fill(s, x, y, w, h, r, c, c, a);
}
void gfx_rrect_grad(gfx_surface_t *s, int x, int y, int w, int h, int r,
                    uint32_t top, uint32_t bot, int a) {
    rrect_fill(s, x, y, w, h, r, top, bot, a);
}

/* 1px anti-aliased hairline border of a rrect. */
void gfx_rrect_stroke(gfx_surface_t *s, int x, int y, int w, int h, int r, uint32_t c, int a) {
    if (w <= 2 || h <= 2) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    float fx0 = (float)x, fy0 = (float)y, fx1 = (float)(x + w), fy1 = (float)(y + h), fr = (float)r;
    float ir = r > 1 ? fr - 1.f : 0.f;
    int y0 = MAX(y, s->cy0), y1 = MIN(y + h, s->cy1);
    for (int yy = y0; yy < y1; yy++) {
        int band = (yy - y <= r + 1) || (y + h - 1 - yy <= r + 1);
        int xs[4] = { x, x + w, 0, 0 }; int nseg = 1;
        if (!band) { xs[0] = x; xs[1] = x + 2; xs[2] = x + w - 2; xs[3] = x + w; nseg = 2; }
        for (int sg = 0; sg < nseg; sg++)
            for (int xx = MAX(xs[sg * 2], s->cx0); xx < MIN(xs[sg * 2 + 1], s->cx1); xx++) {
                float co = rr_cov(xx + .5f, yy + .5f, fx0, fy0, fx1, fy1, fr);
                float ci = rr_cov(xx + .5f, yy + .5f, fx0 + 1.f, fy0 + 1.f, fx1 - 1.f, fy1 - 1.f, ir);
                int cv = (int)((co - ci) * (float)a + .5f);
                if (cv > 0) put(s, xx, yy, c, cv);
            }
    }
}

void gfx_circle(gfx_surface_t *s, float cx, float cy, float r, uint32_t c, int a) {
    int x0 = (int)(cx - r - 1), x1 = (int)(cx + r + 2), y0 = (int)(cy - r - 1), y1 = (int)(cy + r + 2);
    for (int yy = MAX(y0, s->cy0); yy < MIN(y1, s->cy1); yy++)
        for (int xx = MAX(x0, s->cx0); xx < MIN(x1, s->cx1); xx++) {
            float dx = xx + .5f - cx, dy = yy + .5f - cy;
            float cv = fclamp01(r + .5f - fsq(dx * dx + dy * dy));
            if (cv > 0.f) put(s, xx, yy, c, (int)(cv * (float)a + .5f));
        }
}
void gfx_ring(gfx_surface_t *s, float cx, float cy, float r, float th, uint32_t c, int a) {
    float ro = r + th / 2.f;
    int x0 = (int)(cx - ro - 1), x1 = (int)(cx + ro + 2), y0 = (int)(cy - ro - 1), y1 = (int)(cy + ro + 2);
    for (int yy = MAX(y0, s->cy0); yy < MIN(y1, s->cy1); yy++)
        for (int xx = MAX(x0, s->cx0); xx < MIN(x1, s->cx1); xx++) {
            float dx = xx + .5f - cx, dy = yy + .5f - cy;
            float d = fsq(dx * dx + dy * dy) - r; if (d < 0) d = -d;
            float cv = fclamp01(th / 2.f + .5f - d);
            if (cv > 0.f) put(s, xx, yy, c, (int)(cv * (float)a + .5f));
        }
}
void gfx_line(gfx_surface_t *s, float x0, float y0, float x1, float y1, float th, uint32_t c, int a) {
    float hw = th / 2.f;
    int bx0 = (int)(MIN(x0, x1) - hw - 1), bx1 = (int)(MAX(x0, x1) + hw + 2);
    int by0 = (int)(MIN(y0, y1) - hw - 1), by1 = (int)(MAX(y0, y1) + hw + 2);
    float vx = x1 - x0, vy = y1 - y0, ll = vx * vx + vy * vy;
    for (int yy = MAX(by0, s->cy0); yy < MIN(by1, s->cy1); yy++)
        for (int xx = MAX(bx0, s->cx0); xx < MIN(bx1, s->cx1); xx++) {
            float px = xx + .5f - x0, py = yy + .5f - y0;
            float t = ll > 0.f ? fclamp01((px * vx + py * vy) / ll) : 0.f;
            float dx = px - t * vx, dy = py - t * vy;
            float cv = fclamp01(hw + .5f - fsq(dx * dx + dy * dy));
            if (cv > 0.f) put(s, xx, yy, c, (int)(cv * (float)a + .5f));
        }
}

/* ── Soft shadow ───────────────────────────────────────────────────────── *
 * The edge of a gaussian-blurred box has an erfc(d/σ√2) profile; we approximate
 * it with a smoothstep over [-2σ, +2σ] of the signed distance to the rrect.
 * The interior (covered by the window itself) is skipped. */
void gfx_shadow(gfx_surface_t *s, int x, int y, int w, int h, int r, int blur, int dy, int a) {
    if (blur < 1) blur = 1;
    float sg = (float)blur / 2.f;
    y += dy;
    float fx0 = (float)x, fy0 = (float)y, fx1 = (float)(x + w), fy1 = (float)(y + h), fr = (float)r;
    int ext = blur + 2;
    int inner = r + blur + 1;
    int Y0 = MAX(y - ext, s->cy0), Y1 = MIN(y + h + ext, s->cy1);
    for (int yy = Y0; yy < Y1; yy++) {
        int midrow = (yy >= y + inner) && (yy < y + h - inner);
        int segs[4]; int ns;
        if (midrow) { segs[0] = x - ext; segs[1] = x + inner; segs[2] = x + w - inner; segs[3] = x + w + ext; ns = 2; }
        else { segs[0] = x - ext; segs[1] = x + w + ext; ns = 1; }
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        for (int k = 0; k < ns; k++)
            for (int xx = MAX(segs[k * 2], s->cx0); xx < MIN(segs[k * 2 + 1], s->cx1); xx++) {
                float px = xx + .5f, py = yy + .5f;
                float ddx = 0.f, ddy = 0.f;
                if (px < fx0 + fr) ddx = fx0 + fr - px; else if (px > fx1 - fr) ddx = px - (fx1 - fr);
                if (py < fy0 + fr) ddy = fy0 + fr - py; else if (py > fy1 - fr) ddy = py - (fy1 - fr);
                float d = (ddx > 0.f || ddy > 0.f) ? fsq(ddx * ddx + ddy * ddy) - fr
                                                    : -MIN(MIN(px - fx0, fx1 - px), MIN(py - fy0, fy1 - py));
                float u = fclamp01((d + 2.f * sg) / (4.f * sg));
                float f = 1.f - u * u * (3.f - 2.f * u);
                int av = (int)(f * (float)a + .5f);
                if (av > 0) p[xx] = gfx_mix(p[xx], 0, (uint32_t)av);
            }
    }
}

/* ── Glass blur: downsample ×4 → 3 separable box blurs → upsample ──────── */
#define BL_MAXW 512
#define BL_MAXH 300
static uint8_t bl_a[3][BL_MAXW * BL_MAXH], bl_b[3][BL_MAXW * BL_MAXH];

static void box_h(const uint8_t *in, uint8_t *out, int w, int h, int r) {
    int dv = 2 * r + 1;
    for (int y = 0; y < h; y++) {
        const uint8_t *ri = in + y * w; uint8_t *ro = out + y * w;
        int acc = ri[0] * (r + 1);
        for (int i = 0; i < r; i++) acc += ri[MIN(i, w - 1)];
        for (int x = 0; x < w; x++) {
            acc += ri[MIN(x + r, w - 1)];
            ro[x] = (uint8_t)(acc / dv);
            acc -= ri[MAX(x - r, 0)];
        }
    }
}
static void box_v(const uint8_t *in, uint8_t *out, int w, int h, int r) {
    int dv = 2 * r + 1;
    for (int x = 0; x < w; x++) {
        int acc = in[x] * (r + 1);
        for (int i = 0; i < r; i++) acc += in[MIN(i, h - 1) * w + x];
        for (int y = 0; y < h; y++) {
            acc += in[MIN(y + r, h - 1) * w + x];
            out[y * w + x] = (uint8_t)(acc / dv);
            acc -= in[MAX(y - r, 0) * w + x];
        }
    }
}

void gfx_blur(gfx_surface_t *s, int x, int y, int w, int h, int radius) {
    /* clamp the region to the surface */
    int x0 = MAX(x, 0), y0 = MAX(y, 0), x1 = MIN(x + w, s->w), y1 = MIN(y + h, s->h);
    w = x1 - x0; h = y1 - y0;
    if (w <= 4 || h <= 4) return;
    int f = 4;
    while ((w + f - 1) / f > BL_MAXW || (h + f - 1) / f > BL_MAXH) f *= 2;
    int dw = (w + f - 1) / f, dh = (h + f - 1) / f;
    /* downsample (average of f×f blocks) */
    for (int by = 0; by < dh; by++)
        for (int bx = 0; bx < dw; bx++) {
            uint32_t sr = 0, sgc = 0, sb = 0, n = 0;
            for (int yy = y0 + by * f; yy < MIN(y0 + by * f + f, y1); yy++) {
                const uint32_t *p = &s->px[(int64_t)yy * s->stride];
                for (int xx = x0 + bx * f; xx < MIN(x0 + bx * f + f, x1); xx++) {
                    uint32_t c = p[xx]; sr += (c >> 16) & 255; sgc += (c >> 8) & 255; sb += c & 255; n++;
                }
            }
            int i = by * dw + bx;
            bl_a[0][i] = (uint8_t)(sr / n); bl_a[1][i] = (uint8_t)(sgc / n); bl_a[2][i] = (uint8_t)(sb / n);
        }
    int rb = radius / f; if (rb < 1) rb = 1;
    for (int ch = 0; ch < 3; ch++)
        for (int pass = 0; pass < 3; pass++) {
            box_h(bl_a[ch], bl_b[ch], dw, dh, rb);
            box_v(bl_b[ch], bl_a[ch], dw, dh, rb);
        }
    /* bilinear upsample into the clipped region */
    int cy0 = MAX(y0, s->cy0), cy1 = MIN(y1, s->cy1), cx0 = MAX(x0, s->cx0), cx1 = MIN(x1, s->cx1);
    for (int yy = cy0; yy < cy1; yy++) {
        int fy = ((yy - y0) * 256 + 128) / f - 128; if (fy < 0) fy = 0;
        int iy = fy >> 8, ty = fy & 255; int iy2 = MIN(iy + 1, dh - 1); if (iy >= dh) iy = dh - 1;
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        for (int xx = cx0; xx < cx1; xx++) {
            int fx = ((xx - x0) * 256 + 128) / f - 128; if (fx < 0) fx = 0;
            int ix = fx >> 8, tx = fx & 255; int ix2 = MIN(ix + 1, dw - 1); if (ix >= dw) ix = dw - 1;
            uint32_t out = 0;
            for (int ch = 0; ch < 3; ch++) {
                const uint8_t *pl = bl_a[ch];
                int a00 = pl[iy * dw + ix], a01 = pl[iy * dw + ix2], a10 = pl[iy2 * dw + ix], a11 = pl[iy2 * dw + ix2];
                int top = a00 * (256 - tx) + a01 * tx, bot = a10 * (256 - tx) + a11 * tx;
                int v = (top * (256 - ty) + bot * ty) >> 16;
                out |= (uint32_t)v << (16 - ch * 8);
            }
            p[xx] = out;
        }
    }
}

/* ── Images ────────────────────────────────────────────────────────────── */
void gfx_blit(gfx_surface_t *s, int dx, int dy, const uint32_t *src, int sw, int sh, int sstride) {
    int x0 = MAX(dx, s->cx0), y0 = MAX(dy, s->cy0);
    int x1 = MIN(dx + sw, s->cx1), y1 = MIN(dy + sh, s->cy1);
    for (int yy = y0; yy < y1; yy++) {
        const uint32_t *sp = src + (int64_t)(yy - dy) * sstride - dx;
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        for (int xx = x0; xx < x1; xx++) p[xx] = sp[xx];
    }
}

void gfx_blit_rr(gfx_surface_t *s, int dx, int dy, const uint32_t *src, int sw, int sh,
                 int sstride, int r, int a) {
    if (r * 2 > sw) r = sw / 2;
    if (r * 2 > sh) r = sh / 2;
    int x0 = MAX(dx, s->cx0), y0 = MAX(dy, s->cy0);
    int x1 = MIN(dx + sw, s->cx1), y1 = MIN(dy + sh, s->cy1);
    float fx0 = (float)dx, fy0 = (float)dy, fx1 = (float)(dx + sw), fy1 = (float)(dy + sh), fr = (float)r;
    for (int yy = y0; yy < y1; yy++) {
        const uint32_t *sp = src + (int64_t)(yy - dy) * sstride - dx;
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        int band = r > 0 && ((yy - dy < r) || (dy + sh - 1 - yy < r));
        for (int xx = x0; xx < x1; xx++) {
            int av = a;
            if (band && (xx - dx < r || dx + sw - 1 - xx < r))
                av = (int)(rr_cov(xx + .5f, yy + .5f, fx0, fy0, fx1, fy1, fr) * (float)a + .5f);
            if (av >= 255) p[xx] = sp[xx];
            else if (av > 0) p[xx] = gfx_mix(p[xx], sp[xx], (uint32_t)av);
        }
    }
}

/* Bilinear ARGB sample (premultiplied on the fly).  fx,fy in 16.16. */
static inline void samp_argb(const uint32_t *src, int sw, int sh, int fx, int fy,
                             uint32_t *oa, uint32_t *orr, uint32_t *og, uint32_t *ob) {
    if (fx < 0) fx = 0;
    if (fy < 0) fy = 0;
    int ix = fx >> 16, iy = fy >> 16; uint32_t tx = (uint32_t)(fx >> 8) & 255, ty = (uint32_t)(fy >> 8) & 255;
    if (ix >= sw - 1) { ix = sw - 1; tx = 0; }
    if (iy >= sh - 1) { iy = sh - 1; ty = 0; }
    int ix2 = MIN(ix + 1, sw - 1), iy2 = MIN(iy + 1, sh - 1);
    uint32_t c[4] = { src[iy * sw + ix], src[iy * sw + ix2], src[iy2 * sw + ix], src[iy2 * sw + ix2] };
    uint32_t wgt[4] = { (256 - tx) * (256 - ty), tx * (256 - ty), (256 - tx) * ty, tx * ty };
    uint32_t A = 0, Rr = 0, G = 0, B = 0;
    for (int k = 0; k < 4; k++) {
        uint32_t al = c[k] >> 24;
        A += al * wgt[k];
        Rr += ((c[k] >> 16) & 255) * al / 255 * wgt[k];
        G += ((c[k] >> 8) & 255) * al / 255 * wgt[k];
        B += (c[k] & 255) * al / 255 * wgt[k];
    }
    *oa = A >> 16; *orr = Rr >> 16; *og = G >> 16; *ob = B >> 16;
}

void gfx_blit_argb(gfx_surface_t *s, int dx, int dy, int dw, int dh,
                   const uint32_t *src, int sw, int sh, int a) {
    if (dw <= 0 || dh <= 0 || !src) return;
    int x0 = MAX(dx, s->cx0), y0 = MAX(dy, s->cy0);
    int x1 = MIN(dx + dw, s->cx1), y1 = MIN(dy + dh, s->cy1);
    int sx = (int)(((int64_t)sw << 16) / dw), sy = (int)(((int64_t)sh << 16) / dh);
    for (int yy = y0; yy < y1; yy++) {
        int fy = (int)(((int64_t)(yy - dy) * sy) + sy / 2 - 32768);
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        for (int xx = x0; xx < x1; xx++) {
            int fx = (int)(((int64_t)(xx - dx) * sx) + sx / 2 - 32768);
            uint32_t A, R, G, B;
            samp_argb(src, sw, sh, fx, fy, &A, &R, &G, &B);
            A = A * (uint32_t)a / 255;
            if (!A) continue;
            uint32_t bg = p[xx];
            uint32_t ia = 255 - A, k = (uint32_t)a;
            uint32_t r2 = (R * k / 255) + ((bg >> 16) & 255) * ia / 255;
            uint32_t g2 = (G * k / 255) + ((bg >> 8) & 255) * ia / 255;
            uint32_t b2 = (B * k / 255) + (bg & 255) * ia / 255;
            p[xx] = (MIN(r2, 255u) << 16) | (MIN(g2, 255u) << 8) | MIN(b2, 255u);
        }
    }
}

void gfx_blit_premul(gfx_surface_t *s, int dx, int dy, int dw, int dh,
                     const uint32_t *src, int sw, int sh, int sstride, int a) {
    if (dw <= 0 || dh <= 0 || !src || a <= 0) return;
    int x0 = MAX(dx, s->cx0), y0 = MAX(dy, s->cy0);
    int x1 = MIN(dx + dw, s->cx1), y1 = MIN(dy + dh, s->cy1);
    int same = dw == sw && dh == sh;
    int64_t sx = ((int64_t)sw << 16) / dw, sy = ((int64_t)sh << 16) / dh;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        int iy = yy - dy, iy2 = iy; uint32_t ty = 0;
        if (!same) {
            int64_t fy = (yy - dy) * sy + sy / 2 - 32768; if (fy < 0) fy = 0;
            iy = (int)(fy >> 16); ty = (uint32_t)(fy >> 8) & 255;
            if (iy >= sh - 1) { iy = sh - 1; ty = 0; }
            iy2 = MIN(iy + 1, sh - 1);
        }
        const uint32_t *r0 = src + (int64_t)iy * sstride, *r1 = src + (int64_t)iy2 * sstride;
        for (int xx = x0; xx < x1; xx++) {
            uint32_t c;
            if (same) c = r0[xx - dx];
            else {   /* bilinear filtering is exact on premultiplied channels */
                int64_t fx = (xx - dx) * sx + sx / 2 - 32768; if (fx < 0) fx = 0;
                int ix = (int)(fx >> 16); uint32_t tx = (uint32_t)(fx >> 8) & 255;
                if (ix >= sw - 1) { ix = sw - 1; tx = 0; }
                int ix2 = MIN(ix + 1, sw - 1);
                uint32_t q[4] = { r0[ix], r0[ix2], r1[ix], r1[ix2] };
                uint32_t wq[4] = { (256 - tx) * (256 - ty), tx * (256 - ty), (256 - tx) * ty, tx * ty };
                uint32_t ch[4] = { 0, 0, 0, 0 };
                for (int k = 0; k < 4; k++)
                    for (int b = 0; b < 4; b++) ch[b] += ((q[k] >> (b * 8)) & 255) * wq[k];
                c = 0;
                for (int b = 0; b < 4; b++) c |= ((ch[b] >> 16) & 255) << (b * 8);
            }
            uint32_t sa = c >> 24;
            if (a < 255) {           /* fade: scale every premultiplied channel */
                uint32_t k = (uint32_t)a;
                c = (((c >> 24) * k / 255) << 24) | ((((c >> 16) & 255) * k / 255) << 16) |
                    ((((c >> 8) & 255) * k / 255) << 8) | ((c & 255) * k / 255);
                sa = c >> 24;
            }
            if (sa == 255) { p[xx] = c & 0xFFFFFF; continue; }
            if (!sa && !(c & 0xFFFFFF)) continue;
            uint32_t bg = p[xx], ia = 255 - sa;
            uint32_t r2 = ((c >> 16) & 255) + ((bg >> 16) & 255) * ia / 255;
            uint32_t g2 = ((c >> 8) & 255) + ((bg >> 8) & 255) * ia / 255;
            uint32_t b2 = (c & 255) + (bg & 255) * ia / 255;
            p[xx] = (MIN(r2, 255u) << 16) | (MIN(g2, 255u) << 8) | MIN(b2, 255u);
        }
    }
}

void gfx_blit_scaled(gfx_surface_t *s, int dx, int dy, int dw, int dh,
                     const uint32_t *src, int sw, int sh, int sstride, int r, int a) {
    if (dw <= 0 || dh <= 0 || !src) return;
    if (r * 2 > dw) r = dw / 2;
    if (r * 2 > dh) r = dh / 2;
    int x0 = MAX(dx, s->cx0), y0 = MAX(dy, s->cy0);
    int x1 = MIN(dx + dw, s->cx1), y1 = MIN(dy + dh, s->cy1);
    int64_t sx = ((int64_t)sw << 16) / dw, sy = ((int64_t)sh << 16) / dh;
    float fx0 = (float)dx, fy0 = (float)dy, fx1 = (float)(dx + dw), fy1 = (float)(dy + dh), fr = (float)r;
    for (int yy = y0; yy < y1; yy++) {
        int64_t fy = (yy - dy) * sy + sy / 2 - 32768; if (fy < 0) fy = 0;
        int iy = (int)(fy >> 16); uint32_t ty = (uint32_t)(fy >> 8) & 255;
        if (iy >= sh - 1) { iy = sh - 1; ty = 0; }
        int iy2 = MIN(iy + 1, sh - 1);
        const uint32_t *r0 = src + (int64_t)iy * sstride, *r1 = src + (int64_t)iy2 * sstride;
        uint32_t *p = &s->px[(int64_t)yy * s->stride];
        int band = r > 0 && ((yy - dy < r) || (dy + dh - 1 - yy < r));
        for (int xx = x0; xx < x1; xx++) {
            int64_t fx = (xx - dx) * sx + sx / 2 - 32768; if (fx < 0) fx = 0;
            int ix = (int)(fx >> 16); uint32_t tx = (uint32_t)(fx >> 8) & 255;
            if (ix >= sw - 1) { ix = sw - 1; tx = 0; }
            int ix2 = MIN(ix + 1, sw - 1);
            uint32_t top = gfx_mix(r0[ix], r0[ix2], tx), bot = gfx_mix(r1[ix], r1[ix2], tx);
            uint32_t c = gfx_mix(top, bot, ty);
            int av = a;
            if (band && (xx - dx < r || dx + dw - 1 - xx < r))
                av = (int)(rr_cov(xx + .5f, yy + .5f, fx0, fy0, fx1, fy1, fr) * (float)a + .5f);
            if (av >= 255) p[xx] = c; else if (av > 0) p[xx] = gfx_mix(p[xx], c, (uint32_t)av);
        }
    }
}

/* ── Text ──────────────────────────────────────────────────────────────── */
static int glyph_index(uint32_t cp) {
    if (cp >= 32 && cp < 127) return (int)cp - 32;
    for (int i = 95; i < gfx_font_ncps; i++) if (gfx_font_cps[i] == cp) return i;
    return '?' - 32;
}
static uint32_t utf8_next(const char **ps, const char *end) {
    const uint8_t *p = (const uint8_t *)*ps;
    uint32_t c = *p++;
    if (c >= 0xC0 && c < 0xE0 && (const char *)p < end) { c = ((c & 0x1F) << 6) | (*p++ & 0x3F); }
    else if (c >= 0xE0 && c < 0xF0 && (const char *)p + 1 < end) { c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
    else if (c >= 0xF0 && (const char *)p + 2 < end) { c = ((c & 0x07) << 18) | ((p[0] & 0x3F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); p += 3; }
    *ps = (const char *)p;
    return c;
}
/* Mild contrast correction: with linear blending light-on-dark text looks thin,
 * so mid-range coverage values are boosted. */
static uint8_t g_cov_lut[256]; static int g_lut_ok = 0;
static void lut_init(void) {
    for (int i = 0; i < 256; i++) {
        int boost = 255 - (255 - i) * (255 - i) / 255;
        g_cov_lut[i] = (uint8_t)((i * 2 + boost) / 3);
    }
    g_lut_ok = 1;
}

int gfx_glyph(gfx_surface_t *s, int font, int x, int y, uint32_t cp, uint32_t c, int a) {
    if (!g_lut_ok) lut_init();
    const gfx_font_t *f = &gfx_fonts[font];
    const gfx_glyph_t *g = &f->g[glyph_index(cp)];
    const uint8_t *bm = f->bits + g->off;
    int gx = x + g->xoff, gy = y + g->yoff;
    int r0 = MAX(0, s->cy0 - gy), r1 = MIN(g->h, s->cy1 - gy);
    int c0 = MAX(0, s->cx0 - gx), c1 = MIN(g->w, s->cx1 - gx);
    for (int r = r0; r < r1; r++) {
        uint32_t *p = &s->px[(int64_t)(gy + r) * s->stride + gx];
        const uint8_t *m = bm + r * g->w;
        for (int k = c0; k < c1; k++) {
            uint32_t cv = m[k]; if (!cv) continue;
            cv = (uint32_t)g_cov_lut[cv] * (uint32_t)a / 255u;
            p[k] = cv >= 255 ? c : gfx_mix(p[k], c, cv);
        }
    }
    return (g->adv64 + 32) >> 6;
}

int gfx_text_n(gfx_surface_t *s, int font, int x, int y, const char *str, int nbytes, uint32_t c, int a) {
    if (!str) return x;
    const char *end = str + nbytes; int x64 = x * 64;
    const gfx_font_t *f = &gfx_fonts[font];
    while (str < end && *str) {
        uint32_t cp = utf8_next(&str, end);
        gfx_glyph(s, font, (x64 + 32) >> 6, y, cp, c, a);
        x64 += f->g[glyph_index(cp)].adv64;
    }
    return (x64 + 32) >> 6;
}
int gfx_text(gfx_surface_t *s, int font, int x, int y, const char *str, uint32_t c, int a) {
    int n = 0; while (str && str[n]) n++;
    return gfx_text_n(s, font, x, y, str, n, c, a);
}
int gfx_text_wn(int font, const char *str, int nbytes) {
    if (!str) return 0;
    const char *end = str + nbytes; int x64 = 0;
    const gfx_font_t *f = &gfx_fonts[font];
    while (str < end && *str) { uint32_t cp = utf8_next(&str, end); x64 += f->g[glyph_index(cp)].adv64; }
    return (x64 + 32) >> 6;
}
int gfx_text_w(int font, const char *str) {
    int n = 0; while (str && str[n]) n++;
    return gfx_text_wn(font, str, n);
}
int gfx_text_fit(gfx_surface_t *s, int font, int x, int y, const char *str, int max_w, uint32_t c, int a) {
    int n = 0; while (str && str[n]) n++;
    if (gfx_text_wn(font, str, n) <= max_w) return gfx_text_n(s, font, x, y, str, n, c, a);
    int ell = gfx_text_w(font, "…");
    while (n > 0 && gfx_text_wn(font, str, n) + ell > max_w) {
        n--; while (n > 0 && ((uint8_t)str[n] & 0xC0) == 0x80) n--;   /* UTF-8 boundary */
    }
    int xe = gfx_text_n(s, font, x, y, str, n, c, a);
    return gfx_text(s, font, xe, y, "…", c, a);
}
int gfx_font_h(int font)   { return gfx_fonts[font].ascent + gfx_fonts[font].descent; }
int gfx_font_asc(int font) { return gfx_fonts[font].ascent; }
int gfx_mono_adv(int font) { return (gfx_fonts[font].g['M' - 32].adv64 + 32) >> 6; }
