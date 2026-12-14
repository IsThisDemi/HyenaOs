/* browser_lh.cpp — Browser HyenaOS con motore HTML/CSS reale (litehtml).
 *
 * document_container leggero che disegna in un buffer RGBA con:
 *   - stb_truetype  → font proporzionali reali (DejaVuSans.ttf)
 *   - stb_image     → immagini (PNG/JPEG/GIF/BMP)
 *   - BearSSL       → HTTPS
 * Renderizza la pagina in g_page e la blitta nella finestra /dev/wm (hyenawm).
 * Compilare con g++ -std=c++17, -I litehtml/include -Ikernel, link liblitehtml.a. */
#define _GNU_SOURCE
#include <litehtml.h>
#include <string>
#include <map>
#include <cstdio>
#include <cstring>
#include <cstdlib>

extern "C" {
#include "hyenawm.h"
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <time.h>
#include "bearssl.h"
#define STBI_NO_SIMD
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
}
#include "trust_anchors.c"   /* TAs[], TAs_NUM */

#define W 780
#define H 580
#define URLBAR_H 34
#define STATUS_H 20
#define MARGIN   0

/* ── Buffer pagina RGBA (0x00RRGGBB) ──────────────────────────────────────── */
static uint32_t *g_page = nullptr;
static int g_page_w = W, g_page_h = 0;

static inline void px_blend(int x, int y, uint32_t rgb, int a) {
    if (x < 0 || y < 0 || x >= g_page_w || y >= g_page_h || a <= 0) return;
    uint32_t *d = &g_page[(size_t)y * g_page_w + x];
    if (a >= 255) { *d = rgb; return; }
    uint32_t bg = *d;
    int br = (bg >> 16) & 0xff, bgc = (bg >> 8) & 0xff, bb = bg & 0xff;
    int fr = (rgb >> 16) & 0xff, fg = (rgb >> 8) & 0xff, fb = rgb & 0xff;
    int r = (fr * a + br * (255 - a)) / 255;
    int g = (fg * a + bgc * (255 - a)) / 255;
    int b = (fb * a + bb * (255 - a)) / 255;
    *d = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}
static void fill_rect(int x, int y, int w, int h, uint32_t rgb, int a = 255) {
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++) px_blend(xx, yy, rgb, a);
}

/* ── Font: stb_truetype ───────────────────────────────────────────────────── */
static stbtt_fontinfo g_ttf;
static unsigned char *g_ttf_data = nullptr;
static int g_ttf_ok = 0;

struct HFont { float scale; int ascent, descent, size, bold; };

static int load_ttf(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    g_ttf_data = (unsigned char *)malloc(n);
    if (fread(g_ttf_data, 1, n, f) != (size_t)n) { fclose(f); return 0; }
    fclose(f);
    if (!stbtt_InitFont(&g_ttf, g_ttf_data, stbtt_GetFontOffsetForIndex(g_ttf_data, 0))) return 0;
    g_ttf_ok = 1; return 1;
}

/* decodifica un carattere UTF-8, avanza *p */
static int utf8_next(const char **p) {
    const unsigned char *s = (const unsigned char *)*p;
    int c = *s;
    if (c < 0x80) { *p += 1; return c; }
    if ((c >> 5) == 0x6) { *p += 2; return ((c & 0x1f) << 6) | (s[1] & 0x3f); }
    if ((c >> 4) == 0xe) { *p += 3; return ((c & 0xf) << 12) | ((s[1] & 0x3f) << 6) | (s[2] & 0x3f); }
    if ((c >> 3) == 0x1e){ *p += 4; return ((c & 7) << 18) | ((s[1] & 0x3f) << 12) | ((s[2] & 0x3f) << 6) | (s[3] & 0x3f); }
    *p += 1; return c;
}

/* Cache degli avanzamenti (font units, indipendenti dalla size) — text_width è
 * chiamata moltissime volte da litehtml durante il layout. */
static std::map<int, int> g_adv;
static int adv_get(int cp) {
    auto it = g_adv.find(cp);
    if (it != g_adv.end()) return it->second;
    int adv, lsb; stbtt_GetCodepointHMetrics(&g_ttf, cp, &adv, &lsb);
    g_adv.emplace(cp, adv); return adv;
}

