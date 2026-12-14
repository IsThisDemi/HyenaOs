/* term.c — terminal emulator rendered into a window surface.
 *
 * Supports the subset of VT100/xterm used by shells and TUI programs:
 * UTF-8 input, SGR (16/256/true colour, bold, inverse, dim), cursor movement
 * (CUU/CUD/CUF/CUB/CUP/HVP/CHA/VPA), erase (ED/EL), insert/delete lines and
 * characters (IL/DL/ICH/DCH), scrolling regions (DECSTBM), save/restore cursor,
 * cursor visibility (DECTCEM), alternate screen (1049), OSC 0/2 window titles.
 * A 2000-line scrollback is browsable with the mouse wheel. */
#include "wm_internal.h"

#define SB_LINES   2000
#define PAD_X      12
#define PAD_Y      8

enum { CF_BOLD = 1, CF_INV = 2, CF_DIM = 4, CF_UL = 8 };

typedef struct { uint32_t ch; uint32_t fg, bg; uint8_t flags; } cell_t;   /* fg/bg: RGB or ~0 = default */
#define DEF ((uint32_t)0xFF000000u)

typedef struct term {
    int cols, rows, cw, chh;          /* grid size, cell size in px     */
    int font, font_b;
    cell_t *cells;                    /* rows × cols                    */
    cell_t *alt;                      /* saved primary screen (1049)    */
    cell_t *sb; int sb_head, sb_count;/* scrollback ring (SB_LINES × cols) */
    int view;                         /* lines scrolled back (0 = live) */
    int cx, cy, vis, blink_on;
    int drawn_x, drawn_y;             /* where the cursor block was last drawn */
    int scx, scy;                     /* saved cursor                   */
    int top, bot;                     /* scroll region [top, bot]       */
    uint32_t fg, bg; uint8_t flags;   /* current attributes             */
    int esc;                          /* 0 none, 1 ESC, 2 CSI, 3 OSC, 4 charset/other designator */
    int g_slot;                       /* designator target: 0 = G0, 1 = G1 */
    char gset[2]; int gl;             /* G0/G1 charsets ('B' ASCII, '0' DEC graphics), shift */
    int app_cursor;                   /* DECCKM: cursor keys send SS3 (ESC O A) */
    int bracketed_paste;              /* mode 2004 */
    int sel_on, sel_r0, sel_c0, sel_r1, sel_c1;   /* mouse selection, view coordinates */
    int par[16], npar, priv;
    char osc[96]; int osc_n;
    uint32_t u8; int u8_left;         /* UTF-8 decoder                  */
    int maxcols, maxrows;
} term_t;

/* Palette: 16 ANSI colours tuned for the dark window background. */
static const uint32_t pal16[16] = {
    RGB(0x3b,0x3d,0x45), RGB(0xff,0x6e,0x6e), RGB(0x5f,0xe0,0x8a), RGB(0xf5,0xd7,0x6e),
    RGB(0x5c,0xb8,0xff), RGB(0xd7,0x8a,0xff), RGB(0x5f,0xd8,0xe0), RGB(0xd8,0xdb,0xe2),
    RGB(0x6c,0x70,0x7c), RGB(0xff,0x8f,0x8f), RGB(0x86,0xf0,0xa8), RGB(0xff,0xe5,0x94),
    RGB(0x86,0xcb,0xff), RGB(0xe4,0xae,0xff), RGB(0x8c,0xec,0xf2), RGB(0xff,0xff,0xff),
};
static uint32_t pal256(int i) {
    if (i < 16) return pal16[i];
    if (i < 232) { i -= 16; int r = i / 36, g = (i / 6) % 6, b = i % 6;
        static const uint8_t lv[6] = { 0, 95, 135, 175, 215, 255 };
        return RGB(lv[r], lv[g], lv[b]); }
    int v = 8 + (i - 232) * 10; return RGB(v, v, v);
}

extern struct term *g_drag_selecting;
int term_cols(term_t *t) { return t ? t->cols : 80; }
int term_rows(term_t *t) { return t ? t->rows : 25; }

static cell_t *row_ptr(term_t *t, int r) { return &t->cells[r * t->maxcols]; }
static void clear_cells(cell_t *c, int n, uint32_t bg) {
    for (int i = 0; i < n; i++) { c[i].ch = ' '; c[i].fg = DEF; c[i].bg = bg; c[i].flags = 0; }
}

term_t *term_create(win_t *w) {
    term_t *t = kmalloc(sizeof(term_t));
    if (!t) return 0;
    mem_zero(t, sizeof *t);
    t->font = FONT_MONO15; t->font_b = FONT_MONO15B;
    t->cw = gfx_mono_adv(t->font);
    t->chh = gfx_font_h(t->font) + 3;
    t->maxcols = WM_TERM_COLS_MAX; t->maxrows = WM_TERM_ROWS_MAX;
    t->cells = kmalloc(sizeof(cell_t) * t->maxcols * t->maxrows);
    t->alt   = kmalloc(sizeof(cell_t) * t->maxcols * t->maxrows);
    t->sb    = kmalloc(sizeof(cell_t) * t->maxcols * SB_LINES);
    if (!t->cells || !t->alt || !t->sb) return 0;
    clear_cells(t->cells, t->maxcols * t->maxrows, DEF);
    t->fg = DEF; t->bg = DEF; t->vis = 1; t->blink_on = 1;
    term_resize(t, w);
    return t;
}

