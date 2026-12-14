/* kernel/editor.c — Full-screen text editor for HyenaOS
 *
 * Keys:
 *   Arrows        Navigate (left/right wrap across lines)
 *   Enter         Split line / new line
 *   Backspace     Delete char left (merge lines if at col 0)
 *   Ctrl+S        Save to FAT32
 *   Ctrl+X        Quit (prompts if unsaved)
 *   Ctrl+K        Kill (delete) current line
 *
 * Key byte values (from keyboard driver):
 *   UP=\x11  DOWN=\x12  LEFT=\x1C  RIGHT=\x1D
 *   Ctrl+S=\x13  Ctrl+X=\x18  Ctrl+K=\x0B
 */

#include "../include/editor.h"
#include "../include/keyboard.h"
#include "../include/fb.h"
#include "../include/fat32.h"
#include "../include/ramfs.h"
#include "../include/vga.h"
#include <stdint.h>
#include <stddef.h>

/* ── Configuration ──────────────────────────────────────────────────────── */
#define ED_MAXLINES   512
#define ED_LINECAP    256   /* max chars per line */
#define ED_GUTTER_W     5   /* columns for line-number gutter ("  123 ") */

#define ED_KEY_UP      '\x11'
#define ED_KEY_DOWN    '\x12'
#define ED_KEY_LEFT    '\x1C'
#define ED_KEY_RIGHT   '\x1D'
#define ED_KEY_SAVE    '\x13'   /* Ctrl+S */
#define ED_KEY_QUIT    '\x18'   /* Ctrl+X */
#define ED_KEY_KILL    '\x0B'   /* Ctrl+K */

/* Colors — Catppuccin Mocha */
#define C_BG     0x001E1E2EU
#define C_TEXT   0x00CDD6F4U
#define C_DIM    0x00585B70U
#define C_LNUM   0x007F849CU
#define C_CURBG  0x00CDD6F4U
#define C_CURFG  0x001E1E2EU
#define C_SBBG   0x00313244U
#define C_SBFG   0x00CDD6F4U
#define C_DIRTY  0x00F38BA8U
#define C_SAVED  0x00A6E3A1U
#define C_HINT   0x00A6ADC8U
#define C_WARN   0x00F38BA8U
#define C_WARNFG 0x001E1E2EU

/* ── State — all static to keep off the stack ───────────────────────────── */
static char     ed_line[ED_MAXLINES][ED_LINECAP + 1];
static uint32_t ed_llen[ED_MAXLINES];   /* strlen of each line */
static uint32_t ed_n;                   /* total lines          */
static uint32_t ed_row, ed_col;         /* cursor (0-based)     */
static uint32_t ed_top;                 /* first visible line   */
static int      ed_dirty;              /* unsaved changes flag  */
static char     ed_fname[128];

/* I/O staging buffers (static → BSS, not on stack) */
static uint8_t  ed_fbuf[ED_MAXLINES * (ED_LINECAP + 2)];  /* load staging */
static uint8_t  ed_sbuf[ED_MAXLINES * (ED_LINECAP + 2)];  /* save staging */

/* ── Tiny helpers (no libc) ─────────────────────────────────────────────── */
static void ed_memset(void *d, uint8_t v, uint32_t n) {
    uint8_t *p = (uint8_t *)d; while (n--) *p++ = v;
}
static uint32_t ed_strlen(const char *s) {
    uint32_t n = 0; while (*s++) n++; return n;
}
static void ed_strncpy(char *d, const char *s, uint32_t max) {
    uint32_t i = 0;
    while (i + 1u < max && s[i]) { d[i] = s[i]; i++; }
    d[i] = '\0';
}

/* Derive layout from framebuffer */
static uint32_t ed_vis_rows(void) {
    uint32_t rows = fb_height() / FONT_H;
    return rows > 2u ? rows - 2u : 1u;
}

/* ── uint32 → string, right-aligned into fixed-width field ─────────────── */
static void ed_fmt_u32(char *out, uint32_t v, uint32_t width) {
    /* out must be at least width+1 bytes */
    char tmp[12]; int ti = 11; tmp[11] = '\0';
    if (v == 0u) tmp[--ti] = '0';
    else while (v) { tmp[--ti] = (char)('0' + v % 10u); v /= 10u; }
    /* right-align into width field */
    int digits = 11 - ti;
    int pad = (int)width - digits;
    uint32_t oi = 0;
    while (pad-- > 0) out[oi++] = ' ';
    while (tmp[ti]) out[oi++] = tmp[ti++];
    out[oi] = '\0';
}