/* ── Cache dei glifi (rasterizzati una sola volta, non a ogni draw) ────────── */
struct Glyph { unsigned char *bmp; int w, h, xoff, yoff, adv; };
static std::map<uint64_t, Glyph> g_glyphs;
static const Glyph *glyph_get(int cp, int size) {
    uint64_t key = ((uint64_t)(uint32_t)size << 32) | (uint32_t)cp;
    auto it = g_glyphs.find(key);
    if (it != g_glyphs.end()) return &it->second;
    Glyph g; g.bmp = nullptr; g.w = g.h = g.xoff = g.yoff = 0;
    float scale = stbtt_ScaleForPixelHeight(&g_ttf, (float)size);
    g.bmp = stbtt_GetCodepointBitmap(&g_ttf, 0, scale, cp, &g.w, &g.h, &g.xoff, &g.yoff);
    int adv, lsb; stbtt_GetCodepointHMetrics(&g_ttf, cp, &adv, &lsb);
    g.adv = adv;
    auto res = g_glyphs.emplace(key, g);
    return &res.first->second;
}

/* ── Immagini caricate (url → RGBA) ───────────────────────────────────────── */
struct Img { unsigned char *rgba; int w, h; };
static std::map<std::string, Img> g_images;
#include <vector>
static std::vector<std::string> g_pending;   /* immagini da caricare (progressivo) */

/* ── Rete (HTTP/HTTPS) ────────────────────────────────────────────────────── */
static char g_cur_host[256] = "", g_cur_port[8] = "443", g_cur_scheme[8] = "https";

static int sock_read(void *ctx, unsigned char *b, size_t l) { ssize_t r = read(*(int*)ctx, b, l); return r <= 0 ? -1 : (int)r; }
static int sock_write(void *ctx, const unsigned char *b, size_t l) { ssize_t w = write(*(int*)ctx, b, l); return w <= 0 ? -1 : (int)w; }

/* ── Connessione PERSISTENTE (keep-alive) ─────────────────────────────────
 * Un browser vero non riapre la connessione per ogni risorsa: l'handshake TLS
 * (ECDHE + verifica catena X.509) costa più del trasferimento.  Qui teniamo una
 * connessione per host:porta e la riusiamo per tutte le richieste successive —
 * su una pagina con 50+ immagini significa 1 handshake invece di 50. */
static int  g_ka_fd = -1, g_ka_tls = 0, g_ka_ready = 0;
static char g_ka_host[256] = "", g_ka_port[8] = "";
static br_ssl_client_context g_sc; static br_x509_minimal_context g_xc;
static unsigned char g_iobuf[BR_SSL_BUFSIZE_BIDI];
static br_sslio_context g_ioc;

static void ka_close(void) {
    if (g_ka_fd >= 0) close(g_ka_fd);
    g_ka_fd = -1; g_ka_ready = 0; g_ka_host[0] = 0;
}

static int ka_open(const char *host, const char *port, int tls) {
    if (g_ka_ready && g_ka_tls == tls && !strcmp(g_ka_host, host) && !strcmp(g_ka_port, port))
        return 1;                                   /* riuso della connessione */
    ka_close();
    struct addrinfo hints, *res = 0; memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return 0;
    g_ka_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (g_ka_fd < 0 || connect(g_ka_fd, res->ai_addr, res->ai_addrlen) < 0) {
        freeaddrinfo(res); ka_close(); return 0;
    }
    freeaddrinfo(res);
    if (tls) {
        br_ssl_client_init_full(&g_sc, &g_xc, TAs, TAs_NUM);
        static const uint16_t su[] = { BR_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
            BR_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
            BR_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
            BR_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256 };
        br_ssl_engine_set_suites(&g_sc.eng, su, 4);
        br_ssl_engine_set_buffer(&g_sc.eng, g_iobuf, sizeof g_iobuf, 1);
        unsigned char seed[32];
        for (int i = 0; i < 4; i++) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
            unsigned long v = (unsigned long)ts.tv_nsec ^ ((unsigned long)ts.tv_sec << 20)
                            ^ ((unsigned long)i * 0x9E3779B9u);
            memcpy(seed + i * 8, &v, 8); }
        br_ssl_engine_inject_entropy(&g_sc.eng, seed, sizeof seed);
        br_ssl_client_reset(&g_sc, host, 0);
        br_sslio_init(&g_ioc, &g_sc.eng, sock_read, &g_ka_fd, sock_write, &g_ka_fd);
    }
    strncpy(g_ka_host, host, 255); g_ka_host[255] = 0;
    strncpy(g_ka_port, port, 7);   g_ka_port[7] = 0;
    g_ka_tls = tls; g_ka_ready = 1;
    return 1;
}