void term_resize(term_t *t, win_t *w) {
    int cols = (win_cw(w) - 2 * PAD_X) / t->cw;
    int rows = (win_ch(w) - 2 * PAD_Y) / t->chh;
    if (cols < 10) cols = 10;
    if (rows < 3) rows = 3;
    if (cols > t->maxcols) cols = t->maxcols;
    if (rows > t->maxrows) rows = t->maxrows;
    /* keep the bottom of the old screen visible when shrinking */
    if (t->rows && rows < t->rows && t->cy >= rows) {
        int shift = t->cy - rows + 1;
        for (int r = 0; r < t->rows - shift; r++) mem_copy(row_ptr(t, r), row_ptr(t, r + shift), sizeof(cell_t) * t->maxcols);
        t->cy -= shift;
    }
    for (int r = 0; r < t->maxrows; r++)
        for (int c = (r < t->rows ? t->cols : 0); c < t->maxcols; c++) {
            cell_t *x = &row_ptr(t, r)[c]; x->ch = ' '; x->fg = DEF; x->bg = DEF; x->flags = 0;
        }
    t->cols = cols; t->rows = rows;
    t->top = 0; t->bot = rows - 1;
    if (t->cx >= cols) t->cx = cols - 1;
    if (t->cy >= rows) t->cy = rows - 1;
}

/* ── Rendering ─────────────────────────────────────────────────────────── */
static void win_surface(win_t *w, gfx_surface_t *s) {
    gfx_surface(s, w->surf, w->sw, w->sh, w->sw);
    gfx_clip(s, 0, TITLE_H, w->sw, w->sh - TITLE_H);
}

static const cell_t *view_row(term_t *t, int r) {
    /* with scrollback offset `view`, screen row r shows history line … */
    int hist = t->view - r;                 /* >0: comes from scrollback */
    if (hist > 0) {
        int idx = (t->sb_head - hist + SB_LINES * 2) % SB_LINES;
        return &t->sb[idx * t->maxcols];
    }
    return row_ptr(t, r - t->view);
}


/* ── Box drawing, block elements and braille ────────────────────────────
 * Drawn geometrically instead of from the font, like modern terminals do,
 * so that lines join seamlessly across cells at any cell size. */
/* U+2500..U+257F: 2 bits per arm (up, right, down, left):
 * 0 none, 1 light, 2 heavy, 3 double. */
