/* shell_ui.c — the HyenaOS desktop shell drawn by the compositor:
 *   menu bar (Hyena menu, app menus, status items, clock), dock (magnification,
 *   tooltips, running dots, launch bounce), Launchpad, Spotlight (apps +
 *   calculator), Control Center, notification banners, Cmd-Tab switcher,
 *   Mission Control, desktop context menu and the lock screen.
 *
 * All panels use the same "glass" material: the composited backdrop is blurred
 * into a scratch buffer, masked with an anti-aliased rounded rect and tinted. */
#include "wm_internal.h"

extern volatile uint64_t g_wall_time;
extern volatile uint32_t g_wall_tick, timer_ticks;
extern uint32_t g_net_ip;
extern void cursor_set_hidden(int h);
extern void wm_request_spawn(const char *path);
extern int  vfs2_stat(const char *p, uint32_t *size, int *is_dir, uint32_t uid, uint32_t gid);
extern int  assets_load_wallpaper(const char *name);
extern void win_open_about(void);
extern void win_open_alert(int action);
extern int  input_modifiers(void);

#define KEY_UP        0x11
#define KEY_DOWN      0x12
#define KEY_LEFT      0x1C
#define KEY_RIGHT     0x1D
#define KEY_SWITCHER  0x14
#define KEY_SW_COMMIT 0x15
#define KEY_SUPER     0x1F
#define KEY_SETTINGS  0x88
#define KEY_MISSION   0x8D
#define KEY_SPOTLIGHT 0x8E
#define KEY_LAUNCHPAD 0x8F
#define KEY_ESC       0x1B

/* ── State ─────────────────────────────────────────────────────────────── */
static int g_locked = 1; static uint64_t g_lock_t0; static int g_unlocking;
static char g_pw[32]; static int g_pwlen; static int g_pw_shake; static uint64_t g_pw_t0;
static int g_menu = -1, g_menu_hover = -1;          /* open menu-bar menu */
static int g_ctx = 0, g_ctx_x, g_ctx_y, g_ctx_hover = -1, g_ctx_app = -1;
static int g_spot = 0, g_spot_sel = 0; static char g_spot_q[64]; static int g_spot_n;
static int g_lp = 0; static uint64_t g_lp_t0; static int g_lp_closing; static char g_lp_q[32]; static int g_lp_n; static int g_lp_hover = -1, g_lp_page;
static int g_cc = 0; static int g_dnd = 0; static int g_wall_idx = 0;
static int g_sw = 0, g_sw_sel = 0; static int g_sw_apps[64], g_sw_n;
static int g_mc = 0; static uint64_t g_mc_t0; static int g_mc_hover = -1;
static int g_dock_hx = -1;                          /* pointer x over the dock, -1 = none */
static int g_dock_tip = -1;
static uint64_t g_bounce_t0[MAX_APPS];
static int g_last_minute = -1;
static int g_ptr_x, g_ptr_y;

typedef struct { int app; char title[48]; char body[96]; uint64_t t0; int used; } notif_t;
#define NOTIF_MAX 4
static notif_t g_notif[NOTIF_MAX];

static uint32_t *g_tmp;     /* scratch for glass blur (SW×SH) */

int ui_locked(void) { return g_locked; }
int shell_ui_modal(void) {
    if (g_locked && !g_unlocking) return 1;
    if (g_mc) return 1;
    if (g_lp && !g_lp_closing && g_ticks - g_lp_t0 >= 14) return 1;
    return 0;
}

/* ── Time ──────────────────────────────────────────────────────────────── */
uint64_t wall_time(void) { return g_wall_time + (uint32_t)(timer_ticks - g_wall_tick) / 100u; }
static void civil(uint64_t t, int *y, int *mo, int *d, int *wd, int *h, int *mi) {
    int64_t days = (int64_t)(t / 86400); int64_t secs = (int64_t)(t % 86400);
    *h = (int)(secs / 3600); *mi = (int)(secs / 60 % 60);
    *wd = (int)((days + 4) % 7);               /* 1970-01-01 was a Thursday */
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1); *mo = (int)(mp < 10 ? mp + 3 : mp - 9); *y = (int)(yy + (*mo <= 2));
}
static const char *k_wd[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *k_wdl[7] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *k_mo[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static const char *k_mol[12] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };

static char *put_s(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static char *put_n(char *p, int v, int pad2) {
    if (pad2 && v < 10) *p++ = '0';
    char t[12]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) *p++ = t[--k];
    return p;
}
void fmt_time(char *out, int with_date) {
    int y, mo, d, wd, h, mi; civil(wall_time(), &y, &mo, &d, &wd, &h, &mi); (void)y;
    char *p = out;
    if (with_date && g_clock_date) { p = put_s(p, k_wd[wd]); *p++ = ' '; p = put_n(p, d, 0); *p++ = ' '; p = put_s(p, k_mo[mo - 1]); p = put_s(p, "  "); }
    if (g_clock_24h) { p = put_n(p, h, 1); *p++ = ':'; p = put_n(p, mi, 1); *p = 0; return; }
    p = put_n(p, h % 12 ? h % 12 : 12, 0); *p++ = ':'; p = put_n(p, mi, 1);
    p = put_s(p, h < 12 ? " AM" : " PM"); *p = 0;
}

/* ── Glass material ────────────────────────────────────────────────────── */
static void glass(gfx_surface_t *s, int x, int y, int w, int h, int r, uint32_t tint, int ta, int radius) {
    if (w <= 0 || h <= 0) return;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > SW ? SW : x + w, y1 = y + h > SH ? SH : y + h;
    int cw = x1 - x0, ch = y1 - y0;
    if (cw <= 0 || ch <= 0) return;
    for (int yy = 0; yy < ch; yy++) mem_copy(&g_tmp[yy * cw], &s->px[(y0 + yy) * s->stride + x0], (uint64_t)cw * 4);
    gfx_surface_t t; gfx_surface(&t, g_tmp, cw, ch, cw);
    gfx_blur(&t, 0, 0, cw, ch, radius);
    gfx_blit_rr(s, x0, y0, g_tmp, cw, ch, cw, r, 255);
    gfx_rrect(s, x, y, w, h, r, tint, ta);
    gfx_rrect_stroke(s, x, y, w, h, r, T.dark ? 0xFFFFFF : 0, T.dark ? 40 : 30);
}

/* ── Notifications ─────────────────────────────────────────────────────── */
void shell_notify(int app, const char *title, const char *body) {
    if (g_dnd) return;
    int slot = 0; uint64_t oldest = ~0ull;
    for (int i = 0; i < NOTIF_MAX; i++) { if (!g_notif[i].used) { slot = i; break; } if (g_notif[i].t0 < oldest) { oldest = g_notif[i].t0; slot = i; } }
    notif_t *n = &g_notif[slot];
    n->used = 1; n->app = app; n->t0 = g_ticks;
    str_copy(n->title, title, sizeof n->title); str_copy(n->body, body, sizeof n->body);
    dmg_add(SW - 420, MENUBAR_H, 420, 400);
}
#define NOTIF_W 360
#define NOTIF_H 72
static void notif_rect(int order, uint64_t t0, int *x, int *y, int *alpha) {
    uint64_t age = g_ticks - t0;
    float in = ease_out(age / 22.f);
    float out = age > 500 ? (age - 500) / 25.f : 0.f;
    *x = SW - NOTIF_W - 12 + (int)((1 - in) * (NOTIF_W + 20));
    *y = MENUBAR_H + 10 + order * (NOTIF_H + 10);
    *alpha = (int)(255 * (1 - (out > 1 ? 1 : out)));
}
static void draw_notifs(gfx_surface_t *s) {
    int order = 0;
    for (int i = 0; i < NOTIF_MAX; i++) {
        notif_t *n = &g_notif[i]; if (!n->used) continue;
        int x, y, a; notif_rect(order++, n->t0, &x, &y, &a);
        if (a <= 0) continue;
        gfx_shadow(s, x, y, NOTIF_W, NOTIF_H, 18, 26, 8, 90 * a / 255);
        glass(s, x, y, NOTIF_W, NOTIF_H, 18, T.glass_tint, T.glass_a * a / 255, 40);
        draw_icon(s, n->app, x + 12, y + (NOTIF_H - 40) / 2, 40, a);
        gfx_text_fit(s, FONT_UI13S, x + 62, y + 15, n->title, NOTIF_W - 120, T.text, a);
        gfx_text_fit(s, FONT_UI13, x + 62, y + 36, n->body, NOTIF_W - 76, T.text_dim, a);
        gfx_text(s, FONT_UI12, x + NOTIF_W - 14 - gfx_text_w(FONT_UI12, "now"), y + 15, "now", T.text_dim, a);
    }
}

/* ── Menus ─────────────────────────────────────────────────────────────── */
enum { A_NONE, A_ABOUT, A_SETTINGS, A_LOCK, A_RESTART, A_SHUTDOWN, A_QUIT, A_NEWWIN, A_CLOSE,
       A_MIN, A_ZOOM, A_TILE_L, A_TILE_R, A_FRONT, A_MISSION, A_LAUNCHPAD, A_SPOTLIGHT,
       A_DARK, A_WALLPAPER, A_TERMINAL, A_HELP, A_FULLSCREEN,
       A_APP_OPEN, A_APP_KEEP, A_APP_UNKEEP, A_APP_QUIT, A_APP_SHOW };
typedef struct { const char *label, *keys; int action; } mitem_t;

static const mitem_t m_hyena[] = {
    { "About HyenaOS", 0, A_ABOUT }, { 0 }, { "System Settings…", "⌘,", A_SETTINGS }, { 0 },
    { "Lock Screen", "⌃⌘Q", A_LOCK }, { 0 }, { "Restart…", 0, A_RESTART }, { "Shut Down…", 0, A_SHUTDOWN }, { (const char *)-1 } };
static const mitem_t m_app[] = {
    { "About This App", 0, A_ABOUT }, { 0 }, { "Hide", "⌘H", A_MIN }, { 0 }, { "Quit", "⌘Q", A_QUIT }, { (const char *)-1 } };
static const mitem_t m_file[] = {
    { "New Window", "⌘N", A_NEWWIN }, { "Close Window", "⌘W", A_CLOSE }, { (const char *)-1 } };
static const mitem_t m_edit[] = {
    { "Undo", "⌘Z", A_NONE }, { "Redo", "⇧⌘Z", A_NONE }, { 0 }, { "Cut", "⌘X", A_NONE },
    { "Copy", "⌘C", A_NONE }, { "Paste", "⌘V", A_NONE }, { "Select All", "⌘A", A_NONE }, { (const char *)-1 } };
static const mitem_t m_view[] = {
    { "Enter Full Screen", "⌃⌘F", A_FULLSCREEN }, { 0 }, { "Mission Control", "F3", A_MISSION },
    { "Launchpad", "F4", A_LAUNCHPAD }, { "Spotlight", "⌘Space", A_SPOTLIGHT }, { 0 },
    { "Toggle Dark Mode", 0, A_DARK }, { (const char *)-1 } };
static const mitem_t m_window[] = {
    { "Minimize", "⌘M", A_MIN }, { "Zoom", 0, A_ZOOM }, { 0 }, { "Tile Window to Left", "⌘←", A_TILE_L },
    { "Tile Window to Right", "⌘→", A_TILE_R }, { 0 }, { "Bring All to Front", 0, A_FRONT }, { (const char *)-1 } };
static const mitem_t m_help[] = { { "HyenaOS Help", 0, A_HELP }, { (const char *)-1 } };
static const mitem_t m_ctx[] = {
    { "Open Terminal", 0, A_TERMINAL }, { 0 }, { "Change Wallpaper", 0, A_WALLPAPER },
    { "Toggle Dark Mode", 0, A_DARK }, { 0 }, { "Show Launchpad", 0, A_LAUNCHPAD }, { "About HyenaOS", 0, A_ABOUT }, { (const char *)-1 } };

/* The open context menu: the desktop's, or one built for an app (Dock, Launchpad). */
static const mitem_t *g_ctx_menu = m_ctx;
static mitem_t g_app_ctx[8];
static void app_ctx_build(int app) {
    int n = 0, running = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wins[i].used && wins[i].app == app && !wins[i].popup) running = 1;
    if (running) g_app_ctx[n++] = (mitem_t){ "Show All Windows", 0, A_APP_SHOW };
    else if (app != APP_TRASH) g_app_ctx[n++] = (mitem_t){ "Open", 0, A_APP_OPEN };
    if (app != APP_LAUNCHPAD && app != APP_TRASH && g_apps[app].kind != AK_RUNNING) {
        g_app_ctx[n++] = (mitem_t){ 0, 0, 0 };
        g_app_ctx[n++] = app_pinned(app) ? (mitem_t){ "Remove from Dock", 0, A_APP_UNKEEP } : (mitem_t){ "Keep in Dock", 0, A_APP_KEEP };
    }
    if (running) { g_app_ctx[n++] = (mitem_t){ 0, 0, 0 }; g_app_ctx[n++] = (mitem_t){ "Quit", 0, A_APP_QUIT }; }
    g_app_ctx[n++] = (mitem_t){ (const char *)-1, 0, 0 };
    g_ctx_menu = g_app_ctx; g_ctx_app = app;
}