static int ka_read(char *b, int len) {
    if (len <= 0) return 0;
    return g_ka_tls ? br_sslio_read(&g_ioc, (unsigned char *)b, len)
                    : (int)read(g_ka_fd, b, len);
}
static int ka_write(const char *b, int len) {
    if (g_ka_tls) {
        if (br_sslio_write_all(&g_ioc, b, len) < 0) return -1;
        return br_sslio_flush(&g_ioc) < 0 ? -1 : len;
    }
    return (int)write(g_ka_fd, b, len);
}

/* Cerca (case-insensitive) un header e ne ritorna il valore intero, o -1. */
static int hdr_int(const char *buf, int hlen, const char *name) {
    int nl = (int)strlen(name);
    for (int i = 0; i + nl < hlen; i++) {
        if (!strncasecmp(buf + i, name, nl)) {
            int j = i + nl; while (j < hlen && (buf[j] == ' ' || buf[j] == ':')) j++;
            int v = 0, any = 0;
            while (j < hlen && buf[j] >= '0' && buf[j] <= '9') { v = v * 10 + (buf[j] - '0'); j++; any = 1; }
            if (any) return v;
        }
    }
    return -1;
}
static int hdr_has(const char *buf, int hlen, const char *name, const char *val) {
    int nl = (int)strlen(name), vl = (int)strlen(val);
    for (int i = 0; i + nl < hlen; i++)
        if (!strncasecmp(buf + i, name, nl))
            for (int j = i; j + vl < hlen && buf[j] != '\n'; j++)
                if (!strncasecmp(buf + j, val, vl)) return 1;
    return 0;
}