static const uint8_t box_arms[128] = {
    0x44, 0x88, 0x11, 0x22, 0x44, 0x88, 0x11, 0x22, 0x44, 0x88, 0x11, 0x22, 0x14, 0x18, 0x24, 0x28,
    0x50, 0x90, 0x60, 0xa0, 0x05, 0x09, 0x06, 0x0a, 0x41, 0x81, 0x42, 0x82, 0x15, 0x19, 0x16, 0x25,
    0x26, 0x1a, 0x29, 0x2a, 0x51, 0x91, 0x52, 0x61, 0x62, 0x92, 0xa1, 0xa2, 0x54, 0x94, 0x58, 0x98,
    0x64, 0xa4, 0x68, 0xa8, 0x45, 0x85, 0x49, 0x89, 0x46, 0x86, 0x4a, 0x8a, 0x55, 0x95, 0x59, 0x99,
    0x56, 0x65, 0x66, 0x96, 0x5a, 0xa5, 0x69, 0x9a, 0xa9, 0xa6, 0x6a, 0xaa, 0x44, 0x88, 0x11, 0x22,
    0xcc, 0x33, 0x1c, 0x34, 0x3c, 0xd0, 0x70, 0xf0, 0x0d, 0x07, 0x0f, 0xc1, 0x43, 0xc3, 0x1d, 0x37,
    0x3f, 0xd1, 0x73, 0xf3, 0xdc, 0x74, 0xfc, 0xcd, 0x47, 0xcf, 0xdd, 0x77, 0xff, 0x14, 0x50, 0x41,
    0x05, 0x00, 0x00, 0x00, 0x40, 0x01, 0x04, 0x10, 0x80, 0x02, 0x08, 0x20, 0x48, 0x21, 0x84, 0x12,
};
static void box_lines(gfx_surface_t *s, uint8_t arms, int px, int py, int cw, int ch, uint32_t fg) {
    int lw = cw >= 14 ? 2 : 1, hw = lw * 2 + (cw >= 10), off = lw + 1;
    int cx = px + (cw - lw) / 2, cy = py + (ch - lw) / 2;            /* light stroke origin */
    int u = arms & 3, r = (arms >> 2) & 3, d = (arms >> 4) & 3, l = (arms >> 6) & 3;
    /* half-width of the widest vertical / horizontal stroke, so joins are filled */
    int vx0 = cx, vx1 = cx + lw, hy0 = cy, hy1 = cy + lw;
    if (u == 2 || d == 2) { vx0 = cx - (hw - lw) / 2; vx1 = vx0 + hw; }
    if (u == 3 || d == 3) { vx0 = cx - off; vx1 = cx + off + lw; }
    if (l == 2 || r == 2) { hy0 = cy - (hw - lw) / 2; hy1 = hy0 + hw; }
    if (l == 3 || r == 3) { hy0 = cy - off; hy1 = cy + off + lw; }
    for (int arm = 0; arm < 4; arm++) {
        int wgt = arm == 0 ? u : arm == 1 ? r : arm == 2 ? d : l;
        if (!wgt) continue;
        int t = wgt == 2 ? hw : lw;
        if (arm == 0 || arm == 2) {                                  /* vertical */
            int y0 = arm == 0 ? py : hy0, y1 = arm == 0 ? hy1 : py + ch;
            if (wgt == 3) { gfx_fill(s, cx - off, y0, lw, y1 - y0, fg); gfx_fill(s, cx + off, y0, lw, y1 - y0, fg); }
            else gfx_fill(s, cx - (t - lw) / 2, y0, t, y1 - y0, fg);
        } else {                                                     /* horizontal */
            int x0 = arm == 3 ? px : vx0, x1 = arm == 3 ? vx1 : px + cw;
            if (wgt == 3) { gfx_fill(s, x0, cy - off, x1 - x0, lw, fg); gfx_fill(s, x0, cy + off, x1 - x0, lw, fg); }
            else gfx_fill(s, x0, cy - (t - lw) / 2, x1 - x0, t, fg);
        }
    }
}
/* Returns 1 if `cp` was drawn here. */
static int draw_special(gfx_surface_t *s, uint32_t cp, int px, int py, int cw, int ch, uint32_t fg, uint32_t bg) {
    if (cp == 0x00A0) return 1;                                      /* no-break space */
    if (cp >= 0x2500 && cp < 0x2580) {
        uint8_t a = box_arms[cp - 0x2500];
        if (!a) return 0;                                            /* diagonals: font */
        box_lines(s, a, px, py, cw, ch, fg);
        return 1;
    }
    if (cp >= 0x2580 && cp <= 0x259F) {
        int hx = cw / 2, hy = ch / 2;
        switch (cp) {
        case 0x2580: gfx_fill(s, px, py, cw, hy, fg); return 1;
        case 0x2588: gfx_fill(s, px, py, cw, ch, fg); return 1;
        case 0x2590: gfx_fill(s, px + hx, py, cw - hx, ch, fg); return 1;
        case 0x2591: gfx_fill(s, px, py, cw, ch, gfx_mix(bg, fg, 64)); return 1;
        case 0x2592: gfx_fill(s, px, py, cw, ch, gfx_mix(bg, fg, 128)); return 1;
        case 0x2593: gfx_fill(s, px, py, cw, ch, gfx_mix(bg, fg, 192)); return 1;
        case 0x2594: gfx_fill(s, px, py, cw, (ch + 7) / 8, fg); return 1;
        case 0x2595: gfx_fill(s, px + cw - (cw + 7) / 8, py, (cw + 7) / 8, ch, fg); return 1;
        }
        if (cp >= 0x2581 && cp <= 0x2587) { int h = ch * (int)(cp - 0x2580) / 8; gfx_fill(s, px, py + ch - h, cw, h, fg); return 1; }
        if (cp >= 0x2589 && cp <= 0x258F) { int w = cw * (int)(0x2590 - cp) / 8; gfx_fill(s, px, py, w, ch, fg); return 1; }
        /* quadrants 2596..259F: bits UL UR LL LR */
        static const uint8_t q[10] = { 4, 8, 1, 1|4|8, 1|8, 1|2|4, 1|2|8, 2, 2|4, 2|4|8 };
        uint8_t m = q[cp - 0x2596];
        if (m & 1) gfx_fill(s, px, py, hx, hy, fg);
        if (m & 2) gfx_fill(s, px + hx, py, cw - hx, hy, fg);
        if (m & 4) gfx_fill(s, px, py + hy, hx, ch - hy, fg);
        if (m & 8) gfx_fill(s, px + hx, py + hy, cw - hx, ch - hy, fg);
        return 1;
    }
    if (cp >= 0x2800 && cp <= 0x28FF) {                              /* braille: 2×4 dots */
        static const uint8_t bx[8] = { 0, 0, 0, 1, 1, 1, 0, 1 }, by[8] = { 0, 1, 2, 0, 1, 2, 3, 3 };
        int dw = cw / 4 > 1 ? cw / 4 : 1, dh = dw;
        for (int b = 0; b < 8; b++) {
            if (!((cp - 0x2800) & (1u << b))) continue;
            int x = px + (bx[b] ? cw * 5 / 8 : cw / 8), y = py + ch * (1 + 2 * by[b]) / 8 - dh / 2;
            gfx_fill(s, x, y, dw, dh, fg);
        }
        return 1;
    }
    return 0;
}