static const mitem_t *const k_menus[] = { m_hyena, m_app, m_file, m_edit, m_view, m_window, m_help };
static const char *const k_menu_names[] = { 0, 0, "File", "Edit", "View", "Window", "Help" };
#define NMENUS 7
static int g_mb_x[NMENUS], g_mb_w[NMENUS];

static int item_enabled(const mitem_t *it) {
    if (it->action == A_NONE) return 0;
    if ((it->action == A_CLOSE || it->action == A_MIN || it->action == A_ZOOM || it->action == A_TILE_L ||
         it->action == A_TILE_R || it->action == A_QUIT || it->action == A_FULLSCREEN) && focus_id < 0) return 0;
    return 1;
}
static int menu_count(const mitem_t *m) { int n = 0; while (m[n].label != (const char *)-1) n++; return n; }
#define MI_H 24
#define MS_H 11
static void menu_size(const mitem_t *m, int *w, int *h) {
    int n = menu_count(m), mw = 200, hh = 10;
    for (int i = 0; i < n; i++) {
        if (!m[i].label) { hh += MS_H; continue; }
        int lw = gfx_text_w(FONT_UI13, m[i].label) + (m[i].keys ? gfx_text_w(FONT_UI13, m[i].keys) + 40 : 0) + 44;
        if (lw > mw) mw = lw;
        hh += MI_H;
    }
    *w = mw; *h = hh;
}
static int menu_item_at(const mitem_t *m, int mx, int my, int x, int y) {
    int w, h; menu_size(m, &w, &h);
    if (mx < x || mx >= x + w || my < y || my >= y + h) return -1;
    int yy = y + 5, n = menu_count(m);
    for (int i = 0; i < n; i++) {
        int ih = m[i].label ? MI_H : MS_H;
        if (my >= yy && my < yy + ih) return m[i].label && item_enabled(&m[i]) ? i : -1;
        yy += ih;
    }
    return -1;
}
static void draw_menu(gfx_surface_t *s, const mitem_t *m, int x, int y, int hover) {
    int w, h; menu_size(m, &w, &h);
    gfx_shadow(s, x, y, w, h, 10, 24, 10, 110);
    glass(s, x, y, w, h, 10, T.glass_tint, T.glass_a + 20, 30);
    int yy = y + 5, n = menu_count(m);
    for (int i = 0; i < n; i++) {
        if (!m[i].label) { gfx_fill_a(s, x + 10, yy + 5, w - 20, 1, T.dark ? 0xFFFFFF : 0, 40); yy += MS_H; continue; }
        int en = item_enabled(&m[i]);
        uint32_t c = en ? T.text : T.text_off;
        if (i == hover && en) { gfx_rrect(s, x + 5, yy, w - 10, MI_H, 5, T.accent, 255); c = 0xFFFFFF; }
        gfx_text(s, FONT_UI13, x + 16, yy + (MI_H - gfx_font_h(FONT_UI13)) / 2, m[i].label, c, 255);
        if (m[i].keys)
            gfx_text(s, FONT_UI13, x + w - 16 - gfx_text_w(FONT_UI13, m[i].keys), yy + (MI_H - gfx_font_h(FONT_UI13)) / 2,
                     m[i].keys, i == hover && en ? 0xFFFFFF : T.text_dim, 255);
        yy += MI_H;
    }
}

const char *app_name_of_focus(void) {
    if (focus_id < 0 || !wins[focus_id].used) return "Desktop";
    win_t *w = &wins[focus_id];
    if (w->kind == WK_CLIENT && (w->app == APP_ABOUT || w->app < 0)) return w->title;
    if (w->kind == WK_INSTALLER) return "Install HyenaOS";
    if (w->kind == WK_ABOUT || w->kind == WK_ALERT) return "HyenaOS";
    return g_apps[w->app].name;
}

/* ── Menu bar ──────────────────────────────────────────────────────────── */
static void draw_menubar(gfx_surface_t *s) {
    gfx_blit(s, 0, 0, g_wall_blur, SW, MENUBAR_H, SW);
    gfx_fill_a(s, 0, 0, SW, MENUBAR_H, T.bar_tint, T.bar_a);
    gfx_fill_a(s, 0, MENUBAR_H - 1, SW, 1, 0, 40);
    uint32_t fg = T.dark ? 0xFFFFFF : RGB(0x1d, 0x1d, 0x1f);
    int ty = (MENUBAR_H - gfx_font_h(FONT_UI13)) / 2;
    int x = 12;
    for (int i = 0; i < NMENUS; i++) {
        int w;
        if (i == 0) w = 34;
        else if (i == 1) w = gfx_text_w(FONT_UI13S, app_name_of_focus()) + 20;
        else w = gfx_text_w(FONT_UI13, k_menu_names[i]) + 20;
        g_mb_x[i] = x; g_mb_w[i] = w;
        if (g_menu == i) gfx_rrect(s, x, 3, w, MENUBAR_H - 6, 5, fg, T.dark ? 50 : 40);
        if (i == 0) {
            if (SYM.logo18.px) gfx_blit_argb(s, x + 8, (MENUBAR_H - 18) / 2, 18, 18, SYM.logo18.px, 18, 18, 255);
        } else if (i == 1) gfx_text(s, FONT_UI13S, x + 10, ty, app_name_of_focus(), fg, 255);
        else gfx_text(s, FONT_UI13, x + 10, ty, k_menu_names[i], fg, 255);
        x += w;
    }
    /* status items, right to left */
    char clock[40]; fmt_time(clock, 1);
    int rx = SW - 14 - gfx_text_w(FONT_UI13, clock);
    gfx_text(s, FONT_UI13, rx, ty, clock, fg, 255);
    rx -= 34;
    if (SYM.control16.px) { if (g_cc) gfx_rrect(s, rx - 6, 3, 28, MENUBAR_H - 6, 5, fg, 50);
        gfx_blit_argb(s, rx, (MENUBAR_H - 16) / 2, 16, 16, SYM.control16.px, 16, 16, 255); }
    rx -= 32;
    if (SYM.search16.px) { if (g_spot) gfx_rrect(s, rx - 6, 3, 28, MENUBAR_H - 6, 5, fg, 50);
        gfx_blit_argb(s, rx, (MENUBAR_H - 16) / 2, 16, 16, SYM.search16.px, 16, 16, 255); }
    rx -= 32;
    if (SYM.wifi18.px) gfx_blit_argb(s, rx, (MENUBAR_H - 18) / 2, 18, 18, SYM.wifi18.px, 18, 18, 255);
    rx -= 32;
    if (SYM.volume18.px) gfx_blit_argb(s, rx, (MENUBAR_H - 18) / 2, 18, 18, SYM.volume18.px, 18, 18, 255);
}
static int status_hit(int x) {   /* 1 = control center, 2 = spotlight */
    char clock[40]; fmt_time(clock, 1);
    int rx = SW - 14 - gfx_text_w(FONT_UI13, clock) - 34;
    if (x >= rx - 8 && x < rx + 24) return 1;
    rx -= 32;
    if (x >= rx - 8 && x < rx + 24) return 2;
    return 0;
}

/* ── Dock ──────────────────────────────────────────────────────────────── */
/* Dock items: pinned and running apps (apps.c), a separator (-1), the Trash. */
#define MAXDOCK 48
#define SEP_W 14
static int k_dock[MAXDOCK], NDOCK;
/* Dragging a Dock icon: the item follows the pointer, a gap (-2) opens where
 * it would land; dropped far above the Dock, a pinned app is removed. */