/* Scarica un URL completo in buf[]; ritorna offset del body (o -1). *plen = lunghezza body. */
static int url_fetch(const char *url, char *buf, int maxbuf, int *plen) {
    char scheme[8], host[256], port[8], path[512];
    const char *u = url; int tls = 1;
    if (!strncasecmp(u, "http://", 7)) { u += 7; tls = 0; strcpy(scheme,"http"); }
    else if (!strncasecmp(u, "https://", 8)) { u += 8; tls = 1; strcpy(scheme,"https"); }
    else strcpy(scheme, "https");
    int i = 0; while (u[i] && u[i] != '/' && u[i] != ':' && i < 255) { host[i] = u[i]; i++; } host[i] = 0;
    strcpy(port, tls ? "443" : "80");
    if (u[i] == ':') { i++; int k = 0; while (u[i] >= '0' && u[i] <= '9' && k < 7) port[k++] = u[i++]; port[k] = 0; }
    while (u[i] && u[i] != '/') i++;
    if (u[i] == '/') { strncpy(path, u + i, 511); path[511] = 0; } else strcpy(path, "/");

    for (int attempt = 0; attempt < 2; attempt++) {          /* 1 retry se la conn. riusata è morta */
        if (!ka_open(host, port, tls)) return -1;
        char req[700];
        snprintf(req, sizeof req,
                 "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: HyenaBrowser/2.0\r\n"
                 "Accept-Encoding: identity\r\nConnection: keep-alive\r\n\r\n", path, host);
        if (ka_write(req, (int)strlen(req)) < 0) { ka_close(); continue; }

        /* Header */
        int total = 0, off = -1;
        while (total < maxbuf - 1) {
            int n = ka_read(buf + total, maxbuf - 1 - total);
            if (n <= 0) break;
            total += n;
            void *h = memmem(buf, total, "\r\n\r\n", 4);
            if (h) { off = (int)((char *)h - buf) + 4; break; }
        }
        if (off < 0) { ka_close(); continue; }                /* conn. riusata morta → riprova */

        int clen    = hdr_int(buf, off, "Content-Length");
        int chunked = hdr_has(buf, off, "Transfer-Encoding", "chunked");
        int wantclose = hdr_has(buf, off, "Connection", "close");

        if (chunked) {
            /* Chunked transfer coding (RFC 9112 §7.1): "<hex size>\r\n<data>\r\n" …
             * terminated by a zero-size chunk.  Decoded in place (the write
             * cursor never passes the read cursor), so the connection stays
             * reusable instead of waiting for the server to close it. */
            int r = off, w = off, done = 0;
            for (;;) {
                int eol = -1;
                for (;;) {
                    for (int k = r; k + 1 < total; k++) if (buf[k] == '\r' && buf[k + 1] == '\n') { eol = k; break; }
                    if (eol >= 0 || total >= maxbuf - 1) break;
                    int n = ka_read(buf + total, maxbuf - 1 - total);
                    if (n <= 0) break;
                    total += n;
                }
                if (eol < 0) break;
                long sz = strtol(buf + r, NULL, 16);
                r = eol + 2;
                if (sz <= 0) {                                /* last chunk + final CRLF */
                    while (total < r + 2 && total < maxbuf - 1) { int n = ka_read(buf + total, maxbuf - 1 - total); if (n <= 0) break; total += n; }
                    done = 1;
                    break;
                }
                while (total < r + sz + 2 && total < maxbuf - 1) {
                    int n = ka_read(buf + total, maxbuf - 1 - total);
                    if (n <= 0) break;
                    total += n;
                }
                if (total < r + sz) { memmove(buf + w, buf + r, total - r); w += total - r; break; }
                memmove(buf + w, buf + r, sz); w += (int)sz; r += (int)sz + 2;
            }
            if (!done) wantclose = 1;
            total = w;
        } else if (clen >= 0) {                               /* corpo di lunghezza nota */
            while (total - off < clen && total < maxbuf - 1) {
                int want = clen - (total - off);
                if (want > maxbuf - 1 - total) want = maxbuf - 1 - total;
                int n = ka_read(buf + total, want);
                if (n <= 0) break;
                total += n;
            }
        } else {                                              /* chunked/sconosciuto: fino a EOF */
            int n;
            while (total < maxbuf - 1 && (n = ka_read(buf + total, maxbuf - 1 - total)) > 0) total += n;
            wantclose = 1;
        }
        if (wantclose) ka_close();                            /* la connessione non è riusabile */
        if (total <= off) { ka_close(); if (attempt == 0) continue; return -1; }

        strcpy(g_cur_scheme, scheme); strcpy(g_cur_host, host); strcpy(g_cur_port, port);
        if (plen) *plen = total - off;
        return off;
    }
    return -1;
}

/* Risolve una URL relativa a assoluta. */
static std::string resolve(const std::string &src) {
    if (!strncasecmp(src.c_str(), "http://", 7) || !strncasecmp(src.c_str(), "https://", 8)) return src;
    char full[600];
    if (src[0] == '/') snprintf(full, sizeof full, "%s://%s:%s%s", g_cur_scheme, g_cur_host, g_cur_port, src.c_str());
    else               snprintf(full, sizeof full, "%s://%s:%s/%s", g_cur_scheme, g_cur_host, g_cur_port, src.c_str());
    return std::string(full);
}

/* ── document_container ───────────────────────────────────────────────────── */
static std::string g_click_url;   /* impostato da on_anchor_click */

class hyena_container : public litehtml::document_container {
  public:
    litehtml::uint_ptr create_font(const litehtml::font_description &d, const litehtml::document *, litehtml::font_metrics *fm) override {
        HFont *f = new HFont();
        f->size = (int)d.size; f->bold = d.weight >= 600;
        f->scale = g_ttf_ok ? stbtt_ScaleForPixelHeight(&g_ttf, (float)d.size) : 0;
        int asc = 0, desc = 0, gap = 0;
        if (g_ttf_ok) stbtt_GetFontVMetrics(&g_ttf, &asc, &desc, &gap);
        f->ascent  = (int)(asc * f->scale);
        f->descent = (int)(-desc * f->scale);
        if (fm) {
            fm->font_size = (int)d.size;
            fm->ascent  = f->ascent;
            fm->descent = f->descent;
            fm->height  = (int)((asc - desc + gap) * f->scale);
            fm->x_height = fm->ascent / 2;
            fm->ch_width = f->size / 2;
            fm->draw_spaces = false;
            fm->sub_shift = fm->height / 5;
            fm->super_shift = fm->height / 3;
        }
        return (litehtml::uint_ptr)f;
    }
    void delete_font(litehtml::uint_ptr h) override { delete (HFont*)h; }

