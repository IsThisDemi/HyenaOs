/* builtin.c — windows drawn by the window server itself: "About HyenaOS" and
 * alert dialogs (shut down / restart confirmation).  They live in the kernel
 * only until native apps run in userspace (docs/PLAN.md, phase D). */
#include "wm_internal.h"

extern void shell_do_poweroff(int reboot);
extern uint32_t g_net_ip;

static int g_about = -1, g_alert = -1;

static void button(gfx_surface_t *s, int x, int y, int w, int h, const char *label, int primary) {
    if (primary) gfx_rrect_grad(s, x, y, w, h, 7, RGB(0x2e, 0x96, 0xff), RGB(0x0a, 0x7a, 0xf0), 255);
    else { gfx_rrect(s, x, y, w, h, 7, T.dark ? RGB(0x5a, 0x5a, 0x62) : 0xFFFFFF, 255);
           gfx_rrect_stroke(s, x, y, w, h, 7, 0, T.dark ? 60 : 40); }
    int tw = gfx_text_w(FONT_UI13M, label);
    gfx_text(s, FONT_UI13M, x + (w - tw) / 2, y + (h - gfx_font_h(FONT_UI13M)) / 2, label,
             primary ? 0xFFFFFF : T.text, 255);
}

static void row(gfx_surface_t *s, int x, int y, const char *k, const char *v) {
    gfx_text(s, FONT_UI13S, x, y, k, T.text, 255);
    gfx_text(s, FONT_UI13, x + 84, y, v, T.text_dim, 255);
}

static void render_about(win_t *w) {
    win_render_chrome(w);
    gfx_surface_t s; gfx_surface(&s, w->surf, w->sw, w->sh, w->sw);
    gfx_fill(&s, 0, TITLE_H, w->sw, w->sh - TITLE_H, T.win_bg);
    int lx = 44, ly = TITLE_H + 26;
    gfx_shadow(&s, lx, ly, 140, 140, 70, 24, 8, 90);
    if (SYM.avatar.px) gfx_blit_argb(&s, lx, ly, 140, 140, SYM.avatar.px, SYM.avatar.w, SYM.avatar.h, 255);
    int tx = 220;
    gfx_text(&s, FONT_UI28B, tx, TITLE_H + 22, "HyenaOS", T.text, 255);
    gfx_text(&s, FONT_UI13, tx, TITLE_H + 64, "Version 0.9 \xe2\x80\x9cSavanna\xe2\x80\x9d \xc2\xb7 ARM64", T.text_dim, 255);
    uint64_t midr; __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    const char *chip = ((midr >> 24) & 0xFF) == 0x61 ? "Apple Silicon (virtualized)" : "ARMv8-A (virtualized)";
    char ip[24] = "offline";
    if (g_net_ip) { char *p = ip; for (int i = 3; i >= 0; i--) { int v = (g_net_ip >> (i * 8)) & 255; char t[4]; int k = 0;
        do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) *p++ = t[--k]; if (i) *p++ = '.'; } *p = 0; }
    int ry = TITLE_H + 100, x0 = tx;
    row(&s, x0, ry, "Chip", chip);                     ry += 22;
    row(&s, x0, ry, "Memory", "4 GB");                 ry += 22;
    row(&s, x0, ry, "Graphics", "virtio-gpu 1920\xc3\x97" "1080"); ry += 22;
    row(&s, x0, ry, "Network", ip);                    ry += 22;
    row(&s, x0, ry, "Kernel", "hyena-arm64 (EL1, GICv2)");
    button(&s, tx, w->sh - 56, 120, 26, "More Info\xe2\x80\xa6", 0);
    const char *legal = "\xc2\xa9 2026 HyenaOS \xc2\xb7 Fonts: Inter, JetBrains Mono (SIL OFL)";
    gfx_text(&s, FONT_UI11, (w->sw - gfx_text_w(FONT_UI11, legal)) / 2, w->sh - 20, legal, T.text_off, 255);
    win_damage(w);
}