/* ── Rendering ──────────────────────────────────────────────────────────── */
static void ed_render(int warn) {
    if (!fb_ready()) return;
    uint32_t W   = fb_width();
    uint32_t vr  = ed_vis_rows();
    uint32_t gw  = (uint32_t)ED_GUTTER_W * FONT_W;   /* gutter px width */

    /* Clear full text area */
    fb_fill_rect(0, 0, W, (vr + 2u) * FONT_H, C_BG);

    for (uint32_t r = 0; r < vr; r++) {
        uint32_t lnum = ed_top + r;
        uint32_t py   = r * FONT_H;
        int is_cur = (lnum == ed_row);

        if (lnum < ed_n) {
            /* Gutter: right-aligned line number */
            char g[ED_GUTTER_W + 1];
            ed_fmt_u32(g, lnum + 1u, ED_GUTTER_W - 1u);
            uint32_t gi = ed_strlen(g);
            g[gi++] = ' '; g[gi] = '\0';
            fb_draw_string(0, py, g, is_cur ? C_TEXT : C_LNUM, C_BG);

            /* Line text */
            uint32_t len = ed_llen[lnum];
            uint32_t x   = gw;
            for (uint32_t c = 0; c < len && x + FONT_W <= W; c++, x += FONT_W) {
                if (is_cur && c == ed_col)
                    fb_draw_char(x, py, ed_line[lnum][c], C_CURFG, C_CURBG);
                else
                    fb_draw_char(x, py, ed_line[lnum][c], C_TEXT, C_BG);
            }
            /* Cursor past end of line */
            if (is_cur && ed_col >= len && x + FONT_W <= W) {
                fb_draw_char(x, py, ' ', C_CURFG, C_CURBG);
                x += FONT_W;
            }
        } else {
            /* Past EOF: show tilde in gutter */
            fb_draw_char(0, py, '~', C_DIM, C_BG);
        }
    }

    /* ── Status bar row 1: path | modified | line:col ─────────────────── */
    uint32_t sb1 = vr * FONT_H;
    fb_fill_rect(0, sb1, W, FONT_H, C_SBBG);

    /* left: filename + dirty flag */
    char left[80]; uint32_t li = 0;
    const char *fn = ed_fname[0] ? ed_fname : "[new buffer]";
    while (*fn && li < 64u) left[li++] = *fn++;
    if (ed_dirty) {
        left[li++]=' '; left[li++]='['; left[li++]='*'; left[li++]=']';
    }
    left[li] = '\0';
    fb_draw_string(0, sb1, left, ed_dirty ? C_DIRTY : C_SAVED, C_SBBG);

    /* right: Ln R Col C */
    char right[32]; char nb1[8], nb2[8];
    ed_fmt_u32(nb1, ed_row + 1u, 4);
    ed_fmt_u32(nb2, ed_col + 1u, 3);
    uint32_t ri = 0;
    right[ri++]='L'; right[ri++]='n'; right[ri++]=' ';
    for (uint32_t i=0;nb1[i];i++) right[ri++]=nb1[i];
    right[ri++]=' '; right[ri++]='C'; right[ri++]='o'; right[ri++]='l'; right[ri++]=' ';
    for (uint32_t i=0;nb2[i];i++) right[ri++]=nb2[i];
    right[ri] = '\0';
    uint32_t rw = ri * FONT_W;
    if (rw < W) fb_draw_string(W - rw, sb1, right, C_SBFG, C_SBBG);

    /* ── Status bar row 2: hints or warning ────────────────────────────── */
    uint32_t sb2 = sb1 + FONT_H;
    if (warn) {
        fb_fill_rect(0, sb2, W, FONT_H, C_WARN);
        fb_draw_string(0, sb2,
            "Unsaved changes!  ^X again to quit without saving, or ^S to save first.",
            C_WARNFG, C_WARN);
    } else {
        fb_fill_rect(0, sb2, W, FONT_H, C_SBBG);
        fb_draw_string(0, sb2,
            " ^S Save   ^X Quit   ^K Kill Line   Arrows Move   Enter New Line   Bksp Delete",
            C_HINT, C_SBBG);
    }

    fb_flush();
}