static int g_drag_app = -1, g_drag_on, g_drag_gap = -1, g_drag_x, g_drag_y, g_press_x, g_press_y, g_press_item = -1;
#define DOCK_GAP_ITEM (-2)
static int drag_removing(void) { return g_drag_on && g_drag_y < SH - DOCK_BOTTOM - DOCK_H - 90; }
static void dock_items(void) {
    int n = apps_dock_list(k_dock, MAXDOCK - 3);
    if (g_drag_on) {
        int k = 0;
        for (int i = 0; i < n; i++) if (k_dock[i] != g_drag_app) k_dock[k++] = k_dock[i];
        n = k;
        if (!drag_removing() && g_drag_gap >= 0) {
            int at = g_drag_gap > n ? n : g_drag_gap;
            for (int i = n; i > at; i--) k_dock[i] = k_dock[i - 1];
            k_dock[at] = DOCK_GAP_ITEM; n++;
        }
    }
    k_dock[n++] = -1; k_dock[n++] = APP_TRASH;
    NDOCK = n;
}
typedef struct { int x, y, size; } dslot_t;
static dslot_t g_ds[MAXDOCK];
static int g_dock_x, g_dock_w;

static int app_running(int app) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wins[i].used && wins[i].app == app && wins[i].state != WS_HIDDEN) return 1;
    return 0;
}

static void dock_layout(void) {
    dock_items();
    /* nominal (unmagnified) centres, used to compute the magnification */
    int base_w = 2 * DOCK_PAD, nom[MAXDOCK];
    for (int i = 0; i < NDOCK; i++) base_w += (k_dock[i] == -1 ? SEP_W : DOCK_ICON) + (i ? DOCK_GAP : 0);
    int x = (SW - base_w) / 2 + DOCK_PAD;
    for (int i = 0; i < NDOCK; i++) { int w = k_dock[i] == -1 ? SEP_W : DOCK_ICON; nom[i] = x + w / 2; x += w + DOCK_GAP; }
    int total = 2 * DOCK_PAD, sz[MAXDOCK];
    for (int i = 0; i < NDOCK; i++) {
        int s = k_dock[i] == -1 ? SEP_W : DOCK_ICON;
        if (k_dock[i] >= 0 && g_dock_hx >= 0 && !g_drag_on) {
            float d = (float)(g_dock_hx - nom[i]) / 170.f; if (d < 0) d = -d;
            if (d < 1.f) { float f = (1 - d * d); f *= f; s = DOCK_ICON + (int)((DOCK_MAG - DOCK_ICON) * f); }
        }
        sz[i] = s; total += s + (i ? DOCK_GAP : 0);
    }
    g_dock_w = total; g_dock_x = (SW - total) / 2;
    int base = SH - DOCK_BOTTOM - DOCK_PAD;
    x = g_dock_x + DOCK_PAD;
    for (int i = 0; i < NDOCK; i++) {
        g_ds[i].x = x; g_ds[i].size = sz[i];
        g_ds[i].y = base - (k_dock[i] == -1 ? DOCK_ICON : sz[i]);
        x += sz[i] + DOCK_GAP;
    }
}
static void dock_box(int *x, int *y, int *w, int *h) {
    dock_items();
    int maxw = 2 * DOCK_PAD + NDOCK * (DOCK_ICON + DOCK_GAP) + (DOCK_MAG - DOCK_ICON) * 4 + 80;
    *x = (SW - maxw) / 2; *w = maxw;
    *y = SH - DOCK_BOTTOM - DOCK_PAD - DOCK_MAG - 70; *h = SH - *y;
}
void dock_icon_rect(int app, int *x, int *y, int *size) {
    dock_layout();
    for (int i = 0; i < NDOCK; i++) if (k_dock[i] == app) { *x = g_ds[i].x; *y = g_ds[i].y; *size = g_ds[i].size; return; }
    *x = SW / 2; *y = SH - DOCK_H; *size = DOCK_ICON;
}

static void draw_dock(gfx_surface_t *s) {
    dock_layout();
    int dy = SH - DOCK_BOTTOM - DOCK_H;
    gfx_shadow(s, g_dock_x, dy, g_dock_w, DOCK_H, DOCK_R, 30, 8, 70);
    glass(s, g_dock_x, dy, g_dock_w, DOCK_H, DOCK_R, T.dock_tint, T.dock_a, 36);
    for (int i = 0; i < NDOCK; i++) {
        int app = k_dock[i];
        if (app == DOCK_GAP_ITEM) continue;
        if (app < 0) { gfx_fill_a(s, g_ds[i].x + SEP_W / 2, dy + 12, 1, DOCK_H - 24, T.dark ? 0xFFFFFF : 0, 60); continue; }
        int by = 0;
        if (g_bounce_t0[app]) {
            uint64_t age = g_ticks - g_bounce_t0[app];
            if (age < 90) { float p = (age % 45) / 45.f; by = (int)(4 * p * (1 - p) * (age < 45 ? 26 : 14)); }
            else g_bounce_t0[app] = 0;
        }
        draw_icon(s, app, g_ds[i].x, g_ds[i].y - by, g_ds[i].size, 255);
        if (app_running(app)) gfx_circle(s, g_ds[i].x + g_ds[i].size / 2.f, SH - DOCK_BOTTOM - 4.f, 2.2f, T.dark ? 0xFFFFFF : 0x202020, 220);
    }
}

static void draw_dock_drag(gfx_surface_t *s) {
    if (!g_drag_on || g_drag_app < 0) return;
    int sz = DOCK_ICON + 6, rem = drag_removing() && g_drag_app != APP_LAUNCHPAD && app_pinned(g_drag_app);
    draw_icon(s, g_drag_app, g_drag_x - sz / 2, g_drag_y - sz / 2, sz, rem ? 150 : 235);
    if (rem) {
        const char *t = "Remove"; int tw = gfx_text_w(FONT_UI13, t) + 20, th = 24;
        int tx = g_drag_x - tw / 2, ty = g_drag_y + sz / 2 + 6;
        glass(s, tx, ty, tw, th, 8, T.glass_tint, T.glass_a + 30, 20);
        gfx_text(s, FONT_UI13, tx + 10, ty + (th - gfx_font_h(FONT_UI13)) / 2, t, T.text, 255);
    }
}
static void draw_dock_tooltip(gfx_surface_t *s) {
    if (g_dock_tip < 0 || g_dock_tip >= NDOCK || k_dock[g_dock_tip] < 0) return;
    int i = g_dock_tip, app = k_dock[i];
    const char *name = g_apps[app].name;
    int tw = gfx_text_w(FONT_UI13, name) + 24, th = 26;
    int tx = g_ds[i].x + g_ds[i].size / 2 - tw / 2, ty = g_ds[i].y - th - 12;
    gfx_shadow(s, tx, ty, tw, th, 8, 14, 4, 80);
    glass(s, tx, ty, tw, th, 8, T.glass_tint, T.glass_a + 30, 20);
    gfx_text(s, FONT_UI13, tx + 12, ty + (th - gfx_font_h(FONT_UI13)) / 2, name, T.text, 255);
}

static int dock_hit(int x, int y) {
    dock_layout();
    if (y < SH - DOCK_BOTTOM - DOCK_H - (DOCK_MAG - DOCK_ICON)) return -1;
    for (int i = 0; i < NDOCK; i++)
        if (k_dock[i] >= 0 && x >= g_ds[i].x - DOCK_GAP / 2 && x < g_ds[i].x + g_ds[i].size + DOCK_GAP / 2 &&
            y >= g_ds[i].y && y < SH) return i;
    return -1;
}

/* ── App launching ─────────────────────────────────────────────────────── */
static void lp_open(void); static void lp_close(void);
void shell_launch(int app) {
    if (app == APP_LAUNCHPAD) { if (g_lp) lp_close(); else lp_open(); return; }
    if (app == APP_CONSOLE) { if (shell_win >= 0) win_restore(shell_win); return; }
    if (app == APP_TERMINAL) {                 /* focus an existing shell, else open one */
        for (int i = nz - 1; i >= 0; i--)
            if (wins[zorder[i]].tty && wins[zorder[i]].state != WS_HIDDEN) { win_restore(zorder[i]); return; }
        wm_open_terminal();
        return;
    }
    if (app == APP_ABOUT) { win_open_about(); return; }
    if (app == APP_TRASH) { shell_notify(APP_TRASH, "Trash", "The Trash is empty."); return; }
    /* bring an existing window of the app to the front */
    for (int i = nz - 1; i >= 0; i--) {
        win_t *w = &wins[zorder[i]];
        if (w->app == app && w->state != WS_HIDDEN) { win_restore(zorder[i]); return; }
    }
    if (app < 0 || app >= g_napps || !g_apps[app].used) return;
    if (!g_apps[app].exec[0]) {
        shell_notify(app, g_apps[app].name, "This application cannot be started from here.");
        return;
    }
    g_bounce_t0[app] = g_ticks ? g_ticks : 1;
    app_exec(app);
}

