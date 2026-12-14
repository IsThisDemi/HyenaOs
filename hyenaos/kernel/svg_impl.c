/* svg_impl.c — SVG icons for the desktop shell, through nanosvg (zlib licence,
 * vendor/nanosvg).  Freestanding: kernel/svg_stubs provides the bits of the C
 * library it needs. */
#include <stdint.h>
#define NANOSVG_IMPLEMENTATION
#define NANOSVGRAST_IMPLEMENTATION
#include "../vendor/nanosvg/nanosvg.h"
#include "../vendor/nanosvg/nanosvgrast.h"

/* ── <use> ──────────────────────────────────────────────────────────────
 * nanosvg has no <use>; icon themes (deepin's bloom: two icons out of three)
 * draw with it.  Before parsing, each <use href="#id" …> is replaced by
 *   <g transform="T translate(x,y)" other-attributes>copy of #id</g>
 * as the SVG specification defines it, repeating for nested uses.  Uses that
 * carry a filter (shadows, which nanosvg cannot draw) are dropped. */
typedef struct { char *p; int n, cap; } sbuf_t;
static int sb_put(sbuf_t *b, const char *s, int n) {
    if (b->n + n + 1 > b->cap) {
        int nc = (b->n + n + 1) * 2; char *np = realloc(b->p, (unsigned long)nc);
        if (!np) return 0;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->n, s, (unsigned long)n); b->n += n; b->p[b->n] = 0;
    return 1;
}
static int is_name(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':' || c == '.'; }
/* End of the element whose start tag begins at `s` (one past its last char). */
static const char *elem_end(const char *s, const char *lim) {
    char tag[32]; int k = 0; const char *p = s + 1;
    while (p < lim && is_name(*p) && k < 31) tag[k++] = *p++;
    tag[k] = 0;
    const char *gt = p; char q = 0;
    while (gt < lim && (q || *gt != '>')) { if (*gt == '"' || *gt == '\'') q = q == *gt ? 0 : q ? q : *gt; gt++; }
    if (gt >= lim) return 0;
    if (gt[-1] == '/') return gt + 1;                      /* <tag … /> */
    int depth = 1; p = gt + 1;
    while (p < lim) {
        if (*p == '<') {
            int close = p[1] == '/'; const char *t = p + 1 + close;
            if (!strncmp(t, tag, (unsigned long)k) && !is_name(t[k])) {
                const char *e = t + k; q = 0;
                while (e < lim && (q || *e != '>')) { if (*e == '"' || *e == '\'') q = q == *e ? 0 : q ? q : *e; e++; }
                if (e >= lim) return 0;
                if (close) { if (--depth == 0) return e + 1; }
                else if (e[-1] != '/') depth++;
                p = e + 1; continue;
            }
        }
        p++;
    }
    return 0;
}
/* The element with id="id" in [doc, lim). */
static const char *find_id(const char *doc, const char *lim, const char *id, int idn) {
    for (const char *p = doc; p + idn + 5 < lim; p++) {
        if (strncmp(p, "id=", 3) || (p > doc && is_name(p[-1]))) continue;
        char q = p[3]; if (q != '"' && q != '\'') continue;
        if (strncmp(p + 4, id, (unsigned long)idn) || p[4 + idn] != q) continue;
        const char *s = p; while (s > doc && *s != '<') s--;
        if (*s == '<' && s[1] != '/' && s[1] != '!') return s;
    }
    return 0;
}
static char *expand_uses(const char *in, int len, int *outlen) {
    sbuf_t b = { 0, 0, 0 };
    const char *src = in; int slen = len; char *prev = 0;
    for (int pass = 0; pass < 4; pass++) {
        b.p = 0; b.n = b.cap = 0;
        int changed = 0;
        const char *p = src, *lim = src + slen, *last = src;
        while (p < lim) {
            if (!(p[0] == '<' && !strncmp(p + 1, "use", 3) && (p[4] == ' ' || p[4] == '\n' || p[4] == '\t' || p[4] == '/'))) { p++; continue; }
            const char *e = elem_end(p, lim);
            if (!e) break;
            /* attributes of the <use> start tag */
            char href[96] = "", tr[256] = "", x[32] = "0", y[32] = "0"; int filtered = 0;
            sbuf_t other = { 0, 0, 0 };
            const char *a = p + 4;
            while (a < e && *a != '>') {
                while (a < e && (*a == ' ' || *a == '\n' || *a == '\t' || *a == '\r')) a++;
                if (!is_name(*a)) { a++; continue; }
                const char *ns = a; while (a < e && is_name(*a)) a++;
                int nn = (int)(a - ns);
                while (a < e && *a == ' ') a++;
                if (*a != '=') continue;
                a++; while (a < e && *a == ' ') a++;
                char q = *a; if (q != '"' && q != '\'') continue;
                const char *vs = ++a; while (a < e && *a != q) a++;
                int vn = (int)(a - vs); a++;
                #define IS(n) (nn == (int)sizeof(n) - 1 && !strncmp(ns, n, sizeof(n) - 1))
                if (IS("xlink:href") || IS("href")) { int k = vn < 95 ? vn : 95; memcpy(href, vs, (unsigned long)k); href[k] = 0; }
                else if (IS("transform")) { int k = vn < 255 ? vn : 255; memcpy(tr, vs, (unsigned long)k); tr[k] = 0; }
                else if (IS("filter")) filtered = 1;
                else if (IS("x")) { int k = vn < 31 ? vn : 31; memcpy(x, vs, (unsigned long)k); x[k] = 0; }
                else if (IS("y")) { int k = vn < 31 ? vn : 31; memcpy(y, vs, (unsigned long)k); y[k] = 0; }
                else if (!IS("width") && !IS("height") && !IS("id")) { sb_put(&other, " ", 1); sb_put(&other, ns, (int)(vs + vn + 1 - ns)); }
                #undef IS
            }
            const char *ref = href[0] == '#' ? find_id(src, lim, href + 1, (int)strlen(href + 1)) : 0;
            const char *re = ref ? elem_end(ref, lim) : 0;
            sb_put(&b, last, (int)(p - last));
            /* A filtered <use> is a shadow pass (blur, inner shadow): nanosvg would
             * paint it as a solid shape over the real one, so it is left out. */
            if (filtered) changed = 1;
            else if (ref && re && !(ref <= p && p < re)) {              /* not a use inside what it references */
                sb_put(&b, "<g transform=\"", 14); sb_put(&b, tr, (int)strlen(tr));
                sb_put(&b, " translate(", 11); sb_put(&b, x, (int)strlen(x)); sb_put(&b, ",", 1);
                sb_put(&b, y, (int)strlen(y)); sb_put(&b, ")\"", 2);
                if (other.p) sb_put(&b, other.p, other.n);
                sb_put(&b, ">", 1); sb_put(&b, ref, (int)(re - ref)); sb_put(&b, "</g>", 4);
                changed = 1;
            }
            if (other.p) free(other.p);
            p = last = e;
        }
        sb_put(&b, last, (int)(lim - last));
        if (prev) free(prev);
        prev = b.p; src = b.p; slen = b.n;
        if (!changed || !b.p) break;
    }
    *outlen = slen;
    return prev;
}