static void draw_cell(term_t *t, win_t *w, gfx_surface_t *s, int c, int r) {
    const cell_t *row = view_row(t, r);
    const cell_t *x = &row[c];
    uint32_t fg = x->fg == DEF ? T.term_fg : x->fg;
    uint32_t bg = x->bg == DEF ? T.term_bg : x->bg;
    if (x->flags & CF_INV) { uint32_t k = fg; fg = bg; bg = k; }
    if (t->sel_on) {                                       /* selected: accent highlight */
        int a0 = t->sel_r0 * 4096 + t->sel_c0, a1 = t->sel_r1 * 4096 + t->sel_c1, here = r * 4096 + c;
        if (a0 > a1) { int k = a0; a0 = a1; a1 = k; }
        if (here >= a0 && here <= a1) { bg = gfx_mix(bg, T.accent, 150); fg = RGB(0xff, 0xff, 0xff); }
    }
    if (x->flags & CF_DIM) fg = gfx_mix(bg, fg, 150);
    int cursor_here = t->vis && t->blink_on && t->view == 0 && c == t->cx && r == t->cy && w->state == WS_OPEN;
    if (cursor_here) { bg = gfx_mix(T.term_bg, T.accent, 220); fg = RGB(0xff, 0xff, 0xff); t->drawn_x = c; t->drawn_y = r; }
    int px = PAD_X + c * t->cw, py = TITLE_H + PAD_Y + r * t->chh;
    gfx_fill(s, px, py, t->cw, t->chh, bg);
    if (x->ch != ' ' && x->ch && !draw_special(s, x->ch, px, py, t->cw, t->chh, fg, bg))
        gfx_glyph(s, (x->flags & CF_BOLD) ? t->font_b : t->font, px, py + 1, x->ch, fg, 255);
    if (x->flags & CF_UL) gfx_fill(s, px, py + t->chh - 2, t->cw, 1, fg);
}

static void damage_cells(term_t *t, win_t *w, int c0, int r0, int c1, int r1) {
    dmg_add(w->x + PAD_X + c0 * t->cw, w->y + TITLE_H + PAD_Y + r0 * t->chh,
            (c1 - c0 + 1) * t->cw, (r1 - r0 + 1) * t->chh);
}

static void render_cell(term_t *t, win_t *w, int c, int r) {
    if (c < 0 || r < 0 || c >= t->cols || r >= t->rows || !w->surf) return;
    gfx_surface_t s; win_surface(w, &s);
    draw_cell(t, w, &s, c, r);
    damage_cells(t, w, c, r, c, r);
}

void term_render_all(term_t *t, win_t *w) {
    if (!w->surf) return;
    gfx_surface_t s; win_surface(w, &s);
    gfx_fill(&s, 0, TITLE_H, w->sw, w->sh - TITLE_H, T.term_bg);
    for (int r = 0; r < t->rows; r++)
        for (int c = 0; c < t->cols; c++) draw_cell(t, w, &s, c, r);
    if (t->view > 0) {   /* scrollback indicator */
        int bw = 120, bx = w->sw - bw - 14, by = TITLE_H + 10;
        gfx_rrect(&s, bx, by, bw, 24, 12, T.accent, 220);
        gfx_text(&s, FONT_UI12M, bx + 14, by + 5, "Scrollback  \xe2\x86\x91", 0xFFFFFF, 255);
    }
    win_damage(w);
}

void term_blink(term_t *t, win_t *w, int on) {
    if (t->blink_on == on) return;
    t->blink_on = on;
    render_cell(t, w, t->cx, t->cy);
}

void term_scroll_view(term_t *t, win_t *w, int lines) {
    int nv = t->view + lines;
    if (nv < 0) nv = 0;
    if (nv > t->sb_count) nv = t->sb_count;
    if (nv == t->view) return;
    t->view = nv;
    term_render_all(t, w);
}

/* ── Screen operations ─────────────────────────────────────────────────── */
static void push_scrollback(term_t *t, const cell_t *row) {
    mem_copy(&t->sb[t->sb_head * t->maxcols], row, sizeof(cell_t) * t->maxcols);
    t->sb_head = (t->sb_head + 1) % SB_LINES;
    if (t->sb_count < SB_LINES) t->sb_count++;
}

static void scroll_up(term_t *t, win_t *w, int top, int bot, int n) {
    for (int k = 0; k < n; k++) {
        if (top == 0) push_scrollback(t, row_ptr(t, 0));
        for (int r = top; r < bot; r++) mem_copy(row_ptr(t, r), row_ptr(t, r + 1), sizeof(cell_t) * t->maxcols);
        clear_cells(row_ptr(t, bot), t->maxcols, t->bg);
    }
    (void)w;
}
static void scroll_down(term_t *t, int top, int bot, int n) {
    for (int k = 0; k < n; k++) {
        for (int r = bot; r > top; r--) mem_copy(row_ptr(t, r), row_ptr(t, r - 1), sizeof(cell_t) * t->maxcols);
        clear_cells(row_ptr(t, top), t->maxcols, t->bg);
    }
}

/* Redraws the cell under the cursor block without the cursor. */
static void erase_cursor(term_t *t, win_t *w) {
    int on = t->blink_on; t->blink_on = 0;
    render_cell(t, w, t->drawn_x, t->drawn_y);
    t->blink_on = on;
}

/* Fast scroll of the whole screen: move pixels in the surface, render last line. */
static void scroll_and_render(term_t *t, win_t *w, int n) {
    erase_cursor(t, w);                       /* the pixel move must not drag it */
    int full = (t->top == 0 && t->bot == t->rows - 1 && t->view == 0 && w->surf);
    scroll_up(t, w, t->top, t->bot, n);
    if (!full) { term_render_all(t, w); return; }
    int y0 = TITLE_H + PAD_Y, lines = t->rows - n, dy = n * t->chh;
    for (int y = 0; y < lines * t->chh; y++)
        mem_copy(&w->surf[(y0 + y) * w->sw], &w->surf[(y0 + y + dy) * w->sw], (uint64_t)w->sw * 4);
    gfx_surface_t s; win_surface(w, &s);
    for (int r = t->rows - n; r < t->rows; r++)
        for (int c = 0; c < t->cols; c++) draw_cell(t, w, &s, c, r);
    damage_cells(t, w, 0, 0, t->cols - 1, t->rows - 1);
}