/* ── File load ──────────────────────────────────────────────────────────── */
static void ed_load(const char *path) {
    ed_memset(ed_line, 0, sizeof(ed_line));
    ed_memset(ed_llen, 0, sizeof(ed_llen));
    ed_n = 1; ed_row = 0; ed_col = 0; ed_top = 0;
    ed_dirty = 0;
    ed_line[0][0] = '\0'; ed_llen[0] = 0;

    if (!path || !path[0]) { ed_fname[0] = '\0'; return; }
    ed_strncpy(ed_fname, path, 128u);

    uint32_t fsz  = (uint32_t)sizeof(ed_fbuf) - 1u;
    int      ok   = 0;

    /* FAT32 path: strip leading /mnt */
    if (fat32_ready()) {
        const char *fp = path;
        if (fp[0]=='/'&&fp[1]=='m'&&fp[2]=='n'&&fp[3]=='t') fp += 4;
        uint32_t sz = fsz;
        ok = fat32_read(fp, ed_fbuf, &sz);
        if (ok) fsz = sz;
    }

    if (!ok) {
        /* Ramfs fallback */
        uint64_t rsz = 0;
        const char *rd = ramfs_read(path, &rsz);
        if (rd) {
            if (rsz >= sizeof(ed_fbuf)) rsz = sizeof(ed_fbuf) - 1u;
            for (uint32_t i = 0; i < (uint32_t)rsz; i++) ed_fbuf[i] = (uint8_t)rd[i];
            fsz = (uint32_t)rsz;
            ok  = 1;
        } else {
            fsz = 0;
        }
    }

    if (!ok || fsz == 0u) return;   /* empty / new file — one empty line already set */

    /* Parse raw bytes into line array */
    ed_fbuf[fsz] = '\0';
    ed_n  = 0;
    uint32_t col = 0;
    for (uint32_t i = 0; i <= fsz; i++) {
        char c = (char)ed_fbuf[i];
        if (c == '\r') continue;
        if (c == '\n' || c == '\0') {
            ed_line[ed_n][col] = '\0';
            ed_llen[ed_n]      = col;
            ed_n++;
            col = 0;
            if (ed_n >= ED_MAXLINES) break;
        } else {
            if (col < ED_LINECAP) ed_line[ed_n][col++] = c;
        }
    }
    if (ed_n == 0u) { ed_n = 1u; ed_line[0][0]='\0'; ed_llen[0]=0u; }
}

/* ── File save ──────────────────────────────────────────────────────────── */
static int ed_save(void) {
    if (!ed_fname[0]) return 0;
    if (!fat32_ready()) return 0;

    const char *fp = ed_fname;
    if (fp[0]=='/'&&fp[1]=='m'&&fp[2]=='n'&&fp[3]=='t') fp += 4;

    /* Serialize */
    uint32_t pos = 0;
    uint32_t cap = (uint32_t)sizeof(ed_sbuf) - 1u;
    for (uint32_t r = 0; r < ed_n; r++) {
        uint32_t l = ed_llen[r];
        for (uint32_t c = 0; c < l && pos < cap; c++) ed_sbuf[pos++] = (uint8_t)ed_line[r][c];
        if (r + 1u < ed_n && pos < cap) ed_sbuf[pos++] = '\n';
    }

    int ok = fat32_write(fp, ed_sbuf, pos);
    if (ok) ed_dirty = 0;
    return ok;
}

/* ── Cursor helpers ─────────────────────────────────────────────────────── */
static void ed_clamp_col(void) {
    if (ed_col > ed_llen[ed_row]) ed_col = ed_llen[ed_row];
}
static void ed_scroll(void) {
    uint32_t vr = ed_vis_rows();
    if (ed_row < ed_top)             ed_top = ed_row;
    else if (ed_row >= ed_top + vr)  ed_top = ed_row - vr + 1u;
}

/* ── Text mutations ─────────────────────────────────────────────────────── */
static void ed_insert(char c) {
    if (ed_llen[ed_row] >= ED_LINECAP) return;
    uint32_t l = ed_llen[ed_row];
    for (uint32_t i = l; i > ed_col; i--) ed_line[ed_row][i] = ed_line[ed_row][i-1];
    ed_line[ed_row][ed_col] = c;
    ed_llen[ed_row]++;
    ed_line[ed_row][ed_llen[ed_row]] = '\0';
    ed_col++;
    ed_dirty = 1;
}

static void ed_backspace(void) {
    if (ed_col > 0u) {
        uint32_t l = ed_llen[ed_row];
        for (uint32_t i = ed_col - 1u; i < l - 1u; i++)
            ed_line[ed_row][i] = ed_line[ed_row][i+1u];
        ed_llen[ed_row]--;
        ed_line[ed_row][ed_llen[ed_row]] = '\0';
        ed_col--;
        ed_dirty = 1;
    } else if (ed_row > 0u) {
        /* Merge into previous line */
        uint32_t prev = ed_row - 1u;
        uint32_t pl   = ed_llen[prev];
        uint32_t cl   = ed_llen[ed_row];
        if (pl + cl <= ED_LINECAP) {
            for (uint32_t i = 0; i < cl; i++) ed_line[prev][pl+i] = ed_line[ed_row][i];
            ed_llen[prev] = pl + cl;
            ed_line[prev][pl+cl] = '\0';
            /* Shift lines up */
            for (uint32_t r = ed_row; r + 1u < ed_n; r++) {
                for (uint32_t c = 0; c <= ED_LINECAP; c++) ed_line[r][c] = ed_line[r+1u][c];
                ed_llen[r] = ed_llen[r+1u];
            }
            ed_n--;
            ed_row--;
            ed_col = pl;
            ed_dirty = 1;
        }
    }
}