void win_open_about(void) {
    if (g_about >= 0 && wins[g_about].used && wins[g_about].kind == WK_ABOUT) { win_restore(g_about); return; }
    int w = 600, h = 330;
    g_about = win_alloc(WK_ABOUT, APP_ABOUT, "About HyenaOS", (SW - w) / 2, MENUBAR_H + 150, w, h);
    if (g_about < 0) return;
    win_focus(g_about);
    render_about(&wins[g_about]);
    win_anim(&wins[g_about], ANIM_OPEN, 18);
}

/* action: 0 = shut down, 1 = restart */
static void render_alert(win_t *w) {
    win_render_chrome(w);
    gfx_surface_t s; gfx_surface(&s, w->surf, w->sw, w->sh, w->sw);
    gfx_fill(&s, 0, 0, w->sw, w->sh, T.dark ? RGB(0x32, 0x32, 0x38) : RGB(0xf2, 0xf2, 0xf4));
    if (SYM.avatar.px) gfx_blit_argb(&s, (w->sw - 64) / 2, 22, 64, 64, SYM.avatar.px, SYM.avatar.w, SYM.avatar.h, 255);
    const char *t1 = w->alert_action ? "Restart HyenaOS?" : "Shut Down HyenaOS?";
    const char *t2 = "Any unsaved work in open apps will be lost.";
    gfx_text(&s, FONT_UI16S, (w->sw - gfx_text_w(FONT_UI16S, t1)) / 2, 100, t1, T.text, 255);
    gfx_text(&s, FONT_UI12, (w->sw - gfx_text_w(FONT_UI12, t2)) / 2, 128, t2, T.text_dim, 255);
    int bw = (w->sw - 48) / 2;
    button(&s, 16, w->sh - 48, bw, 30, "Cancel", 0);
    button(&s, 32 + bw, w->sh - 48, bw, 30, w->alert_action ? "Restart" : "Shut Down", 1);
    win_damage(w);
}

void win_open_alert(int action) {
    if (g_alert >= 0 && wins[g_alert].used) win_free(g_alert);
    int w = 300, h = 210;
    g_alert = win_alloc(WK_ALERT, APP_ABOUT, "", (SW - w) / 2, (SH - h) / 2 - 80, w, h);
    if (g_alert < 0) return;
    wins[g_alert].alert_action = action;
    win_focus(g_alert);
    render_alert(&wins[g_alert]);
    win_anim(&wins[g_alert], ANIM_OPEN, 14);
}

extern int installer_click(win_t *, int, int), installer_key(win_t *, int);
extern void installer_rerender(void);

int builtin_click(win_t *w, int lx, int ly) {
    if (w->kind == WK_INSTALLER) return installer_click(w, lx, ly);
    if (w->kind == WK_ALERT) {
        int bw = (w->sw - 48) / 2;
        if (ly >= w->sh - 48 && ly < w->sh - 18) {
            if (lx >= 16 && lx < 16 + bw) { win_close((int)(w - wins)); return 1; }
            if (lx >= 32 + bw && lx < 32 + 2 * bw) { shell_do_poweroff(w->alert_action); return 1; }
        }
    }
    return 0;
}

int builtin_key(win_t *w, int c) {
    if (w->kind == WK_INSTALLER) return installer_key(w, c);
    if (w->kind == WK_ALERT) {
        if (c == '\n') { shell_do_poweroff(w->alert_action); return 1; }
        if (c == 0x1B) { win_close((int)(w - wins)); return 1; }
    }
    if (w->kind == WK_ABOUT && c == 0x1B) { win_close((int)(w - wins)); return 1; }
    return 0;
}

/* Re-render built-in windows after a theme change. */
void builtin_rerender(void) {
    if (g_about >= 0 && wins[g_about].used && wins[g_about].kind == WK_ABOUT) render_about(&wins[g_about]);
    if (g_alert >= 0 && wins[g_alert].used && wins[g_alert].kind == WK_ALERT) render_alert(&wins[g_alert]);
    installer_rerender();
}