    litehtml::pixel_t text_width(const char *text, litehtml::uint_ptr h) override {
        HFont *f = (HFont*)h; if (!g_ttf_ok || !f) return (int)(strlen(text) * 8);
        float w = 0; const char *p = text;
        while (*p) w += adv_get(utf8_next(&p)) * f->scale;   /* avanzamenti cachati, no kerning */
        return (int)(w + 0.5f);
    }

    void draw_text(litehtml::uint_ptr, const char *text, litehtml::uint_ptr h, litehtml::web_color color, const litehtml::position &pos) override {
        HFont *f = (HFont*)h; if (!g_ttf_ok || !f) return;
        uint32_t rgb = ((uint32_t)color.red << 16) | ((uint32_t)color.green << 8) | color.blue;
        float x = pos.x; int baseline = pos.y + f->ascent;
        const char *p = text;
        while (*p) {
            int c = utf8_next(&p);
            const Glyph *g = glyph_get(c, f->size);   /* cache glifi + avanzamenti */
            if (g->bmp) {
                int ox = (int)x + g->xoff, oy = baseline + g->yoff;
                for (int yy = 0; yy < g->h; yy++)
                    for (int xx = 0; xx < g->w; xx++) {
                        int a = g->bmp[yy * g->w + xx];
                        if (a) { px_blend(ox + xx, oy + yy, rgb, a);
                                 if (f->bold) px_blend(ox + xx + 1, oy + yy, rgb, a); }
                    }
            }
            x += g->adv * f->scale;
        }
    }

    void draw_solid_fill(litehtml::uint_ptr, const litehtml::background_layer &layer, const litehtml::web_color &color) override {
        if (color.alpha == 0) return;
        const litehtml::position &b = layer.border_box;
        uint32_t rgb = ((uint32_t)color.red << 16) | ((uint32_t)color.green << 8) | color.blue;
        fill_rect(b.x, b.y, b.width, b.height, rgb, color.alpha);
    }

    void draw_borders(litehtml::uint_ptr, const litehtml::borders &b, const litehtml::position &pos, bool) override {
        auto line = [&](int x, int y, int w, int h, const litehtml::web_color &c) {
            if (c.alpha == 0 || w <= 0 || h <= 0) return;
            fill_rect(x, y, w, h, ((uint32_t)c.red<<16)|((uint32_t)c.green<<8)|c.blue, c.alpha);
        };
        if ((int)b.top.width > 0)    line(pos.x, pos.y, pos.width, b.top.width, b.top.color);
        if ((int)b.bottom.width > 0) line(pos.x, pos.y + pos.height - b.bottom.width, pos.width, b.bottom.width, b.bottom.color);
        if ((int)b.left.width > 0)   line(pos.x, pos.y, b.left.width, pos.height, b.left.color);
        if ((int)b.right.width > 0)  line(pos.x + pos.width - b.right.width, pos.y, b.right.width, pos.height, b.right.color);
    }

    /* Differito: registra l'URL (placeholder size 0) e lo mette in coda; il
     * caricamento avviene in background nel main loop (rendering progressivo). */
    void load_image(const char *src, const char *baseurl, bool) override {
        std::string url = resolve(src);
        if (g_images.count(url)) return;
        g_images[url] = Img{nullptr, 0, 0};
        g_pending.push_back(url);
    }
    void get_image_size(const char *src, const char *baseurl, litehtml::size &sz) override {
        std::string url = resolve(src);
        auto it = g_images.find(url);
        if (it != g_images.end() && it->second.rgba) { sz.width = it->second.w; sz.height = it->second.h; }
        else { sz.width = 0; sz.height = 0; }
    }
    void draw_image(litehtml::uint_ptr, const litehtml::background_layer &layer, const std::string &url, const std::string &) override {
        std::string full = resolve(url);
        auto it = g_images.find(full);
        if (it == g_images.end() || !it->second.rgba) return;
        Img &im = it->second;
        const litehtml::position &b = layer.border_box;
        int dw = b.width, dh = b.height;
        if (dw <= 0 || dh <= 0) { dw = im.w; dh = im.h; }
        for (int yy = 0; yy < dh; yy++)
            for (int xx = 0; xx < dw; xx++) {
                int sx = xx * im.w / dw, sy = yy * im.h / dh;
                unsigned char *p = im.rgba + ((size_t)sy * im.w + sx) * 4;
                px_blend(b.x + xx, b.y + yy, ((uint32_t)p[0]<<16)|((uint32_t)p[1]<<8)|p[2], p[3]);
            }
    }