/* ── Launchpad ─────────────────────────────────────────────────────────── */
#define NLP MAX_APPS
static int lower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int contains_ci(const char *h, const char *n) {
    if (!*n) return 1;
    for (; *h; h++) { const char *a = h, *b = n; while (*a && *b && lower(*a) == lower(*b)) { a++; b++; } if (!*b) return 1; }
    return 0;
}
/* Launchpad: every listed app by name, or those matching the search. */
static int lp_list(int *out) {
    int all[MAX_APPS], n = apps_visible(all, MAX_APPS), k = 0;
    for (int i = 0; i < n; i++) if (!g_lp_q[0] || app_match(all[i], g_lp_q)) out[k++] = all[i];
    return k;
}
#define LP_CELL_W 170
#define LP_CELL_H 150
#define LP_ICON   96
#define LP_COLS   7
#define LP_ROWS   5
#define LP_PAGE   (LP_COLS * LP_ROWS)
static int lp_pages(int n) { return n ? (n + LP_PAGE - 1) / LP_PAGE : 1; }
/* Cell of the idx-th item of the current page (n items on it). */
static void lp_cell(int idx, int n, int *x, int *y) {
    (void)n;
    int gw = LP_COLS * LP_CELL_W, gh = LP_ROWS * LP_CELL_H;
    int ox = (SW - gw) / 2, oy = MENUBAR_H + 110 + (SH - MENUBAR_H - 200 - gh) / 2;
    *x = ox + (idx % LP_COLS) * LP_CELL_W; *y = oy + (idx / LP_COLS) * LP_CELL_H;
}
static void lp_dots_rect(int pages, int *x, int *y, int *w) { *w = pages * 20; *x = (SW - *w) / 2; *y = SH - 70; }
static void lp_open(void) { g_lp = 1; g_lp_closing = 0; g_lp_t0 = g_ticks; g_lp_n = 0; g_lp_q[0] = 0; g_lp_hover = -1; g_lp_page = 0; g_menu = -1; dmg_all(); }
static void lp_close(void) { if (!g_lp || g_lp_closing) return; g_lp_closing = 1; g_lp_t0 = g_ticks; dmg_all(); }
static void draw_launchpad(gfx_surface_t *s) {
    float t = ease_out((g_ticks - g_lp_t0) / 14.f);
    if (g_lp_closing) t = 1 - t;
    int a = (int)(255 * t);
    if (a <= 0) return;
    gfx_surface_t ws = *s;
    for (int y = s->cy0; y < s->cy1; y++) for (int x = s->cx0; x < s->cx1; x++) {
        uint32_t c = gfx_mix(g_wall_blur[y * SW + x], 0x000000, 70);
        s->px[y * s->stride + x] = a >= 255 ? c : gfx_mix(s->px[y * s->stride + x], c, (uint32_t)a);
    }
    (void)ws;
    /* search field */
    int fw = 280, fh = 32, fx = (SW - fw) / 2, fy = MENUBAR_H + 50;
    gfx_rrect(s, fx, fy, fw, fh, 9, 0xFFFFFF, 40 * a / 255);
    gfx_rrect_stroke(s, fx, fy, fw, fh, 9, 0xFFFFFF, 50 * a / 255);
    if (SYM.search16.px) gfx_blit_argb(s, fx + 12, fy + 8, 16, 16, SYM.search16.px, 16, 16, 200 * a / 255);
    gfx_text(s, FONT_UI14, fx + 36, fy + (fh - gfx_font_h(FONT_UI14)) / 2, g_lp_n ? g_lp_q : "Search", g_lp_n ? 0xFFFFFF : RGB(0xc8, 0xc8, 0xd0), a);
    static int list[NLP]; int n = lp_list(list);
    int pages = lp_pages(n); if (g_lp_page >= pages) g_lp_page = pages - 1;
    int first = g_lp_page * LP_PAGE, on = n - first < LP_PAGE ? n - first : LP_PAGE;
    float sc = .9f + .1f * t;
    for (int i = 0; i < on; i++) {
        int cx, cy; lp_cell(i, on, &cx, &cy);
        int isz = (int)(LP_ICON * sc);
        int ix = cx + (LP_CELL_W - isz) / 2, iy = cy + (LP_ICON - isz) / 2 + 6;
        if (i == g_lp_hover) gfx_rrect(s, cx + 18, cy - 4, LP_CELL_W - 36, LP_CELL_H - 10, 18, 0xFFFFFF, 26 * a / 255);
        draw_icon(s, list[first + i], ix, iy, isz, a);
        const char *nm = g_apps[list[first + i]].name;
        int tw = gfx_text_w(FONT_UI13M, nm); if (tw > LP_CELL_W - 16) tw = LP_CELL_W - 16;
        gfx_text_fit(s, FONT_UI13M, cx + (LP_CELL_W - tw) / 2, cy + LP_ICON + 16, nm, LP_CELL_W - 16, 0xFFFFFF, a);
    }
    if (!n) gfx_text(s, FONT_UI20, (SW - gfx_text_w(FONT_UI20, "No Results")) / 2, SH / 2 - 20, "No Results", RGB(0xd0, 0xd0, 0xd8), a);
    if (pages > 1) {                                   /* page dots */
        int dx, dy, dw; lp_dots_rect(pages, &dx, &dy, &dw);
        for (int p = 0; p < pages; p++)
            gfx_circle(s, dx + p * 20 + 10.f, dy + 6.f, 4.f, 0xFFFFFF, (p == g_lp_page ? 230 : 90) * a / 255);
    }
}
static int lp_hit(int x, int y) {                     /* index into lp_list, or -1 */
    static int list[NLP]; int n = lp_list(list);
    int first = g_lp_page * LP_PAGE, on = n - first < LP_PAGE ? n - first : LP_PAGE;
    for (int i = 0; i < on; i++) {
        int cx, cy; lp_cell(i, on, &cx, &cy);
        if (x >= cx + 18 && x < cx + LP_CELL_W - 18 && y >= cy - 4 && y < cy + LP_CELL_H - 14) return first + i;
    }
    return -1;
}
static void lp_turn(int d) {
    static int list[NLP]; int pages = lp_pages(lp_list(list));
    int p = g_lp_page + d; if (p < 0) p = 0; if (p >= pages) p = pages - 1;
    if (p != g_lp_page) { g_lp_page = p; g_lp_hover = -1; dmg_all(); }
}

/* ── Spotlight ─────────────────────────────────────────────────────────── */
#define SP_W 680
#define SP_H 56
#define SP_ROW 46
/* Tiny recursive-descent calculator: + - * / % ^ ( ) and decimals. */
static const char *g_ex; static int g_ex_err;
static double ex_expr(void);
static void ex_ws(void) { while (*g_ex == ' ') g_ex++; }
static double ex_num(void) {
    ex_ws();
    if (*g_ex == '(') { g_ex++; double v = ex_expr(); ex_ws(); if (*g_ex == ')') g_ex++; else g_ex_err = 1; return v; }
    if (*g_ex == '-') { g_ex++; return -ex_num(); }
    if (!((*g_ex >= '0' && *g_ex <= '9') || *g_ex == '.')) { g_ex_err = 1; return 0; }
    double v = 0, f = 0.1; int frac = 0;
    while ((*g_ex >= '0' && *g_ex <= '9') || *g_ex == '.') {
        if (*g_ex == '.') { if (frac) { g_ex_err = 1; return 0; } frac = 1; }
        else if (!frac) v = v * 10 + (*g_ex - '0'); else { v += (*g_ex - '0') * f; f *= .1; }
        g_ex++;
    }
    return v;
}
static double ex_pow(void) {
    double b = ex_num(); ex_ws();
    if (*g_ex == '^') { g_ex++; double e = ex_pow(); double r = 1; int n = (int)e; if (n < 0 || n > 64) { g_ex_err = 1; return 0; } while (n--) r *= b; return r; }
    return b;
}
static double ex_term(void) {
    double v = ex_pow();
    for (;;) { ex_ws(); char o = *g_ex;
        if (o == '*' || o == 'x') { g_ex++; v *= ex_pow(); }
        else if (o == '/') { g_ex++; double d = ex_pow(); if (d == 0) { g_ex_err = 1; return 0; } v /= d; }
        else if (o == '%') { g_ex++; double d = ex_pow(); if (d == 0) { g_ex_err = 1; return 0; } v = v - (double)(int64_t)(v / d) * d; }
        else return v; }
}
static double ex_expr(void) {
    double v = ex_term();
    for (;;) { ex_ws(); char o = *g_ex;
        if (o == '+') { g_ex++; v += ex_term(); } else if (o == '-') { g_ex++; v -= ex_term(); } else return v; }
}
static int calc_eval(const char *q, char *out) {
    int has_op = 0, has_digit = 0;
    for (const char *p = q; *p; p++) {
        if (*p >= '0' && *p <= '9') has_digit = 1;
        else if (*p == '+' || *p == '-' || *p == '*' || *p == '/' || *p == '^' || *p == '%' || *p == 'x') has_op = 1;
        else if (*p != ' ' && *p != '.' && *p != '(' && *p != ')') return 0;
    }
    if (!has_op || !has_digit) return 0;
    g_ex = q; g_ex_err = 0;
    double v = ex_expr(); ex_ws();
    if (g_ex_err || *g_ex) return 0;
    char *p = out; *p++ = '='; *p++ = ' ';
    if (v < 0) { *p++ = '-'; v = -v; }
    if (v > 1e15) { p = put_s(p, "overflow"); *p = 0; return 1; }
    uint64_t ip = (uint64_t)v; double fr = v - (double)ip;
    { char t[24]; int k = 0; uint64_t x = ip; do { t[k++] = (char)('0' + x % 10); x /= 10; } while (x); while (k) *p++ = t[--k]; }
    uint64_t f6 = (uint64_t)(fr * 1000000.0 + .5);
    if (f6 >= 1000000) f6 = 999999;
    if (f6) { *p++ = '.'; char t[7]; for (int i = 5; i >= 0; i--) { t[i] = (char)('0' + f6 % 10); f6 /= 10; } int e = 6; while (e > 0 && t[e - 1] == '0') e--; for (int i = 0; i < e; i++) *p++ = t[i]; }
    *p = 0;
    return 1;
}
typedef struct { int kind; int app; char text[64]; } sres_t;    /* kind 0 app, 1 calc */
static sres_t g_sres[8]; static int g_nsres;
static void spot_update(void) {
    g_nsres = 0;
    char calc[48];
    if (g_spot_n && calc_eval(g_spot_q, calc)) { g_sres[g_nsres].kind = 1; str_copy(g_sres[g_nsres].text, calc, 64); g_nsres++; }
    if (g_spot_n) {                                      /* apps, best matches first */
        int best[8], score[8], nb = 0;
        for (int a = 0; a < g_napps; a++) {
            if (!g_apps[a].used || (g_apps[a].hidden && a != APP_ABOUT) || a == APP_TRASH || a == APP_LAUNCHPAD) continue;
            int sc = app_match(a, g_spot_q);
            if (a == APP_ABOUT) sc = app_match(a, g_spot_q) ? 10 : contains_ci("About HyenaOS", g_spot_q) ? 10 : 0;
            if (!sc) continue;
            int k = nb < 7 ? nb++ : 6;
            if (k == 6 && score[6] >= sc) continue;
            while (k > 0 && score[k - 1] < sc) { best[k] = best[k - 1]; score[k] = score[k - 1]; k--; }
            best[k] = a; score[k] = sc;
        }
        for (int i = 0; i < nb && g_nsres < 8; i++) { g_sres[g_nsres].kind = 0; g_sres[g_nsres].app = best[i]; g_nsres++; }
    }
    if (g_spot_sel >= g_nsres) g_spot_sel = g_nsres ? g_nsres - 1 : 0;
}
static void spot_rect(int *x, int *y, int *w, int *h) {
    *w = SP_W; *x = (SW - SP_W) / 2; *y = SH / 5;
    *h = SP_H + (g_nsres ? 8 + g_nsres * SP_ROW + 8 : 0);
}
static void draw_spotlight(gfx_surface_t *s) {
    int x, y, w, h; spot_rect(&x, &y, &w, &h);
    gfx_shadow(s, x, y, w, h, 16, 40, 16, 140);
    glass(s, x, y, w, h, 16, T.glass_tint, T.glass_a + 25, 40);
    if (SYM.search16.px) gfx_blit_argb(s, x + 20, y + (SP_H - 22) / 2, 22, 22, SYM.search16.px, 16, 16, T.dark ? 200 : 255);
    int ty = y + (SP_H - gfx_font_h(FONT_UI24)) / 2;
    if (g_spot_n) {
        int ex = gfx_text(s, FONT_UI24, x + 56, ty, g_spot_q, T.text, 255);
        if ((g_ticks / 50) % 2 == 0) gfx_fill(s, ex + 2, ty + 3, 2, gfx_font_h(FONT_UI24) - 4, T.accent);
    } else {
        gfx_text(s, FONT_UI24, x + 56, ty, "Spotlight Search", T.text_off, 255);
        if ((g_ticks / 50) % 2 == 0) gfx_fill(s, x + 55, ty + 3, 2, gfx_font_h(FONT_UI24) - 4, T.accent);
    }
    if (!g_nsres) return;
    gfx_fill_a(s, x, y + SP_H, w, 1, T.dark ? 0xFFFFFF : 0, 30);
    int ry = y + SP_H + 8;
    for (int i = 0; i < g_nsres; i++) {
        int sel = (i == g_spot_sel);
        if (sel) gfx_rrect(s, x + 8, ry, w - 16, SP_ROW, 9, T.accent, 255);
        uint32_t c = sel ? 0xFFFFFF : T.text, cd = sel ? RGB(0xdd, 0xea, 0xff) : T.text_dim;
        if (g_sres[i].kind == 1) {
            int calc = app_find("deepin-calculator");
            draw_icon(s, calc >= 0 ? calc : APP_ABOUT, x + 18, ry + 7, 32, 255);
            gfx_text(s, FONT_UI16S, x + 62, ry + (SP_ROW - gfx_font_h(FONT_UI16S)) / 2, g_sres[i].text, c, 255);
            gfx_text(s, FONT_UI13, x + w - 20 - gfx_text_w(FONT_UI13, "Calculator"), ry + (SP_ROW - gfx_font_h(FONT_UI13)) / 2, "Calculator", cd, 255);
        } else {
            int app = g_sres[i].app;
            draw_icon(s, app, x + 18, ry + 7, 32, 255);
            gfx_text(s, FONT_UI14, x + 62, ry + (SP_ROW - gfx_font_h(FONT_UI14)) / 2, app == APP_ABOUT ? "About HyenaOS" : g_apps[app].name, c, 255);
            const char *kind = app == APP_ABOUT ? "System" : "Application";
            gfx_text(s, FONT_UI13, x + w - 20 - gfx_text_w(FONT_UI13, kind), ry + (SP_ROW - gfx_font_h(FONT_UI13)) / 2, kind, cd, 255);
        }
        ry += SP_ROW;
    }
}
static void spot_open(void) { g_spot = 1; g_spot_n = 0; g_spot_q[0] = 0; g_spot_sel = 0; g_nsres = 0; g_menu = -1; dmg_all(); }
static void spot_close(void) { int x, y, w, h; spot_rect(&x, &y, &w, &h); dmg_add(x - 60, y - 40, w + 120, h + 120); g_spot = 0; }
static void spot_activate(int i) {
    if (i < 0 || i >= g_nsres) return;
    sres_t r = g_sres[i];
    spot_close();
    if (r.kind == 0) shell_launch(r.app);
}