static void newline(term_t *t, win_t *w) {
    if (t->cy == t->bot) scroll_and_render(t, w, 1);
    else if (t->cy < t->rows - 1) t->cy++;
}

static void put_glyph(term_t *t, win_t *w, uint32_t cp) {
    if (t->cx >= t->cols) { t->cx = 0; newline(t, w); }
    cell_t *x = &row_ptr(t, t->cy)[t->cx];
    x->ch = cp; x->fg = t->fg; x->bg = t->bg; x->flags = t->flags;
    render_cell(t, w, t->cx, t->cy);
    t->cx++;
}

static void erase(term_t *t, int r, int c0, int c1) {
    for (int c = c0; c <= c1 && c < t->maxcols; c++) {
        cell_t *x = &row_ptr(t, r)[c]; x->ch = ' '; x->fg = DEF; x->bg = t->bg; x->flags = 0;
    }
}

static void sgr(term_t *t) {
    if (t->npar == 0) { t->npar = 1; t->par[0] = 0; }
    for (int i = 0; i < t->npar; i++) {
        int p = t->par[i];
        if (p == 0) { t->fg = DEF; t->bg = DEF; t->flags = 0; }
        else if (p == 1) t->flags |= CF_BOLD;
        else if (p == 2) t->flags |= CF_DIM;
        else if (p == 4) t->flags |= CF_UL;
        else if (p == 7) t->flags |= CF_INV;
        else if (p == 22) t->flags &= (uint8_t)~(CF_BOLD | CF_DIM);
        else if (p == 24) t->flags &= (uint8_t)~CF_UL;
        else if (p == 27) t->flags &= (uint8_t)~CF_INV;
        else if (p >= 30 && p <= 37) t->fg = pal16[p - 30 + ((t->flags & CF_BOLD) ? 8 : 0)];
        else if (p == 39) t->fg = DEF;
        else if (p >= 40 && p <= 47) t->bg = pal16[p - 40];
        else if (p == 49) t->bg = DEF;
        else if (p >= 90 && p <= 97) t->fg = pal16[p - 90 + 8];
        else if (p >= 100 && p <= 107) t->bg = pal16[p - 100 + 8];
        else if ((p == 38 || p == 48) && i + 2 < t->npar + 2) {
            uint32_t col = DEF;
            if (t->par[i + 1] == 5 && i + 2 < t->npar) { col = pal256(t->par[i + 2] & 255); i += 2; }
            else if (t->par[i + 1] == 2 && i + 4 < t->npar) { col = RGB(t->par[i + 2] & 255, t->par[i + 3] & 255, t->par[i + 4] & 255); i += 4; }
            if (p == 38) t->fg = col; else t->bg = col;
        }
    }
}