    void draw_list_marker(litehtml::uint_ptr, const litehtml::list_marker &m) override {
        uint32_t rgb = ((uint32_t)m.color.red<<16)|((uint32_t)m.color.green<<8)|m.color.blue;
        int r = m.pos.height / 3; if (r < 2) r = 2;
        int cx = m.pos.x + r, cy = m.pos.y + m.pos.height / 2;
        for (int yy = -r; yy <= r; yy++) for (int xx = -r; xx <= r; xx++)
            if (xx*xx + yy*yy <= r*r) px_blend(cx + xx, cy + yy, rgb, 255);
    }

    void on_anchor_click(const char *url, const litehtml::element::ptr &) override { g_click_url = url; }
    void set_cursor(const char *) override {}
    litehtml::pixel_t pt_to_px(float pt) const override { return (int)(pt * 96.0f / 72.0f + 0.5f); }
    litehtml::pixel_t get_default_font_size() const override { return 16; }
    const char *get_default_font_name() const override { return "DejaVu Sans"; }
    void get_viewport(litehtml::position &v) const override { v.x = 0; v.y = 0; v.width = W; v.height = H - URLBAR_H - STATUS_H; }
    void get_media_features(litehtml::media_features &m) const override {
        m.type = litehtml::media_type_screen; m.width = W; m.height = H - URLBAR_H - STATUS_H;
        m.device_width = W; m.device_height = H; m.color = 8;
    }
    void get_language(std::string &, std::string &) const override {}
    litehtml::element::ptr create_element(const char *, const litehtml::string_map &, const litehtml::document::ptr &) override { return nullptr; }
    void link(const litehtml::document::ptr &, const litehtml::element::ptr &) override {}
    void transform_text(std::string &, litehtml::text_transform) override {}
    void set_clip(const litehtml::position &, const litehtml::border_radiuses &) override {}
    void del_clip() override {}
    void set_caption(const char *) override {}
    void set_base_url(const char *) override {}
    void import_css(std::string &, const std::string &, std::string &) override {}
    void draw_linear_gradient(litehtml::uint_ptr, const litehtml::background_layer &, const litehtml::background_layer::linear_gradient &) override {}
    void draw_radial_gradient(litehtml::uint_ptr, const litehtml::background_layer &, const litehtml::background_layer::radial_gradient &) override {}
    void draw_conic_gradient(litehtml::uint_ptr, const litehtml::background_layer &, const litehtml::background_layer::conic_gradient &) override {}
    void on_mouse_event(const litehtml::element::ptr &, litehtml::mouse_event) override {}
};

/* ── Stato browser ────────────────────────────────────────────────────────── */
static char g_url[512] = "example.com";
static char g_status[200] = "";
static int  g_scroll = 0;
static hyena_container g_container;
static litehtml::document::ptr g_doc;

static char g_hist[64][512]; static int g_hlen = 0, g_hpos = -1;

/* (Ri)renderizza il documento corrente nel buffer g_page. */
static void render_current(void) {
    if (!g_doc) return;
    g_doc->render(W);
    g_page_h = g_doc->height(); if (g_page_h < H) g_page_h = H; if (g_page_h > 20000) g_page_h = 20000;
    free(g_page);
    g_page = (uint32_t*)malloc((size_t)g_page_w * g_page_h * 4);
    for (int i = 0; i < g_page_w * g_page_h; i++) g_page[i] = 0xFFFFFF;
    litehtml::position clip(0, 0, W, g_page_h);
    g_doc->draw((litehtml::uint_ptr)0, 0, 0, &clip);
}