/* ── Control Center ────────────────────────────────────────────────────── */
#define CC_W 320
#define CC_H 236
static void cc_rect(int *x, int *y) { *x = SW - CC_W - 10; *y = MENUBAR_H + 6; }
static void tile(gfx_surface_t *s, int x, int y, int w, int h) {
    gfx_rrect(s, x, y, w, h, 14, T.dark ? RGB(0x50, 0x50, 0x58) : 0xFFFFFF, T.dark ? 110 : 170);
}
static void toggle_dot(gfx_surface_t *s, int cx, int cy, int on, const image_t *sym) {
    gfx_circle(s, (float)cx, (float)cy, 15.f, on ? T.accent : (T.dark ? RGB(0x60, 0x60, 0x68) : RGB(0xd8, 0xd8, 0xdc)), 255);
    if (sym && sym->px) gfx_blit_argb(s, cx - 8, cy - 8, 16, 16, sym->px, sym->w, sym->h, on ? 255 : 200);
}
static void draw_cc(gfx_surface_t *s) {
    int x, y; cc_rect(&x, &y);
    gfx_shadow(s, x, y, CC_W, CC_H, 18, 30, 12, 120);
    glass(s, x, y, CC_W, CC_H, 18, T.glass_tint, T.glass_a, 40);
    /* Network tile (left, tall) */
    tile(s, x + 12, y + 12, 144, 136);
    toggle_dot(s, x + 40, y + 44, g_net_ip != 0, &SYM.wifi18);
    gfx_text(s, FONT_UI13S, x + 24, y + 70, "Network", T.text, 255);
    char ip[24] = "Offline";
    if (g_net_ip) { char *p = ip; p = put_n(p, (g_net_ip >> 24) & 255, 0); *p++ = '.'; p = put_n(p, (g_net_ip >> 16) & 255, 0); *p++ = '.';
        p = put_n(p, (g_net_ip >> 8) & 255, 0); *p++ = '.'; p = put_n(p, g_net_ip & 255, 0); *p = 0; }
    gfx_text(s, FONT_UI12, x + 24, y + 90, ip, T.text_dim, 255);
    gfx_text(s, FONT_UI12, x + 24, y + 108, "virtio-net", T.text_dim, 255);
    /* Dark mode tile */
    tile(s, x + 164, y + 12, 144, 64);
    toggle_dot(s, x + 192, y + 44, T.dark, 0);
    gfx_circle(s, x + 192.f, y + 44.f, 7.f, 0xFFFFFF, 255); gfx_circle(s, x + 196.f, y + 41.f, 6.f, T.dark ? T.accent : RGB(0xd8, 0xd8, 0xdc), 255);
    gfx_text(s, FONT_UI13S, x + 214, y + 28, "Dark", T.text, 255);
    gfx_text(s, FONT_UI12, x + 214, y + 46, T.dark ? "On" : "Off", T.text_dim, 255);
    /* Do Not Disturb tile */
    tile(s, x + 164, y + 84, 144, 64);
    toggle_dot(s, x + 192, y + 116, g_dnd, 0);
    gfx_circle(s, x + 192.f, y + 116.f, 7.f, 0xFFFFFF, 255); gfx_circle(s, x + 196.f, y + 113.f, 6.f, g_dnd ? T.accent : (T.dark ? RGB(0x60, 0x60, 0x68) : RGB(0xd8, 0xd8, 0xdc)), 255);
    gfx_text(s, FONT_UI13S, x + 214, y + 100, "Focus", T.text, 255);
    gfx_text(s, FONT_UI12, x + 214, y + 118, g_dnd ? "Do Not Disturb" : "Off", T.text_dim, 255);
    /* Wallpaper tile (wide) */
    tile(s, x + 12, y + 156, CC_W - 24, 68);
    gfx_blit_scaled(s, x + 24, y + 166, 84, 48, g_wall, SW, SH, SW, 8, 255);
    gfx_text(s, FONT_UI13S, x + 122, y + 172, "Wallpaper", T.text, 255);
    gfx_text(s, FONT_UI12, x + 122, y + 192, str_eq(g_wallpaper, "savanna-night.png") ? "Savanna Night — click to change" : "Savanna Dusk — click to change", T.text_dim, 255);
}
static void set_wallpaper(int idx) {
    g_wall_idx = idx;
    settings_set_wallpaper(idx ? "savanna-night.png" : "savanna-dusk.png");
}
static int cc_click(int mx, int my) {
    int x, y; cc_rect(&x, &y);
    if (mx < x || mx >= x + CC_W || my < y || my >= y + CC_H) return 0;
    int lx = mx - x, ly = my - y;
    if (lx >= 164 && ly >= 12 && ly < 76) { settings_set_dark(!T.dark); }
    else if (lx >= 164 && ly >= 84 && ly < 148) { g_dnd = !g_dnd; dmg_all(); }
    else if (ly >= 156) { set_wallpaper(!str_eq(g_wallpaper, "savanna-night.png")); }
    return 1;
}

/* ── Cmd-Tab switcher ──────────────────────────────────────────────────── */
static void sw_build(void) {
    g_sw_n = 0;
    for (int i = nz - 1; i >= 0; i--) {
        win_t *w = &wins[zorder[i]];
        if (w->state == WS_HIDDEN || w->popup) continue;
        int dup = 0; for (int k = 0; k < g_sw_n; k++) if (g_sw_apps[k] == w->app) dup = 1;
        if (!dup && g_sw_n < 64) g_sw_apps[g_sw_n++] = w->app;
    }
}
#define SW_CELL 120
static void sw_rect(int *x, int *y, int *w, int *h) { *w = g_sw_n * SW_CELL + 24; *h = SW_CELL + 36; *x = (SW - *w) / 2; *y = (SH - *h) / 2 - 40; }
static void draw_switcher(gfx_surface_t *s) {
    int x, y, w, h; sw_rect(&x, &y, &w, &h);
    gfx_shadow(s, x, y, w, h, 22, 40, 14, 130);
    glass(s, x, y, w, h, 22, T.glass_tint, T.glass_a + 20, 40);
    for (int i = 0; i < g_sw_n; i++) {
        int cx = x + 12 + i * SW_CELL;
        if (i == g_sw_sel) gfx_rrect(s, cx + 4, y + 12, SW_CELL - 8, SW_CELL - 4, 16, T.dark ? 0xFFFFFF : 0, 40);
        draw_icon(s, g_sw_apps[i], cx + 12, y + 20, SW_CELL - 24, 255);
    }
    if (g_sw_n) {
        const char *nm = g_apps[g_sw_apps[g_sw_sel]].name;
        gfx_text(s, FONT_UI13M, x + 12 + g_sw_sel * SW_CELL + (SW_CELL - gfx_text_w(FONT_UI13M, nm)) / 2, y + SW_CELL + 12, nm, T.text, 255);
    }
}

