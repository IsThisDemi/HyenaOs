/* installer.c — "Install HyenaOS", the window that opens by itself when the
 * system runs from an installation medium (/etc/hyenaos/live, written by
 * tools/mkdisk.py installer).
 *
 * Introduction → Destination (a disk, never the one the system runs from) →
 * a confirmation that the disk will be erased → Installation, with the
 * progress of /usr/libexec/hyena-install (run as root on a tty whose output
 * comes back here, one "STEP pct text" line at a time) → Summary, Restart. */
#include "wm_internal.h"

extern void shell_do_poweroff(int reboot);
extern int disk_count(void), disk_extent(int, int, uint64_t *, uint64_t *), disk_root(void);
extern struct tty *tty_create(void (*out)(void *, const char *, int), void *ctx, int cols, int rows);
extern void tty_detach(struct tty *);
struct cred;
extern int proc_spawn_as(const char *, char *const[], char *const[], struct tty *, const char *, const struct cred *, int *);

#define HELPER "/usr/libexec/hyena-install"
#define IW 760
#define IH 520
#define SIDE 214                                      /* sidebar width */
#define PAD 36

enum { P_WELCOME, P_DISK, P_CONFIRM, P_RUN, P_DONE, P_ERROR };
static const char *STEPS[] = { "Introduction", "Destination", "Installation", "Summary" };

static int g_win = -1;
static int g_page, g_sel = -1, g_pct, g_pid;
static int g_disks[8], g_ndisks;
static char g_status[96], g_error[128], g_line[160];
static int g_linelen;
static struct tty *g_tty;

/* ── small helpers ──────────────────────────────────────────────────────── */
static void num(char *out, uint64_t v) { char t[24]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); int n = 0; while (k) out[n++] = t[--k]; out[n] = 0; }
static void cat(char *d, const char *s, int max) { int n = str_len(d); for (int i = 0; s[i] && n < max - 1; i++) d[n++] = s[i]; d[n] = 0; }
static void disk_name(char *out, int d) { extern void blk_part_name(int, int, char *, int); blk_part_name(d, -1, out, 16); }
static void disk_size(char *out, int d) {
    uint64_t first, sectors; out[0] = 0;
    if (!disk_extent(d, -1, &first, &sectors)) return;
    uint64_t mb = sectors * 512 / 1000000;            /* sizes as disk makers count them */
    if (mb >= 1000) { num(out, mb / 1000); cat(out, ".", 16); char t[4]; num(t, (mb % 1000) / 100); cat(out, t, 16); cat(out, " GB", 16); }
    else { num(out, mb); cat(out, " MB", 16); }
}
static int stage(void) {                              /* the sidebar step of a page */
    switch (g_page) { case P_WELCOME: return 0; case P_DISK: case P_CONFIRM: return 1; case P_RUN: case P_ERROR: return 2; default: return 3; }
}

static void scan_disks(void) {
    g_ndisks = 0;
    for (int d = 0; d < disk_count() && g_ndisks < 8; d++) if (d != disk_root()) g_disks[g_ndisks++] = d;
    if (g_sel >= g_ndisks) g_sel = -1;
    if (g_ndisks == 1) g_sel = 0;
}

/* Text broken into lines of at most max_w pixels; returns the y after it. */
static int para(gfx_surface_t *s, int font, int x, int y, int max_w, const char *t, uint32_t c) {
    int lh = gfx_font_h(font) + 6;
    while (*t) {
        int n = 0, last_space = -1;
        while (t[n] && t[n] != '\n') {
            if (t[n] == ' ') last_space = n;
            if (gfx_text_wn(font, t, n + 1) > max_w) break;
            n++;
        }
        int cut = n;
        if (t[n] && t[n] != '\n' && last_space > 0) cut = last_space;
        gfx_text_n(s, font, x, y, t, cut, c, 255);
        y += lh;
        t += cut;
        while (*t == ' ' || *t == '\n') t++;
    }
    return y;
}

static void button(gfx_surface_t *s, int x, int y, int w, const char *label, int kind, int enabled) {
    /* kind: 0 secondary, 1 primary (accent), 2 destructive */
    int a = enabled ? 255 : 110, h = 30;
    if (kind == 1) gfx_rrect(s, x, y, w, h, 8, T.accent, a);
    else if (kind == 2) gfx_rrect(s, x, y, w, h, 8, RGB(0xe5, 0x3e, 0x3e), a);
    else { gfx_rrect(s, x, y, w, h, 8, T.dark ? RGB(0x4a, 0x4a, 0x52) : 0xFFFFFF, a);
           gfx_rrect_stroke(s, x, y, w, h, 8, 0, T.dark ? 50 : 36); }
    int tw = gfx_text_w(FONT_UI13M, label);
    gfx_text(s, FONT_UI13M, x + (w - tw) / 2, y + (h - gfx_font_h(FONT_UI13M)) / 2, label,
             kind ? 0xFFFFFF : T.text, enabled ? 255 : 120);
}
/* the two buttons at the bottom right: back (may be 0) and the main one */
#define BTN_Y (IH - 52)
#define BTN_W 150
static int main_x(void) { return IW - PAD - BTN_W; }
static int back_x(void) { return IW - PAD - 2 * BTN_W - 12; }