static void ed_enter(void) {
    if (ed_n >= ED_MAXLINES) return;
    uint32_t r  = ed_row;
    uint32_t sp = ed_col;
    uint32_t rs = ed_llen[r] - sp;   /* remainder after cursor */

    /* Shift lines down */
    for (uint32_t i = ed_n; i > r + 1u; i--) {
        for (uint32_t c = 0; c <= ED_LINECAP; c++) ed_line[i][c] = ed_line[i-1u][c];
        ed_llen[i] = ed_llen[i-1u];
    }
    ed_n++;

    /* New line gets tail of current */
    for (uint32_t c = 0; c < rs; c++) ed_line[r+1u][c] = ed_line[r][sp+c];
    ed_llen[r+1u] = rs;
    ed_line[r+1u][rs] = '\0';

    /* Current line gets head */
    ed_llen[r] = sp;
    ed_line[r][sp] = '\0';

    ed_row++;
    ed_col = 0;
    ed_dirty = 1;
}

static void ed_kill_line(void) {
    if (ed_col < ed_llen[ed_row]) {
        /* Delete from cursor to end of line */
        ed_llen[ed_row] = ed_col;
        ed_line[ed_row][ed_col] = '\0';
        ed_dirty = 1;
    } else if (ed_row + 1u < ed_n) {
        /* Delete the newline (merge next line) */
        uint32_t r  = ed_row;
        uint32_t pl = ed_llen[r];
        uint32_t cl = ed_llen[r+1u];
        if (pl + cl <= ED_LINECAP) {
            for (uint32_t c = 0; c < cl; c++) ed_line[r][pl+c] = ed_line[r+1u][c];
            ed_llen[r] = pl + cl;
            ed_line[r][pl+cl] = '\0';
            for (uint32_t i = r+1u; i+1u < ed_n; i++) {
                for (uint32_t c = 0; c <= ED_LINECAP; c++) ed_line[i][c] = ed_line[i+1u][c];
                ed_llen[i] = ed_llen[i+1u];
            }
            ed_n--;
            ed_dirty = 1;
        }
    }
}

/* ── Public entry point ─────────────────────────────────────────────────── */
void editor_run(const char *path) {
    if (!fb_ready()) {
        vga_print("edit: requires graphical framebuffer mode\n");
        return;
    }

    ed_load(path);
    ed_scroll();

    int warn_pending = 0;   /* one-shot "unsaved" warning state */

    for (;;) {
        ed_render(warn_pending);

        char k = kb_getchar();
        warn_pending = 0;

        if (k == ED_KEY_SAVE) {
            int ok = ed_save();
            if (!ok && ed_fname[0]) {
                /* Save failed: show briefly in status then continue */
                uint32_t sb2 = ed_vis_rows() * FONT_H + FONT_H;
                fb_fill_rect(0, sb2, fb_width(), FONT_H, C_WARN);
                fb_draw_string(0, sb2, "Save failed! Is /mnt mounted?", C_WARNFG, C_WARN);
                fb_flush();
                /* consume next keypress (user acknowledge) */
                kb_getchar();
            }

        } else if (k == ED_KEY_QUIT) {
            if (!ed_dirty) break;   /* clean: quit immediately */
            if (warn_pending) {
                break;             /* already warned: force quit */
            }
            warn_pending = 1;      /* show warning next render */

        } else if (k == ED_KEY_KILL) {
            ed_kill_line();

        } else if (k == ED_KEY_UP) {
            if (ed_row > 0u) { ed_row--; ed_clamp_col(); ed_scroll(); }

        } else if (k == ED_KEY_DOWN) {
            if (ed_row + 1u < ed_n) { ed_row++; ed_clamp_col(); ed_scroll(); }

        } else if (k == ED_KEY_LEFT) {
            if (ed_col > 0u) {
                ed_col--;
            } else if (ed_row > 0u) {
                ed_row--;
                ed_col = ed_llen[ed_row];
                ed_scroll();
            }

        } else if (k == ED_KEY_RIGHT) {
            if (ed_col < ed_llen[ed_row]) {
                ed_col++;
            } else if (ed_row + 1u < ed_n) {
                ed_row++;
                ed_col = 0;
                ed_scroll();
            }

        } else if (k == '\n') {
            ed_enter();
            ed_scroll();

        } else if (k == '\b') {
            ed_backspace();
            ed_scroll();

        } else if ((uint8_t)k >= 0x20u && (uint8_t)k < 0x7Fu) {
            ed_insert(k);
        }
    }

    /* Restore screen */
    fb_fill_rect(0, 0, fb_width(), fb_height(), 0x00000000u);
    fb_flush();
}