static void csi(term_t *t, win_t *w, char f) {
    int p0 = t->npar > 0 ? t->par[0] : 0, n1 = p0 ? p0 : 1;
    switch (f) {
    case 'm': sgr(t); return;
    case 'A': t->cy -= n1; if (t->cy < 0) t->cy = 0; break;
    case 'B': t->cy += n1; if (t->cy >= t->rows) t->cy = t->rows - 1; break;
    case 'C': t->cx += n1; if (t->cx >= t->cols) t->cx = t->cols - 1; break;
    case 'D': t->cx -= n1; if (t->cx < 0) t->cx = 0; break;
    case 'G': t->cx = n1 - 1; if (t->cx >= t->cols) t->cx = t->cols - 1; break;
    case 'd': t->cy = n1 - 1; if (t->cy >= t->rows) t->cy = t->rows - 1; break;
    case 'H': case 'f': {
        int r = (t->npar > 0 && t->par[0]) ? t->par[0] - 1 : 0;
        int c = (t->npar > 1 && t->par[1]) ? t->par[1] - 1 : 0;
        t->cy = r < t->rows ? r : t->rows - 1; t->cx = c < t->cols ? c : t->cols - 1;
        break;
    }
    case 'J':
        if (p0 == 0) { erase(t, t->cy, t->cx, t->cols - 1); for (int r = t->cy + 1; r < t->rows; r++) erase(t, r, 0, t->cols - 1); }
        else if (p0 == 1) { erase(t, t->cy, 0, t->cx); for (int r = 0; r < t->cy; r++) erase(t, r, 0, t->cols - 1); }
        else { for (int r = 0; r < t->rows; r++) erase(t, r, 0, t->cols - 1); if (p0 == 3) t->sb_count = 0; }
        term_render_all(t, w); return;
    case 'K':
        if (p0 == 0) erase(t, t->cy, t->cx, t->cols - 1);
        else if (p0 == 1) erase(t, t->cy, 0, t->cx);
        else erase(t, t->cy, 0, t->cols - 1);
        for (int c = 0; c < t->cols; c++) render_cell(t, w, c, t->cy);
        return;
    case 'L': if (t->cy >= t->top && t->cy <= t->bot) scroll_down(t, t->cy, t->bot, n1); term_render_all(t, w); return;
    case 'M': if (t->cy >= t->top && t->cy <= t->bot) {
                  for (int k = 0; k < n1; k++) {
                      for (int r = t->cy; r < t->bot; r++) mem_copy(row_ptr(t, r), row_ptr(t, r + 1), sizeof(cell_t) * t->maxcols);
                      clear_cells(row_ptr(t, t->bot), t->maxcols, t->bg);
                  } }
              term_render_all(t, w); return;
    case 'P': { cell_t *r = row_ptr(t, t->cy);
                for (int c = t->cx; c < t->cols; c++) r[c] = (c + n1 < t->cols) ? r[c + n1] : (cell_t){ ' ', DEF, t->bg, 0 };
                for (int c = t->cx; c < t->cols; c++) render_cell(t, w, c, t->cy);
                return; }
    case '@': { cell_t *r = row_ptr(t, t->cy);
                for (int c = t->cols - 1; c >= t->cx; c--) r[c] = (c - n1 >= t->cx) ? r[c - n1] : (cell_t){ ' ', DEF, t->bg, 0 };
                for (int c = t->cx; c < t->cols; c++) render_cell(t, w, c, t->cy);
                return; }
    case 'X': erase(t, t->cy, t->cx, t->cx + n1 - 1); for (int c = t->cx; c < t->cols; c++) render_cell(t, w, c, t->cy); return;
    case 'r': {
        int a = (t->npar > 0 && t->par[0]) ? t->par[0] - 1 : 0;
        int b = (t->npar > 1 && t->par[1]) ? t->par[1] - 1 : t->rows - 1;
        if (a < b && b < t->rows) { t->top = a; t->bot = b; }
        t->cx = 0; t->cy = 0; break;
    }
    case 's': t->scx = t->cx; t->scy = t->cy; break;
    case 'u': t->cx = t->scx; t->cy = t->scy; break;
    case 'h': case 'l': {
        int on = (f == 'h'), redraw = 0;
        for (int i = 0; i < (t->npar ? t->npar : 1); i++) {      /* ESC[?1049;1h sets both */
            int m = t->par[i];
            if (!t->priv) continue;
            if (m == 1) t->app_cursor = on;
            else if (m == 2004) t->bracketed_paste = on;
            else if (m == 25) t->vis = on;
            else if (m == 1049 || m == 47 || m == 1047) {
                if (on) { mem_copy(t->alt, t->cells, sizeof(cell_t) * t->maxcols * t->maxrows);
                          clear_cells(t->cells, t->maxcols * t->maxrows, DEF); }
                else      mem_copy(t->cells, t->alt, sizeof(cell_t) * t->maxcols * t->maxrows);
                redraw = 1;
            }
        }
        if (redraw) { term_render_all(t, w); return; }
        break;
    }
    default: break;
    }
}