static void drive_icon(gfx_surface_t *s, int x, int y, int sel) {
    gfx_rrect_grad(s, x, y + 8, 40, 28, 7, RGB(0xd8, 0xd8, 0xde), RGB(0x9a, 0x9a, 0xa4), 255);
    gfx_rrect(s, x + 4, y + 26, 32, 5, 2, RGB(0x6a, 0x6a, 0x74), 255);
    gfx_circle(s, x + 31, y + 17, 2.5f, sel ? T.accent : RGB(0x5c, 0xd6, 0x6b), 255);
}

/* ── drawing ────────────────────────────────────────────────────────────── */
static void render(win_t *w) {
    win_render_chrome(w);
    gfx_surface_t s; gfx_surface(&s, w->surf, w->sw, w->sh, w->sw);
    int top = TITLE_H;
    gfx_fill(&s, 0, top, w->sw, w->sh - top, T.win_bg);

    /* sidebar: the logo and the steps */
    gfx_fill_a(&s, 0, top, SIDE, w->sh - top, T.dark ? 0x000000 : RGB(0x80, 0x80, 0x90), T.dark ? 70 : 22);
    gfx_fill_a(&s, SIDE, top, 1, w->sh - top, T.separator, 255);
    if (SYM.avatar.px) gfx_blit_argb(&s, (SIDE - 72) / 2, top + 30, 72, 72, SYM.avatar.px, SYM.avatar.w, SYM.avatar.h, 255);
    int cur = stage();
    for (int i = 0; i < 4; i++) {
        int y = top + 136 + i * 34;
        uint32_t dot = i < cur ? T.accent : i == cur ? T.accent : T.text_off;
        if (i < cur) {                                 /* done: a check */
            gfx_circle(&s, 34, y + 8, 7, dot, 255);
            gfx_line(&s, 30.5f, y + 8.5f, 33.0f, y + 11.0f, 1.6f, 0xFFFFFF, 255);
            gfx_line(&s, 33.0f, y + 11.0f, 37.5f, y + 5.5f, 1.6f, 0xFFFFFF, 255);
        } else if (i == cur) gfx_circle(&s, 34, y + 8, 7, dot, 255);
        else gfx_ring(&s, 34, y + 8, 6.5f, 1.4f, dot, 255);
        gfx_text(&s, i == cur ? FONT_UI13S : FONT_UI13, 52, y, STEPS[i], i <= cur ? T.text : T.text_dim, 255);
    }

    int x = SIDE + PAD, cw = IW - SIDE - 2 * PAD, y = top + 34;
    char name[16], size[24], t[200];
    switch (g_page) {
    case P_WELCOME:
        gfx_text(&s, FONT_UI28B, x, y, "Install HyenaOS", T.text, 255); y += 56;
        y = para(&s, FONT_UI13, x, y, cw,
                 "HyenaOS will be installed on a disk of this computer, and the computer will start from that disk.", T.text);
        y += 10;
        y = para(&s, FONT_UI13, x, y, cw,
                 "Everything on the disk you choose will be erased. Copy anything you want to keep before you continue.", T.text_dim);
        button(&s, main_x(), BTN_Y, BTN_W, "Continue", 1, 1);
        break;
    case P_DISK:
        gfx_text(&s, FONT_UI28B, x, y, "Choose a disk", T.text, 255); y += 50;
        y = para(&s, FONT_UI13, x, y, cw, "HyenaOS will be installed on this disk.", T.text_dim) + 10;
        if (!g_ndisks) para(&s, FONT_UI13, x, y + 10, cw, "No other disk was found. Connect a disk to install HyenaOS on, then choose Back and Continue.", T.text);
        for (int i = 0; i < g_ndisks; i++) {
            int ry = y + i * 70, sel = i == g_sel;
            gfx_rrect(&s, x, ry, cw, 60, 10, sel ? T.accent : (T.dark ? 0xFFFFFF : 0), sel ? 46 : (T.dark ? 14 : 10));
            if (sel) gfx_rrect_stroke(&s, x, ry, cw, 60, 10, T.accent, 255);
            drive_icon(&s, x + 14, ry + 8, sel);
            disk_name(name, g_disks[i]); disk_size(size, g_disks[i]);
            t[0] = 0; cat(t, "Disk ", sizeof t); cat(t, name, sizeof t);
            gfx_text(&s, FONT_UI13S, x + 70, ry + 12, t, T.text, 255);
            gfx_text(&s, FONT_UI12, x + 70, ry + 33, size, T.text_dim, 255);
        }
        button(&s, back_x(), BTN_Y, BTN_W, "Back", 0, 1);
        button(&s, main_x(), BTN_Y, BTN_W, "Continue", 1, g_sel >= 0);
        break;
    case P_CONFIRM:
        disk_name(name, g_disks[g_sel]); disk_size(size, g_disks[g_sel]);
        t[0] = 0; cat(t, "Erase Disk ", sizeof t); cat(t, name, sizeof t); cat(t, "?", sizeof t);
        gfx_text(&s, FONT_UI28B, x, y, t, T.text, 255); y += 56;
        t[0] = 0; cat(t, "Everything on this ", sizeof t); cat(t, size, sizeof t);
        cat(t, " disk will be deleted and HyenaOS installed in its place. This cannot be undone.", sizeof t);
        para(&s, FONT_UI13, x, y, cw, t, T.text);
        button(&s, back_x(), BTN_Y, BTN_W, "Back", 0, 1);
        button(&s, main_x(), BTN_Y, BTN_W, "Erase and Install", 2, 1);
        break;
    case P_RUN: {
        gfx_text(&s, FONT_UI28B, x, y, "Installing HyenaOS", T.text, 255); y += 64;
        gfx_text_fit(&s, FONT_UI13, x, y, g_status[0] ? g_status : "Starting\xe2\x80\xa6", cw, T.text, 255); y += 30;
        gfx_rrect(&s, x, y, cw, 8, 4, T.dark ? 0xFFFFFF : 0, T.dark ? 30 : 22);
        int fw = cw * g_pct / 100; if (fw < 8) fw = 8;
        gfx_rrect(&s, x, y, fw, 8, 4, T.accent, 255); y += 24;
        num(t, (uint64_t)g_pct); cat(t, "%", sizeof t);
        gfx_text(&s, FONT_UI12, x, y, t, T.text_dim, 255);
        para(&s, FONT_UI12, x, BTN_Y + 6, cw - BTN_W, "Keep the installation disk connected until this finishes.", T.text_dim);
        break; }
    case P_DONE:
        gfx_circle(&s, x + 26, y + 26, 26, T.accent, 255);
        gfx_line(&s, x + 14.0f, y + 27.0f, x + 22.0f, y + 35.0f, 3.2f, 0xFFFFFF, 255);
        gfx_line(&s, x + 22.0f, y + 35.0f, x + 38.0f, y + 18.0f, 3.2f, 0xFFFFFF, 255);
        y += 78;
        gfx_text(&s, FONT_UI28B, x, y, "HyenaOS is installed", T.text, 255); y += 56;
        disk_name(name, g_disks[g_sel]);
        t[0] = 0; cat(t, "Remove the installation disk, then restart. The computer will start HyenaOS from Disk ", sizeof t);
        cat(t, name, sizeof t); cat(t, ".", sizeof t);
        para(&s, FONT_UI13, x, y, cw, t, T.text);
        button(&s, main_x(), BTN_Y, BTN_W, "Restart", 1, 1);
        break;
    case P_ERROR:
        gfx_text(&s, FONT_UI28B, x, y, "The installation stopped", T.text, 255); y += 56;
        y = para(&s, FONT_UI13, x, y, cw, g_error[0] ? g_error : "The installer ended without finishing.", T.text) + 10;
        para(&s, FONT_UI13, x, y, cw, "The disk may now be unusable until HyenaOS is installed on it. Choose Back to try again.", T.text_dim);
        button(&s, main_x(), BTN_Y, BTN_W, "Back", 0, 1);
        break;
    }
    win_damage(w);
}