/* Scarica e decodifica UNA immagine (in background); preserva l'host di pagina. */
static void fetch_image_now(const std::string &url) {
    char sh[8], hh[256], pp[8];
    strcpy(sh, g_cur_scheme); strcpy(hh, g_cur_host); strcpy(pp, g_cur_port);
    static char ibuf[600000]; int blen = 0;
    int off = url_fetch(url.c_str(), ibuf, sizeof ibuf, &blen);
    if (off >= 0 && blen > 0) {
        int w = 0, h = 0, n;
        unsigned char *px = stbi_load_from_memory((unsigned char*)ibuf + off, blen, &w, &h, &n, 4);
        if (px) { g_images[url].rgba = px; g_images[url].w = w; g_images[url].h = h; }
    }
    strcpy(g_cur_scheme, sh); strcpy(g_cur_host, hh); strcpy(g_cur_port, pp);
}

static void navigate(void) {
    static char raw[2600000]; int blen = 0;
    /* normalizza: se manca lo schema, prova https */
    char full[512];
    if (strncasecmp(g_url, "http://", 7) && strncasecmp(g_url, "https://", 8))
        snprintf(full, sizeof full, "https://%s", g_url);
    else { strncpy(full, g_url, 511); full[511] = 0; }
    snprintf(g_status, sizeof g_status, "Caricamento %s ...", full);
    int off = url_fetch(full, raw, sizeof raw, &blen);
    if (off < 0) { snprintf(g_status, sizeof g_status, "Errore: %s", full); g_doc = nullptr; return; }
    for (auto &kv : g_images) if (kv.second.rgba) stbi_image_free(kv.second.rgba);
    g_images.clear(); g_pending.clear();
    std::string html(raw + off, blen);
    g_doc = litehtml::document::createFromString(html.c_str(), &g_container);
    render_current();                 /* primo render: testo subito (immagini differite) */
    g_scroll = 0;
    snprintf(g_status, sizeof g_status, "%s — %d px%s", full, g_page_h,
             g_pending.empty() ? "" : " — carico immagini...");
}
static void go(void) {
    if (g_hpos >= 0 && !strcmp(g_hist[g_hpos], g_url)) { navigate(); return; }
    g_hlen = g_hpos + 1;
    if (g_hlen >= 64) { for (int i = 1; i < 64; i++) strcpy(g_hist[i-1], g_hist[i]); g_hlen = 63; if (g_hpos>0) g_hpos--; }
    strncpy(g_hist[g_hlen], g_url, 511); g_hist[g_hlen][511]=0; g_hlen++; g_hpos = g_hlen - 1;
    navigate();
}

static void redraw(hwm_win *win) {
    /* contenuto: blit di g_page con offset scroll */
    int cy0 = URLBAR_H, ch = H - URLBAR_H - STATUS_H;
    for (int y = 0; y < ch; y++) {
        int py = y + g_scroll;
        for (int x = 0; x < W; x++) {
            uint32_t c = (g_page && py < g_page_h) ? g_page[(size_t)py * g_page_w + x] : 0xFFFFFF;
            hwm_pixel(win, x, cy0 + y, c);
        }
    }
    hwm_fill(win, 0, 0, W, URLBAR_H, HWM_RGB(0x2a,0x2a,0x3e));
    hwm_fill(win, 6, 6, W-12, URLBAR_H-12, HWM_RGB(0xff,0xff,0xff));
    hwm_text(win, 12, 11, g_url, HWM_RGB(0x10,0x10,0x10), 2);
    hwm_fill(win, 0, H-STATUS_H, W, STATUS_H, HWM_RGB(0xe8,0xe8,0xf0));
    hwm_text(win, 6, H-STATUS_H+4, g_status, HWM_RGB(0x40,0x40,0x50), 1);
    hwm_present(win);
}