/* Renders the SVG text (`len` bytes) into a size×size ARGB image (straight
 * alpha), fitted and centred.  Returns NULL on failure; free with krealloc_free. */
uint32_t *svg_render(const char *text, int len, int size) {
    int xl = 0;
    char *buf = expand_uses(text, len, &xl);
    if (!buf) return 0;
    NSVGimage *im = nsvgParse(buf, "px", 96.0f);        /* parses in place */
    free(buf);
    if (!im) return 0;
    uint32_t *out = 0;
    if (im->width > 0 && im->height > 0) {
        float sc = (float)size / (im->width > im->height ? im->width : im->height);
        float tx = (size - im->width * sc) / 2, ty = (size - im->height * sc) / 2;
        unsigned char *rgba = malloc((unsigned long)size * size * 4);
        NSVGrasterizer *r = nsvgCreateRasterizer();
        if (rgba && r) {
            memset(rgba, 0, (unsigned long)size * size * 4);
            nsvgRasterize(r, im, tx, ty, sc, rgba, size, size, size * 4);
            out = (uint32_t *)rgba;                       /* convert in place: RGBA bytes → ARGB words */
            for (int i = 0; i < size * size; i++) {
                unsigned char *p = rgba + i * 4;
                out[i] = (uint32_t)p[3] << 24 | (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
            }
            rgba = 0;
        }
        if (rgba) free(rgba);
        if (r) nsvgDeleteRasterizer(r);
    }
    nsvgDelete(im);
    return out;
}