void term_putc(term_t *t, win_t *w, char ch) {
    uint8_t c = (uint8_t)ch;
    if (t->sel_on && g_drag_selecting != t) { t->sel_on = 0; term_render_all(t, w); }   /* new output drops the selection */
    int oldx = t->cx, oldy = t->cy;
    if (t->view) { t->view = 0; term_render_all(t, w); }

    if (t->esc == 1) {
        if (c == '[') { t->esc = 2; t->npar = 0; t->priv = 0; for (int i = 0; i < 16; i++) t->par[i] = 0; return; }
        if (c == ']') { t->esc = 3; t->osc_n = 0; return; }
        if (c == '(' || c == ')') { t->esc = 4; t->g_slot = c == ')'; return; }
        if (c == '*' || c == '+' || c == '#' || c == '%' || c == ' ') { t->esc = 4; t->g_slot = -1; return; }
        t->esc = 0;
        if (c == 'D') { newline(t, w); goto moved; }                 /* IND */
        if (c == 'E') { t->cx = 0; newline(t, w); goto moved; }      /* NEL */
        if (c == '7') { t->scx = t->cx; t->scy = t->cy; }
        else if (c == '8') { t->cx = t->scx; t->cy = t->scy; }
        else if (c == 'M') { if (t->cy == t->top) { scroll_down(t, t->top, t->bot, 1); term_render_all(t, w); } else if (t->cy) t->cy--; }
        else if (c == 'c') { clear_cells(t->cells, t->maxcols * t->maxrows, DEF); t->cx = t->cy = 0; t->fg = t->bg = DEF; t->flags = 0; t->gl = 0; t->gset[0] = t->gset[1] = 'B'; term_render_all(t, w); }
        goto moved;
    }
    if (t->esc == 2) {
        if (c == '?') { t->priv = 1; return; }
        if (c >= '0' && c <= '9') { if (t->npar == 0) t->npar = 1; t->par[t->npar - 1] = t->par[t->npar - 1] * 10 + (c - '0'); return; }
        if (c == ';') { if (t->npar == 0) t->npar = 1; if (t->npar < 16) t->npar++; return; }
        if (c >= 0x40 && c <= 0x7E) { t->esc = 0; csi(t, w, (char)c); goto moved; }
        return;
    }
    if (t->esc == 4) {                    /* ESC ( X, ESC ) X, ESC # 8 … */
        t->esc = 0;
        if (t->g_slot >= 0) t->gset[t->g_slot] = (char)c;
        return;
    }
    if (t->esc == 3) {
        if (c == 7 || c == 0x1b) {        /* BEL or ST terminates */
            t->esc = (c == 0x1b) ? 1 : 0; t->osc[t->osc_n] = 0;
            if ((t->osc[0] == '0' || t->osc[0] == '2') && t->osc[1] == ';') {
                str_copy(w->title, t->osc + 2, sizeof w->title);
                w->chrome_dirty = 1; win_damage(w);
            }
            return;
        }
        if (t->osc_n < (int)sizeof t->osc - 1) t->osc[t->osc_n++] = (char)c;
        return;
    }

    /* UTF-8 */
    if (t->u8_left) {
        if ((c & 0xC0) == 0x80) { t->u8 = (t->u8 << 6) | (c & 0x3F); if (--t->u8_left == 0) put_glyph(t, w, t->u8); goto moved; }
        t->u8_left = 0;
    }
    if (c >= 0xC0) {
        if (c < 0xE0) { t->u8 = c & 0x1F; t->u8_left = 1; }
        else if (c < 0xF0) { t->u8 = c & 0x0F; t->u8_left = 2; }
        else { t->u8 = c & 0x07; t->u8_left = 3; }
        return;
    }

    switch (c) {
    case 0x1b: t->esc = 1; return;
    case '\n': t->cx = 0; newline(t, w); break;
    case '\r': t->cx = 0; break;
    case '\b': if (t->cx > 0) { t->cx--; erase(t, t->cy, t->cx, t->cx); render_cell(t, w, t->cx, t->cy); } break;
    case '\t': { int nx = (t->cx + 8) & ~7; if (nx >= t->cols) nx = t->cols - 1; t->cx = nx; break; }
    case '\f': for (int r = 0; r < t->rows; r++) erase(t, r, 0, t->cols - 1); t->cx = t->cy = 0; term_render_all(t, w); break;
    case 7: break;
    case 0x0E: t->gl = 1; break;          /* SO: G1 */
    case 0x0F: t->gl = 0; break;          /* SI: G0 */
    default:
        if (c >= 0x5F && c <= 0x7E && t->gset[t->gl] == '0') {     /* DEC special graphics */
            static const uint16_t dec[32] = {
                0x00A0, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0, 0x00B1, 0x2424, 0x240B,
                0x2518, 0x2510, 0x250C, 0x2514, 0x253C, 0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C,
                0x2524, 0x2534, 0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7 };
            put_glyph(t, w, dec[c - 0x5F]);
        } else if (c >= 0x20) put_glyph(t, w, c);
        break;
    }
moved:
    if (oldx != t->cx || oldy != t->cy) {
        render_cell(t, w, oldx, oldy);
        render_cell(t, w, t->cx, t->cy);
    }
    if (t->drawn_x != t->cx || t->drawn_y != t->cy) {   /* never leave a stale cursor */
        int dx = t->drawn_x, dy = t->drawn_y;
        t->drawn_x = t->cx; t->drawn_y = t->cy;
        render_cell(t, w, dx, dy);
        render_cell(t, w, t->cx, t->cy);
    }
}

/* ── Keyboard → bytes (xterm conventions) ─────────────────────────────────
 * code: Linux keycode, mods: bit0 shift, bit1 ctrl, bit2 alt, ch: the
 * character the layout produces for the key (0 if none).  Writes up to 16
 * bytes and returns their count. */
enum { KC_ESC = 1, KC_BS = 14, KC_TAB = 15, KC_ENTER = 28, KC_F1 = 59, KC_F10 = 68, KC_F11 = 87, KC_F12 = 88,
       KC_KPENTER = 96, KC_HOME = 102, KC_UP = 103, KC_PGUP = 104, KC_LEFT = 105, KC_RIGHT = 106,
       KC_END = 107, KC_DOWN = 108, KC_PGDN = 109, KC_INS = 110, KC_DEL = 111 };