static void do_scroll(int d) {
    int maxs = g_page_h - (H - URLBAR_H - STATUS_H); if (maxs < 0) maxs = 0;
    g_scroll -= d * 40; if (g_scroll < 0) g_scroll = 0; if (g_scroll > maxs) g_scroll = maxs;
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0]) { strncpy(g_url, argv[1], 511); g_url[511] = 0; }
    if (!load_ttf("/data/fonts/DejaVuSans.ttf")) { /* fallback: prosegue con font a blocchi */ }

    /* Modalità bench headless: fetch + render, stampa i tempi, esce. */
    if (argc > 2 && !strcmp(argv[2], "bench")) {
        static char raw[2600000]; int blen = 0;
        char full[512]; snprintf(full, sizeof full, "%s%s",
            (strncasecmp(g_url,"http",4)?"https://":""), g_url);
        struct timespec a,b;
        clock_gettime(CLOCK_MONOTONIC,&a);
        int off = url_fetch(full, raw, sizeof raw, &blen);
        clock_gettime(CLOCK_MONOTONIC,&b);
        printf("BENCH: fetch %d B in %ld ms\n", blen, (b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000); fflush(stdout);
        if (off<0){printf("BENCH: fetch FAIL\n");return 1;}
        std::string html(raw+off, blen);
        clock_gettime(CLOCK_MONOTONIC,&a);
        g_doc = litehtml::document::createFromString(html.c_str(), &g_container);
        clock_gettime(CLOCK_MONOTONIC,&b);
        printf("BENCH: parse+CSS %ld ms\n",(b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000); fflush(stdout);
        clock_gettime(CLOCK_MONOTONIC,&a);
        g_doc->render(W);
        clock_gettime(CLOCK_MONOTONIC,&b);
        printf("BENCH: render(layout) %ld ms, altezza %d px, %d img\n",(b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000, g_doc->height(), (int)g_images.size()); fflush(stdout);
        clock_gettime(CLOCK_MONOTONIC,&a);
        render_current();
        clock_gettime(CLOCK_MONOTONIC,&b);
        printf("BENCH: draw %ld ms\n",(b.tv_sec-a.tv_sec)*1000+(b.tv_nsec-a.tv_nsec)/1000000); fflush(stdout);
        printf("BENCH: done\n"); return 0;
    }

    hwm_win win;
    if (hwm_open(&win, W, H, "HyenaBrowser (litehtml)") != 0) return 1;
    go();
    redraw(&win);
    int running = 1;
    while (running) {
        hwm_event ev; int dirty = 0;
        while (hwm_poll(&win, &ev)) {
            if (ev.type == HWM_CLOSE) { running = 0; break; }
            else if (ev.type == HWM_SCROLL) { do_scroll(ev.value); dirty = 1; }
            else if (ev.type == HWM_BUTTON && ev.code == 0 && ev.value == 1 && ev.y >= URLBAR_H && g_doc) {
                g_click_url.clear();
                int px = ev.x, py = ev.y - URLBAR_H + g_scroll;
                g_doc->on_lbutton_down(px, py, ev.x, ev.y, [](const litehtml::position&){});
                g_doc->on_lbutton_up(px, py, ev.x, ev.y, [](const litehtml::position&){});
                if (!g_click_url.empty()) {
                    std::string full = resolve(g_click_url);
                    strncpy(g_url, full.c_str(), 511); g_url[511] = 0; go(); dirty = 1;
                }
            }
            else if (ev.type == HWM_KEY) {
                int c = ev.code, l = (int)strlen(g_url);
                if      (c == '\r' || c == '\n') { go(); dirty = 1; }
                else if (c == 8 || c == 127) { if (l > 0) g_url[l-1] = 0; dirty = 1; }
                else if (c == '\x12') { do_scroll(-3); dirty = 1; }
                else if (c == '\x11') { do_scroll(3); dirty = 1; }
                else if (c == '\x1C') { if (g_hpos > 0) { g_hpos--; strcpy(g_url, g_hist[g_hpos]); navigate(); dirty=1; } }
                else if (c == '\x1D') { if (g_hpos < g_hlen-1) { g_hpos++; strcpy(g_url, g_hist[g_hpos]); navigate(); dirty=1; } }
                else if (c >= 32 && c < 127) { if (l < 511) { g_url[l] = (char)c; g_url[l+1] = 0; } dirty = 1; }
            }
        }
        /* Caricamento progressivo immagini: una per iterazione (UI reattiva),
         * ri-render ogni po' di immagini e quando finiscono. */
        if (!g_pending.empty()) {
            std::string url = g_pending.back(); g_pending.pop_back();
            fetch_image_now(url);
            static int since = 0; since++;
            snprintf(g_status, sizeof g_status, "Immagini: %d rimaste", (int)g_pending.size());
            if (g_pending.empty() || since >= 5) { since = 0; render_current(); }
            dirty = 1;
        }
        if (dirty) redraw(&win);
        struct timespec ts = { 0, 20000000L }; nanosleep(&ts, 0);
    }
    hwm_close(&win);
    return 0;
}