/* ── Mission Control ───────────────────────────────────────────────────── */
static int mc_list(int *ids) {
    int n = 0;
    for (int i = 0; i < nz; i++) if (wins[zorder[i]].state == WS_OPEN && !wins[zorder[i]].popup) ids[n++] = zorder[i];
    return n;
}
static void mc_target(int k, int n, win_t *w, int *ox, int *oy, int *ow, int *oh) {
    int cols = 1; while (cols * cols < n) cols++;
    int rows = (n + cols - 1) / cols;
    int ax = 90, ay = MENUBAR_H + 90, aw = SW - 180, ah = SH - MENUBAR_H - 260;
    int cw = aw / cols, chh = ah / rows;
    int r = k / cols, c = k % cols;
    float sc = (float)(cw - 60) / w->w; float s2 = (float)(chh - 70) / w->h; if (s2 < sc) sc = s2; if (sc > .8f) sc = .8f;
    *ow = (int)(w->w * sc); *oh = (int)(w->h * sc);
    *ox = ax + c * cw + (cw - *ow) / 2; *oy = ay + r * chh + (chh - 30 - *oh) / 2;
}
static void draw_mc(gfx_surface_t *s) {
    float t = ease_out((g_ticks - g_mc_t0) / 16.f);
    for (int y = s->cy0; y < s->cy1; y++) for (int x = s->cx0; x < s->cx1; x++)
        s->px[y * s->stride + x] = gfx_mix(g_wall[y * SW + x], gfx_mix(g_wall_blur[y * SW + x], 0, 60), (uint32_t)(255 * t));
    int ids[WM_MAX_WINDOWS], n = mc_list(ids);
    for (int k = 0; k < n; k++) {
        win_t *w = &wins[ids[k]];
        int tx, ty, tw, th; mc_target(k, n, w, &tx, &ty, &tw, &th);
        int x = (int)(w->x + (tx - w->x) * t), y = (int)(w->y + (ty - w->y) * t);
        int ww = (int)(w->w + (tw - w->w) * t), wh = (int)(w->h + (th - w->h) * t);
        if (w->chrome_dirty) win_render_chrome(w);
        gfx_shadow(s, x, y, ww, wh, 10, 30, 12, 120);
        gfx_blit_scaled(s, x, y, ww, wh, w->surf, w->sw, w->sh, w->sw, 10, 255);
        if (k == g_mc_hover) { gfx_rrect_stroke(s, x - 3, y - 3, ww + 6, wh + 6, 13, T.accent, 255); gfx_rrect_stroke(s, x - 2, y - 2, ww + 4, wh + 4, 12, T.accent, 255); }
        if (t > .8f) {
            const char *nm = w->title;
            int tw2 = gfx_text_w(FONT_UI13M, nm); if (tw2 > ww) tw2 = ww;
            gfx_rrect(s, x + (ww - tw2) / 2 - 10, y + wh + 12, tw2 + 20, 24, 12, 0, 120);
            gfx_text_fit(s, FONT_UI13M, x + (ww - tw2) / 2, y + wh + 16, nm, ww, 0xFFFFFF, (int)(255 * (t - .8f) * 5));
        }
    }
}
static int mc_hit(int mx, int my) {
    int ids[WM_MAX_WINDOWS], n = mc_list(ids);
    for (int k = 0; k < n; k++) {
        int x, y, w, h; mc_target(k, n, &wins[ids[k]], &x, &y, &w, &h);
        if (mx >= x && mx < x + w && my >= y && my < y + h) return k;
    }
    return -1;
}

/* ── Lock screen ───────────────────────────────────────────────────────── */
static void draw_lock(gfx_surface_t *s) {
    float t = g_unlocking ? 1 - ease_out((g_ticks - g_lock_t0) / 22.f) : 1.f;
    int a = (int)(255 * t);
    if (a <= 0) return;
    for (int y = s->cy0; y < s->cy1; y++) for (int x = s->cx0; x < s->cx1; x++) {
        uint32_t c = gfx_mix(g_wall_blur[y * SW + x], 0, 50);
        s->px[y * s->stride + x] = a >= 255 ? c : gfx_mix(s->px[y * s->stride + x], c, (uint32_t)a);
    }
    int yy, mo, d, wd, h, mi; civil(wall_time(), &yy, &mo, &d, &wd, &h, &mi);
    char date[48], *p = date; p = put_s(p, k_wdl[wd]); *p++ = ' '; p = put_n(p, d, 0); *p++ = ' '; p = put_s(p, k_mol[mo - 1]); *p = 0;
    char tm[8]; p = tm; p = put_n(p, h, 1); *p++ = ':'; p = put_n(p, mi, 1); *p = 0;
    gfx_text(s, FONT_UI20S, (SW - gfx_text_w(FONT_UI20S, date)) / 2, 120, date, RGB(0xf0, 0xf0, 0xf6), a * 230 / 255);
    gfx_text(s, FONT_DISP96, (SW - gfx_text_w(FONT_DISP96, tm)) / 2, 142, tm, 0xFFFFFF, a * 235 / 255);
    int av = 96, ax = (SW - av) / 2, ay = SH - 320;
    gfx_shadow(s, ax, ay, av, av, av / 2, 24, 8, 90 * a / 255);
    if (SYM.avatar.px) gfx_blit_argb(s, ax, ay, av, av, SYM.avatar.px, SYM.avatar.w, SYM.avatar.h, a);
    else gfx_circle(s, ax + av / 2.f, ay + av / 2.f, av / 2.f, T.accent, a);
    gfx_text(s, FONT_UI16S, (SW - gfx_text_w(FONT_UI16S, "Hyena")) / 2, ay + av + 14, "Hyena", 0xFFFFFF, a);
    int shake = 0;
    if (g_pw_shake) { uint64_t age = g_ticks - g_pw_t0; if (age < 30) { int k = (int)(age % 8); shake = (k < 4 ? k : 8 - k) * 4 - 8; } else g_pw_shake = 0; }
    int fw = 220, fh = 34, fx = (SW - fw) / 2 + shake, fy = ay + av + 48;
    gfx_rrect(s, fx, fy, fw, fh, 17, 0xFFFFFF, 50 * a / 255);
    gfx_rrect_stroke(s, fx, fy, fw, fh, 17, 0xFFFFFF, 60 * a / 255);
    if (g_pwlen) {
        for (int i = 0; i < g_pwlen && i < 18; i++) gfx_circle(s, fx + 22.f + i * 11.f, fy + fh / 2.f, 3.2f, 0xFFFFFF, a);
    } else gfx_text(s, FONT_UI13, fx + 18, fy + (fh - gfx_font_h(FONT_UI13)) / 2, "Enter Password", RGB(0xdd, 0xdd, 0xe6), a * 200 / 255);
    gfx_circle(s, fx + fw - 17.f, fy + fh / 2.f, 11.f, 0xFFFFFF, (g_pwlen ? 90 : 40) * a / 255);
    gfx_line(s, fx + fw - 22.f, fy + fh / 2.f, fx + fw - 12.f, fy + fh / 2.f, 1.6f, 0xFFFFFF, a);
    gfx_line(s, fx + fw - 16.f, fy + fh / 2.f - 4.f, fx + fw - 12.f, fy + fh / 2.f, 1.6f, 0xFFFFFF, a);
    gfx_line(s, fx + fw - 16.f, fy + fh / 2.f + 4.f, fx + fw - 12.f, fy + fh / 2.f, 1.6f, 0xFFFFFF, a);
    const char *hint = "Press Return to unlock";
    gfx_text(s, FONT_UI12, (SW - gfx_text_w(FONT_UI12, hint)) / 2, fy + fh + 14, hint, RGB(0xe0, 0xe0, 0xe8), a * 180 / 255);
}
static void lock_now(void) {
    g_locked = 1; g_unlocking = 0; g_pwlen = 0; g_menu = -1; g_spot = 0; g_cc = 0; g_ctx = 0;
    dmg_all();
}
static void unlock(void) {
    /* Accounts arrive with Part 4 (docs/PLAN.md): any password is accepted. */
    g_unlocking = 1; g_lock_t0 = g_ticks; g_pwlen = 0; dmg_all();
}

/* ── Actions ───────────────────────────────────────────────────────────── */
static void psci(uint64_t fn) { register uint64_t x0 __asm__("x0") = fn; __asm__ volatile("hvc #0" : "+r"(x0) :: "memory"); }
/* Power off / restart: what the page cache holds goes to disk first */
void shell_do_poweroff(int reboot) {
    extern void vnode_sync_all(void), ext2_set_clean(int);
    vnode_sync_all();
    ext2_set_clean(1);                               /* no check needed at the next start */
    psci(reboot ? 0x84000009ull : 0x84000008ull);
}

static void do_action(int a) {
    switch (a) {
    case A_ABOUT: win_open_about(); break;
    case A_SETTINGS: { int a = app_find("hyenaos-settings"); if (a >= 0) shell_launch(a); else { g_cc = 1; dmg_all(); } break; }
    case A_LOCK: lock_now(); break;
    case A_RESTART: win_open_alert(1); break;
    case A_SHUTDOWN: win_open_alert(0); break;
    case A_QUIT: case A_CLOSE: if (focus_id >= 0) win_close(focus_id); break;
    case A_NEWWIN: wm_open_terminal(); break;
    case A_TERMINAL: shell_launch(APP_TERMINAL); break;
    case A_MIN: if (focus_id >= 0) win_minimize(focus_id); break;
    case A_ZOOM: if (focus_id >= 0) win_zoom(focus_id, wins[focus_id].zoom ? ZOOM_NONE : ZOOM_FULL); break;
    case A_FULLSCREEN: if (focus_id >= 0) win_fullscreen(focus_id, !wins[focus_id].fullscreen); break;
    case A_TILE_L: if (focus_id >= 0) win_zoom(focus_id, ZOOM_LEFT); break;
    case A_TILE_R: if (focus_id >= 0) win_zoom(focus_id, ZOOM_RIGHT); break;
    case A_FRONT: for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wins[i].used && wins[i].state == WS_MIN) win_restore(i); break;
    case A_MISSION: g_mc = 1; g_mc_t0 = g_ticks; dmg_all(); break;
    case A_LAUNCHPAD: lp_open(); break;
    case A_SPOTLIGHT: spot_open(); break;
    case A_DARK: settings_set_dark(!T.dark); break;
    case A_WALLPAPER: set_wallpaper(!str_eq(g_wallpaper, "savanna-night.png")); break;
    case A_APP_OPEN: shell_launch(g_ctx_app); break;
    case A_APP_KEEP: app_pin(g_ctx_app, 1); dmg_all(); break;
    case A_APP_UNKEEP: app_pin(g_ctx_app, 0); dmg_all(); break;
    case A_APP_SHOW: for (int i = 0; i < nz; i++) if (wins[zorder[i]].app == g_ctx_app && !wins[zorder[i]].popup) win_restore(zorder[i]); break;
    case A_APP_QUIT:
        for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wins[i].used && wins[i].app == g_ctx_app && !wins[i].popup) win_close(i);
        break;
    case A_HELP: shell_notify(APP_ABOUT, "HyenaOS Help", "⌘Space Spotlight · F3 Mission Control · F4 Launchpad"); break;
    }
}