static int put_csi(char *o, int num, int mod, char fin) {
    int n = 0; o[n++] = 0x1b; o[n++] = '[';
    if (num > 9) o[n++] = (char)('0' + num / 10);
    if (num) o[n++] = (char)('0' + num % 10);
    if (mod > 1) { if (!num) o[n++] = '1'; o[n++] = ';'; o[n++] = (char)('0' + mod); }
    o[n++] = fin;
    return n;
}
int term_key_bytes(term_t *t, int code, int mods, int ch, char *o) {
    int shift = mods & 1, ctrl = mods & 2, alt = mods & 4;
    int xmod = 1 + (shift ? 1 : 0) + (alt ? 2 : 0) + (ctrl ? 4 : 0);   /* xterm modifier param */
    int n = 0;
    switch (code) {
    case KC_UP: case KC_DOWN: case KC_RIGHT: case KC_LEFT: case KC_HOME: case KC_END: {
        char fin = code == KC_UP ? 'A' : code == KC_DOWN ? 'B' : code == KC_RIGHT ? 'C' :
                   code == KC_LEFT ? 'D' : code == KC_HOME ? 'H' : 'F';
        if (xmod > 1) return put_csi(o, 0, xmod, fin);
        o[0] = 0x1b; o[1] = (t && t->app_cursor) ? 'O' : '['; o[2] = fin;
        return 3;
    }
    case KC_INS:  return put_csi(o, 2, xmod, '~');
    case KC_DEL:  return put_csi(o, 3, xmod, '~');
    case KC_PGUP: return put_csi(o, 5, xmod, '~');
    case KC_PGDN: return put_csi(o, 6, xmod, '~');
    }
    if (code >= KC_F1 && code <= KC_F12 && (code <= KC_F10 || code >= KC_F11)) {
        int f = code <= KC_F10 ? code - KC_F1 + 1 : code - KC_F11 + 11;
        if (f <= 4) {
            if (xmod > 1) return put_csi(o, 0, xmod, (char)('P' + f - 1));
            o[0] = 0x1b; o[1] = 'O'; o[2] = (char)('P' + f - 1);
            return 3;
        }
        static const uint8_t num[13] = { 0, 0, 0, 0, 0, 15, 17, 18, 19, 20, 21, 23, 24 };
        return put_csi(o, num[f], xmod, '~');
    }
    if (alt) o[n++] = 0x1b;                                   /* Meta sends ESC prefix */
    switch (code) {
    case KC_ESC:   o[n++] = 0x1b; return n;
    case KC_BS:    o[n++] = ctrl ? 0x08 : 0x7f; return n;
    case KC_TAB:   if (shift) { o[n++] = 0x1b; o[n++] = '['; o[n++] = 'Z'; } else o[n++] = '\t'; return n;
    case KC_ENTER: case KC_KPENTER: o[n++] = '\r'; return n;
    }
    if (!ch) return 0;
    if (ctrl) {
        if (ch >= 'a' && ch <= 'z') ch -= 'a' - 1;
        else if (ch >= 'A' && ch <= 'Z') ch -= 'A' - 1;
        else if (ch == ' ' || ch == '@' || ch == '2') ch = 0;
        else if (ch == '[' || ch == '3') ch = 0x1b;
        else if (ch == '\\' || ch == '4') ch = 0x1c;
        else if (ch == ']' || ch == '5') ch = 0x1d;
        else if (ch == '^' || ch == '6') ch = 0x1e;
        else if (ch == '_' || ch == '-' || ch == '/' || ch == '7') ch = 0x1f;
        else if (ch == '?' || ch == '8') ch = 0x7f;
    }
    o[n++] = (char)ch;
    return n;
}

/* ── Mouse selection and clipboard ───────────────────────────────────────── */
term_t *g_drag_selecting;                  /* terminal being selected right now */
/* Cell under window-local point (lx, ly); returns 0 outside the grid. */
int term_cell_at(term_t *t, win_t *w, int lx, int ly, int *col, int *row) {
    int c = (lx - PAD_X) / t->cw, r = (ly - w->top - PAD_Y) / t->chh;
    if (lx < PAD_X) c = 0;
    if (ly < w->top + PAD_Y) r = 0;
    if (c >= t->cols) c = t->cols - 1;
    if (r >= t->rows) r = t->rows - 1;
    if (c < 0 || r < 0) return 0;
    *col = c; *row = r;
    return 1;
}
void term_select(term_t *t, win_t *w, int phase, int col, int row) {   /* 0 start, 1 extend, 2 done */
    if (phase == 2) { g_drag_selecting = 0; return; }
    g_drag_selecting = t;
    if (phase == 0) { t->sel_on = 0; t->sel_r0 = t->sel_r1 = row; t->sel_c0 = t->sel_c1 = col; term_render_all(t, w); return; }
    if (row == t->sel_r1 && col == t->sel_c1 && t->sel_on) return;
    t->sel_r1 = row; t->sel_c1 = col;
    t->sel_on = !(t->sel_r0 == row && t->sel_c0 == col);
    term_render_all(t, w);
}
void term_select_clear(term_t *t, win_t *w) { if (t->sel_on) { t->sel_on = 0; term_render_all(t, w); } }
static int put_utf8(char *o, uint32_t cp) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63)); return 3; }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63)); o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63)); return 4;
}
/* Selected text as UTF-8, rows joined with '\n', trailing blanks trimmed. */
int term_selection_text(term_t *t, char *out, int max) {
    if (!t->sel_on) return 0;
    int r0 = t->sel_r0, c0 = t->sel_c0, r1 = t->sel_r1, c1 = t->sel_c1;
    if (r0 * 4096 + c0 > r1 * 4096 + c1) { int k; k = r0; r0 = r1; r1 = k; k = c0; c0 = c1; c1 = k; }
    int n = 0;
    for (int r = r0; r <= r1; r++) {
        const cell_t *row = view_row(t, r);
        int from = r == r0 ? c0 : 0, to = r == r1 ? c1 : t->cols - 1;
        int end = to; while (end >= from && (row[end].ch == ' ' || !row[end].ch)) end--;
        for (int c = from; c <= end && n < max - 5; c++) n += put_utf8(out + n, row[c].ch ? row[c].ch : ' ');
        if (r < r1 && n < max - 1) out[n++] = '\n';
    }
    return n;
}
int term_bracketed_paste(term_t *t) { return t->bracketed_paste; }