static void rerender(void) { if (g_win >= 0 && wins[g_win].used && wins[g_win].kind == WK_INSTALLER) render(&wins[g_win]); }

/* ── the helper ─────────────────────────────────────────────────────────── */
static void take_line(const char *l) {
    if (l[0] == 'S' && l[1] == 'T' && l[2] == 'E' && l[3] == 'P' && l[4] == ' ') {
        int p = 0; l += 5;
        while (*l >= '0' && *l <= '9') p = p * 10 + (*l++ - '0');
        if (*l == ' ') l++;
        if (p > 100) p = 100;
        g_pct = p; str_copy(g_status, l, sizeof g_status);
    } else if (l[0] == 'D' && l[1] == 'O' && l[2] == 'N' && l[3] == 'E') {
        g_page = P_DONE; g_pct = 100;
    } else if (l[0] == 'E' && l[1] == 'R' && l[2] == 'R' && l[3] == 'O' && l[4] == 'R') {
        g_page = P_ERROR; str_copy(g_error, l[5] == ' ' ? l + 6 : l + 5, sizeof g_error);
        if (g_error[0] >= 'a' && g_error[0] <= 'z') g_error[0] = (char)(g_error[0] - 32);   /* a sentence */
        cat(g_error, ".", sizeof g_error);
    }
}
static void helper_out(void *ctx, const char *s, int n) {
    (void)ctx;
    wm_lock();
    for (int i = 0; i < n; i++) {
        if (s[i] == '\r') continue;
        if (s[i] == '\n') { g_line[g_linelen] = 0; take_line(g_line); g_linelen = 0; continue; }
        if (g_linelen < (int)sizeof g_line - 1) g_line[g_linelen++] = s[i];
    }
    rerender();
    wm_unlock();
}
/* wm.c: a process exited (the helper, if it ended without a verdict) */
void installer_proc_exited(int pid) {
    if (!pid || pid != g_pid) return;
    g_pid = 0;
    if (g_page == P_RUN) { g_page = P_ERROR; str_copy(g_error, "The installer ended without finishing.", sizeof g_error); }
    if (g_tty) { tty_detach(g_tty); g_tty = 0; }
    rerender();
}