/* ── Shell entry points (called by wm.c with the WM lock held) ─────────── */
void shell_ui_init(void) {
    g_tmp = kmalloc((uint64_t)SW * SH * 4);
    g_lock_t0 = g_ticks;
}

void shell_focus_changed(void) { dmg_add(0, 0, SW, MENUBAR_H); }

void shell_ui_draw_under(gfx_surface_t *s) { (void)s; }

void shell_ui_draw(gfx_surface_t *s) {
    if (g_mc) draw_mc(s);
    if (!(g_locked && !g_unlocking)) {
        if (g_lp) draw_launchpad(s);
        if (!g_mc && !wm_fullscreen_focused()) {      /* full screen: no menu bar, no Dock */
            if (!(g_lp && !g_lp_closing)) draw_dock(s);
            draw_menubar(s);
        }
        if (g_dock_tip >= 0 && !g_lp && !g_mc && !g_drag_on) draw_dock_tooltip(s);
        draw_dock_drag(s);
        if (g_cc) draw_cc(s);
        if (g_spot) draw_spotlight(s);
        if (g_menu >= 0) draw_menu(s, k_menus[g_menu], g_mb_x[g_menu], MENUBAR_H + 2, g_menu_hover);
        if (g_ctx) draw_menu(s, g_ctx_menu, g_ctx_x, g_ctx_y, g_ctx_hover);
        if (g_sw) draw_switcher(s);
        draw_notifs(s);
    }
    if (g_locked) draw_lock(s);
}

/* Glass elements blur what is beneath them, so a damaged rect touching one
 * must grow to cover the whole element. */
static void grow(int *x, int *y, int *w, int *h, int ex, int ey, int ew, int eh) {
    if (*x >= ex + ew || ex >= *x + *w || *y >= ey + eh || ey >= *y + *h) return;
    int x1 = *x + *w > ex + ew ? *x + *w : ex + ew, y1 = *y + *h > ey + eh ? *y + *h : ey + eh;
    if (ex < *x) *x = ex;
    if (ey < *y) *y = ey;
    *w = x1 - *x; *h = y1 - *y;
}
void shell_ui_expand_damage(int *x, int *y, int *w, int *h) {
    if (g_locked && !g_unlocking) return;
    int bx, by, bw, bh;
    for (int pass = 0; pass < 2; pass++) {
        dock_box(&bx, &by, &bw, &bh); grow(x, y, w, h, bx, by, bw, bh);
        if (g_spot) { spot_rect(&bx, &by, &bw, &bh); grow(x, y, w, h, bx - 50, by - 30, bw + 100, bh + 80); }
        if (g_cc) { cc_rect(&bx, &by); grow(x, y, w, h, bx - 40, by, CC_W + 50, CC_H + 50); }
        if (g_menu >= 0) { menu_size(k_menus[g_menu], &bw, &bh); grow(x, y, w, h, g_mb_x[g_menu] - 30, MENUBAR_H, bw + 60, bh + 50); }
        if (g_ctx) { menu_size(g_ctx_menu, &bw, &bh); grow(x, y, w, h, g_ctx_x - 30, g_ctx_y - 10, bw + 60, bh + 50); }
        if (g_sw) { sw_rect(&bx, &by, &bw, &bh); grow(x, y, w, h, bx - 50, by - 30, bw + 100, bh + 80); }
        for (int i = 0; i < NOTIF_MAX; i++) if (g_notif[i].used) grow(x, y, w, h, SW - NOTIF_W - 50, MENUBAR_H, NOTIF_W + 50, NOTIF_MAX * (NOTIF_H + 10) + 60);
    }
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > SW) *w = SW - *x;
    if (*y + *h > SH) *h = SH - *y;
}

void shell_ui_tick(void) {
    int yy, mo, d, wd, h, mi; civil(wall_time(), &yy, &mo, &d, &wd, &h, &mi);
    if (mi != g_last_minute) { g_last_minute = mi; dmg_add(SW - 400, 0, 400, MENUBAR_H); if (g_locked) dmg_all(); }
    for (int i = 0; i < NOTIF_MAX; i++)
        if (g_notif[i].used) {
            uint64_t age = g_ticks - g_notif[i].t0;
            if (age < 24 || (age >= 500 && age < 530)) dmg_add(SW - NOTIF_W - 50, MENUBAR_H, NOTIF_W + 50, NOTIF_MAX * (NOTIF_H + 10) + 40);
            if (age >= 530) { g_notif[i].used = 0; dmg_add(SW - NOTIF_W - 50, MENUBAR_H, NOTIF_W + 50, NOTIF_MAX * (NOTIF_H + 10) + 40); }
        }
    apps_tick();
    settings_tick();
    for (int a = 0; a < g_napps; a++) if (g_bounce_t0[a]) { int bx, by, bw, bh; dock_box(&bx, &by, &bw, &bh); dmg_add(bx, by, bw, bh); break; }
    if (g_lp && g_ticks - g_lp_t0 <= 15) dmg_all();
    if (g_lp && g_lp_closing && g_ticks - g_lp_t0 > 15) { g_lp = 0; g_lp_closing = 0; dmg_all(); }
    if (g_mc && g_ticks - g_mc_t0 <= 17) dmg_all();
    if (g_unlocking) {
        dmg_all();
        if (g_ticks - g_lock_t0 > 23) {
            g_locked = 0; g_unlocking = 0; cursor_set_hidden(0);
            static int first_login = 1;
            if (first_login) {                                   /* session starts with a shell */
                first_login = 0; wm_open_terminal();
                extern void wm_start_services(void);
                wm_start_services();                             /* e.g. the Wayland bridge */
            }
        }
    }
    if (g_pw_shake && g_locked) dmg_add(SW / 2 - 200, SH - 200, 400, 120);
    if (g_spot && g_ticks % 50 == 0) { int x, y, w, h; spot_rect(&x, &y, &w, &h); dmg_add(x, y, w, SP_H); }
}

static void dock_click(int app) {
    for (int i = nz - 1; i >= 0; i--) {
        win_t *w = &wins[zorder[i]];
        if (w->app == app && w->state != WS_HIDDEN && !w->popup) { win_restore(zorder[i]); return; }
    }
    shell_launch(app);
}
/* Where a dragged icon would land: index among the Dock's app items. */
static int dock_gap_at(int x) {
    int save = g_drag_gap; g_drag_gap = -1;
    dock_layout();                                     /* items without the dragged one, no gap */
    int n = 0, at = 0;
    for (int i = 0; i < NDOCK && k_dock[i] != -1; i++, n++)
        if (x > g_ds[i].x + g_ds[i].size / 2) at = n + 1;
    g_drag_gap = save;
    return at;
}
static int dock_press_track(int x, int y, int btns, int prev) {
    int released = !(btns & 1) && (prev & 1);
    if (!g_drag_on && (btns & 1)) {
        int dx = x - g_press_x, dy = y - g_press_y;
        if (dx * dx + dy * dy > 36) {                  /* moved: a drag begins */
            g_drag_on = 1; g_drag_app = g_press_item; g_dock_tip = -1; g_dock_hx = -1;
        }
    }
    if (g_drag_on) {
        g_drag_x = x; g_drag_y = y;
        g_drag_gap = dock_gap_at(x);
        dmg_all();
    }
    if (!released) return 1;
    int app = g_press_item; g_press_item = -1;
    if (!g_drag_on) { dock_click(app); return 1; }
    /* drop */
    int removing = drag_removing(), gap = g_drag_gap;
    int items[MAXDOCK]; int n = apps_dock_list(items, MAXDOCK);
    int k = 0; for (int i = 0; i < n; i++) if (items[i] != app) items[k++] = items[i];
    n = k;
    g_drag_on = 0; g_drag_app = -1; g_drag_gap = -1;
    if (removing) { if (app != APP_LAUNCHPAD) app_pin(app, 0); }
    else {
        /* insert before the item now at `gap` if that one is pinned, else after the last pinned */
        int before = gap < n && app_pinned(items[gap]) ? items[gap] : -1;
        app_pin_at(app, before);
    }
    dmg_all();
    return 1;
}
int shell_ui_mouse(int x, int y, int btns, int prev) {
    int pressed = (btns & 1) && !(prev & 1), rpressed = (btns & 2) && !(prev & 2);
    g_ptr_x = x; g_ptr_y = y;
    if (g_locked) {
        if (pressed && !g_unlocking) {
            int av = 96, ay = SH - 320, fw = 220, fx = (SW - fw) / 2, fy = ay + av + 48;
            if (x >= fx + fw - 30 && x < fx + fw && y >= fy && y < fy + 34) unlock();
        }
        return 1;
    }
    /* open menu: hover/clicks are captured */
    if (g_menu >= 0 || g_ctx) {
        const mitem_t *m = g_ctx ? g_ctx_menu : k_menus[g_menu];
        int mx = g_ctx ? g_ctx_x : g_mb_x[g_menu], my = g_ctx ? g_ctx_y : MENUBAR_H + 2;
        int hv = menu_item_at(m, x, y, mx, my);
        int *hp = g_ctx ? &g_ctx_hover : &g_menu_hover;
        if (hv != *hp) { *hp = hv; int w, h; menu_size(m, &w, &h); dmg_add(mx - 10, my, w + 20, h + 10); }
        if (!g_ctx && y < MENUBAR_H) {          /* slide across the menu bar */
            for (int i = 0; i < NMENUS; i++)
                if (x >= g_mb_x[i] && x < g_mb_x[i] + g_mb_w[i] && i != g_menu) { dmg_all(); g_menu = i; g_menu_hover = -1; dmg_all(); }
            if (pressed) { for (int i = 0; i < NMENUS; i++) if (x >= g_mb_x[i] && x < g_mb_x[i] + g_mb_w[i]) { g_menu = -1; dmg_all(); } }
            return 1;
        }
        if (pressed || rpressed) {
            int a = hv >= 0 ? m[hv].action : -1;
            dmg_all(); g_menu = -1; g_ctx = 0;
            if (a > 0) do_action(a);
        }
        return 1;
    }
    if (g_mc) {
        int hv = mc_hit(x, y);
        if (hv != g_mc_hover) { g_mc_hover = hv; dmg_all(); }
        if (pressed) {
            int ids[WM_MAX_WINDOWS]; mc_list(ids);
            g_mc = 0; dmg_all();
            if (hv >= 0) win_focus(ids[hv]);
        }
        return 1;
    }
    if (g_lp) {
        int hv = lp_hit(x, y);
        int hl = hv >= 0 ? hv - g_lp_page * LP_PAGE : -1;
        if (hl != g_lp_hover) { g_lp_hover = hl; dmg_all(); }
        static int list[NLP]; int n = lp_list(list);
        if (rpressed && hv >= 0) {                        /* Open / Keep in Dock */
            app_ctx_build(list[hv]);
            g_ctx = 1; g_ctx_x = x; g_ctx_y = y; g_ctx_hover = -1;
            dmg_all();
            return 1;
        }
        if (pressed) {
            int pages = lp_pages(n), dx, dy, dw; lp_dots_rect(pages, &dx, &dy, &dw);
            if (pages > 1 && y >= dy - 8 && y < dy + 20 && x >= dx && x < dx + dw) { g_lp_page = (x - dx) / 20; dmg_all(); return 1; }
            lp_close();
            if (hv >= 0) shell_launch(list[hv]);
        }
        return 1;
    }
    if (g_spot && pressed) {
        int sx, sy, sw, sh; spot_rect(&sx, &sy, &sw, &sh);
        if (x < sx || x >= sx + sw || y < sy || y >= sy + sh) { spot_close(); return 1; }
        if (y >= sy + SP_H + 8) spot_activate((y - sy - SP_H - 8) / SP_ROW);
        return 1;
    }
    if (g_cc && pressed) {
        if (!cc_click(x, y)) { g_cc = 0; dmg_all(); if (y < MENUBAR_H && status_hit(x) == 1) return 1; }
        else { dmg_all(); return 1; }
    }
    if (wm_fullscreen_focused()) return 0;             /* the full-screen window gets the pointer */
    /* menu bar */
    if (y < MENUBAR_H) {
        if (g_dock_tip >= 0 || g_dock_hx >= 0) { g_dock_tip = -1; g_dock_hx = -1; dmg_add(0, SH - 260, SW, 260); }
        if (pressed) {
            int st = status_hit(x);
            if (st == 1) { g_cc = !g_cc; dmg_all(); return 1; }
            if (st == 2) { spot_open(); return 1; }
            for (int i = 0; i < NMENUS; i++)
                if (x >= g_mb_x[i] && x < g_mb_x[i] + g_mb_w[i]) { g_menu = i; g_menu_hover = -1; dmg_all(); return 1; }
        }
        return 1;
    }
    /* dock: a press on an icon being tracked (click or drag) */
    if (g_press_item >= 0) return dock_press_track(x, y, btns, prev);
    /* dock: magnification + tooltip + click */
    int bx, by, bw, bh; dock_box(&bx, &by, &bw, &bh);
    dock_layout();
    int in_dock = y >= SH - DOCK_BOTTOM - DOCK_H - 4 && x >= g_dock_x - 10 && x < g_dock_x + g_dock_w + 10;
    if (g_dock_hx >= 0 && y >= SH - DOCK_BOTTOM - DOCK_H - (DOCK_MAG - DOCK_ICON) - 6 && x >= g_dock_x && x < g_dock_x + g_dock_w) in_dock = 1;
    int nh = in_dock ? x : -1;
    int tip = in_dock ? dock_hit(x, y) : -1;
    if (nh != g_dock_hx || tip != g_dock_tip) { g_dock_hx = nh; g_dock_tip = tip; dmg_add(bx, by, bw, bh); }
    if (in_dock) {
        if (rpressed && tip >= 0) {
            app_ctx_build(k_dock[tip]);
            int w, h; menu_size(g_ctx_menu, &w, &h);
            g_ctx = 1; g_ctx_hover = -1; g_dock_tip = -1;
            g_ctx_x = g_ds[tip].x + g_ds[tip].size / 2 - w / 2; g_ctx_y = g_ds[tip].y - h - 10;
            if (g_ctx_x < 6) g_ctx_x = 6;
            if (g_ctx_x + w > SW - 6) g_ctx_x = SW - 6 - w;
            dmg_all();
            return 1;
        }
        if (pressed && tip >= 0 && k_dock[tip] != APP_TRASH) {           /* maybe a click, maybe a drag */
            g_press_item = k_dock[tip]; g_press_x = x; g_press_y = y;
            return 1;
        }
        if (pressed && tip >= 0) dock_click(k_dock[tip]);
    }
    if (g_press_item >= 0) return dock_press_track(x, y, btns, prev);
    if (in_dock) return 1;
    if (rpressed && win_top_at(x, y) < 0) {
        g_ctx = 1; g_ctx_x = x; g_ctx_y = y; g_ctx_hover = -1; g_ctx_menu = m_ctx;
        int w, h; menu_size(m_ctx, &w, &h);
        if (g_ctx_x + w > SW - 6) g_ctx_x = SW - 6 - w;
        if (g_ctx_y + h > SH - 6) g_ctx_y = SH - 6 - h;
        dmg_all();
        return 1;
    }
    if ((g_spot || g_sw) && pressed) { g_spot = 0; g_sw = 0; dmg_all(); }
    return 0;
}

int shell_ui_scroll(int d) {
    if (g_lp && !g_lp_closing) { static int acc; acc += d; if (acc >= 3 || acc <= -3) { lp_turn(acc > 0 ? -1 : 1); acc = 0; } return 1; }
    return g_locked || g_lp || g_mc;
}

/* True while an overlay (lock screen, switcher, menus, Spotlight, Launchpad,
 * Mission Control) takes the keyboard instead of the focused window. */
int shell_ui_captures_keys(void) {
    return g_locked || g_sw || g_menu >= 0 || g_ctx || g_mc || g_spot || g_lp;
}

int shell_ui_key(int c) {
    c &= 0xFF;
    if (g_locked) {
        if (g_unlocking) return 1;
        if (c == '\n' || c == '\r') unlock();
        else if (c == '\b' || c == 0x7F) { if (g_pwlen) g_pwlen--; }
        else if (c >= 32 && c < 127 && g_pwlen < 31) g_pw[g_pwlen++] = (char)c;
        dmg_add(SW / 2 - 200, SH - 200, 400, 120);
        return 1;
    }
    if (c == KEY_SWITCHER) {
        if (!g_sw) { sw_build(); if (g_sw_n < 1) return 1; g_sw = 1; g_sw_sel = g_sw_n > 1 ? 1 : 0; }
        else g_sw_sel = (g_sw_sel + 1) % g_sw_n;
        dmg_all(); return 1;
    }
    if (c == KEY_SW_COMMIT) {
        if (g_sw) {
            int app = g_sw_apps[g_sw_sel]; g_sw = 0; dmg_all();
            for (int i = nz - 1; i >= 0; i--) if (wins[zorder[i]].app == app && wins[zorder[i]].state != WS_HIDDEN) { win_restore(zorder[i]); break; }
        }
        return 1;
    }
    if (g_sw) { if (c == KEY_ESC) { g_sw = 0; dmg_all(); } return 1; }
    if (c == KEY_SPOTLIGHT) { if (g_spot) spot_close(); else spot_open(); return 1; }
    if (c == KEY_LAUNCHPAD || c == KEY_SUPER) { if (g_lp) lp_close(); else lp_open(); return 1; }
    if (c == KEY_MISSION) { g_mc = !g_mc; g_mc_t0 = g_ticks; g_mc_hover = -1; dmg_all(); return 1; }
    if (c == KEY_SETTINGS) { g_cc = !g_cc; dmg_all(); return 1; }
    if (g_menu >= 0 || g_ctx) { if (c == KEY_ESC) { g_menu = -1; g_ctx = 0; dmg_all(); } return 1; }
    if (g_mc) { if (c == KEY_ESC || c == '\n') { g_mc = 0; dmg_all(); } return 1; }
    if (g_cc && c == KEY_ESC) { g_cc = 0; dmg_all(); return 1; }
    if (g_spot) {
        if (c == KEY_ESC) spot_close();
        else if (c == '\n') spot_activate(g_spot_sel);
        else if (c == KEY_DOWN) { if (g_spot_sel + 1 < g_nsres) g_spot_sel++; }
        else if (c == KEY_UP) { if (g_spot_sel > 0) g_spot_sel--; }
        else if (c == '\b' || c == 0x7F) { if (g_spot_n) { g_spot_q[--g_spot_n] = 0; g_spot_sel = 0; spot_update(); } }
        else if (c >= 32 && c < 127 && g_spot_n < 60) { g_spot_q[g_spot_n++] = (char)c; g_spot_q[g_spot_n] = 0; g_spot_sel = 0; spot_update(); }
        dmg_all();
        return 1;
    }
    if (g_lp) {
        if (c == KEY_ESC) lp_close();
        else if (c == '\n') { static int list[NLP]; int n = lp_list(list); if (n) { lp_close(); shell_launch(list[g_lp_page * LP_PAGE < n ? g_lp_page * LP_PAGE : 0]); } }
        else if (c == KEY_LEFT) lp_turn(-1);
        else if (c == KEY_RIGHT) lp_turn(1);
        else if (c == '\b' || c == 0x7F) { if (g_lp_n) g_lp_q[--g_lp_n] = 0; g_lp_page = 0; }
        else if (c >= 32 && c < 127 && g_lp_n < 30) { g_lp_q[g_lp_n++] = (char)c; g_lp_q[g_lp_n] = 0; g_lp_page = 0; }
        dmg_all();
        return 1;
    }
    return 0;
}