static void start_install(void) {
    char name[16]; disk_name(name, g_disks[g_sel]);
    g_page = P_RUN; g_pct = 0; g_status[0] = 0; g_error[0] = 0; g_linelen = 0;
    g_tty = tty_create(helper_out, 0, 120, 40);
    char *argv[] = { "hyena-install", "install", name, 0 };
    int pid = 0;
    if (!g_tty || proc_spawn_as(HELPER, argv, 0, g_tty, "/", 0 /* root */, &pid)) {
        g_page = P_ERROR; str_copy(g_error, "The installer program (" HELPER ") could not be started.", sizeof g_error);
        return;
    }
    g_pid = pid;
}

/* ── events (builtin.c dispatches here) ─────────────────────────────────── */
static int in_btn(int lx, int ly, int bx) { return lx >= bx && lx < bx + BTN_W && ly >= BTN_Y && ly < BTN_Y + 30; }

int installer_click(win_t *w, int lx, int ly) {
    switch (g_page) {
    case P_WELCOME:
        if (in_btn(lx, ly, main_x())) { scan_disks(); g_page = P_DISK; }
        break;
    case P_DISK: {
        int x = SIDE + PAD, cw = IW - SIDE - 2 * PAD, y0 = TITLE_H + 34 + 50 + gfx_font_h(FONT_UI13) + 6 + 10;
        for (int i = 0; i < g_ndisks; i++)
            if (lx >= x && lx < x + cw && ly >= y0 + i * 70 && ly < y0 + i * 70 + 60) g_sel = i;
        if (in_btn(lx, ly, back_x())) g_page = P_WELCOME;
        if (in_btn(lx, ly, main_x()) && g_sel >= 0) g_page = P_CONFIRM;
        break; }
    case P_CONFIRM:
        if (in_btn(lx, ly, back_x())) g_page = P_DISK;
        if (in_btn(lx, ly, main_x())) start_install();
        break;
    case P_DONE:
        if (in_btn(lx, ly, main_x())) { shell_do_poweroff(1); return 1; }
        break;
    case P_ERROR:
        if (in_btn(lx, ly, main_x())) { scan_disks(); g_page = P_DISK; }
        break;
    }
    render(w);
    return 1;
}

int installer_key(win_t *w, int c) {
    if (c == '\n') {                                  /* the main button */
        int lx = main_x() + 1, ly = BTN_Y + 1;
        if (g_page == P_CONFIRM) return 1;            /* erasing a disk needs a click */
        return installer_click(w, lx, ly);
    }
    if (c == 0x1B && (g_page == P_DISK || g_page == P_CONFIRM)) { g_page = g_page == P_CONFIRM ? P_DISK : P_WELCOME; render(w); return 1; }
    return 0;
}

void installer_rerender(void) { rerender(); }

/* Opens the window (the wm lock is held). */
void win_open_installer(void) {
    if (g_win >= 0 && wins[g_win].used && wins[g_win].kind == WK_INSTALLER) { win_restore(g_win); return; }
    g_win = win_alloc(WK_INSTALLER, APP_ABOUT, "Install HyenaOS", (SW - IW) / 2, MENUBAR_H + 90, IW, IH);
    if (g_win < 0) return;
    if (g_page != P_RUN) { g_page = P_WELCOME; g_sel = -1; }
    win_focus(g_win);
    render(&wins[g_win]);
    win_anim(&wins[g_win], ANIM_OPEN, 18);
}
