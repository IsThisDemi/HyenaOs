/* wm.c — HyenaOS window server core: windows, damage tracking, compositor,
 * input routing, display-server clients and the public API (include/wm.h).
 *
 * Every window owns a surface holding its title bar and content.  The
 * compositor repaints only damaged regions: wallpaper → windows (soft shadow +
 * rounded, anti-aliased frame) → desktop shell layers (wm_shell.c).  The final
 * frame is handed to fb_present(), which overlays the cursor and uploads only
 * the changed rectangle to virtio-gpu. */
#include "wm_internal.h"
#include "../arch/arm64/proc.h"

extern void cursor_set_image(const uint32_t *img, int w, int h, int hx, int hy, int hidden);
static int g_cursor_win = -1;                 /* window whose cursor image is active */
static void cursor_select(int id);

extern uint32_t fb_width(void), fb_height(void);
extern void fb_mark_dirty(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern int  fb_present(void);
extern uint32_t *fb_backbuffer(void);
extern void *pmm_alloc_frames(uint32_t n);
extern void  pmm_free_frames(void *p, uint32_t n);
extern void  kb_putchar(char c);
extern int   input_pop(int *type, int *a, int *b, int *c);
extern void  task_sleep_ticks(uint64_t n);
extern void  task_yield(void);
extern int   task_current(void);
extern int   task_create_named(void (*entry)(void), const char *name);
extern void  cursor_refresh(void);
extern int   shell_spawn_path(const char *path);
extern void  assets_load_icons(void);
extern int   assets_load_wallpaper(const char *name);
extern int   input_modifiers(void);

win_t    wins[WM_MAX_WINDOWS];
int      zorder[WM_MAX_WINDOWS], nz;
int      focus_id = -1, shell_win = -1;
gfx_surface_t SCR;
int      SW, SH;
uint32_t *g_wall, *g_wall_blur;
theme_t  T;
static int g_ready;

/* ── Theme ─────────────────────────────────────────────────────────────── */
void theme_set(int dark) {
    T.dark = dark;
    if (dark) {
        T.win_bg = RGB(0x1f, 0x1f, 0x22); T.title_bg = RGB(0x2b, 0x2b, 0x2f); T.title_bg_off = RGB(0x24, 0x24, 0x27);
        T.title_fg = RGB(0xe8, 0xe8, 0xec); T.title_fg_off = RGB(0x8a, 0x8a, 0x92); T.frame_hi = RGB(0xff, 0xff, 0xff);
        T.text = RGB(0xf2, 0xf2, 0xf5); T.text_dim = RGB(0xa0, 0xa0, 0xaa); T.text_off = RGB(0x66, 0x66, 0x70);
        T.separator = RGB(0x48, 0x48, 0x50);
        T.glass_tint = RGB(0x26, 0x26, 0x2c); T.glass_a = 170;
        T.bar_tint = RGB(0x10, 0x10, 0x16); T.bar_a = 110;
        T.dock_tint = RGB(0x30, 0x30, 0x38); T.dock_a = 120;
        T.term_bg = RGB(0x1c, 0x1c, 0x20); T.term_fg = RGB(0xe6, 0xe6, 0xea);
    } else {
        T.win_bg = RGB(0xfb, 0xfb, 0xfc); T.title_bg = RGB(0xec, 0xec, 0xee); T.title_bg_off = RGB(0xf4, 0xf4, 0xf6);
        T.title_fg = RGB(0x26, 0x26, 0x2a); T.title_fg_off = RGB(0xa4, 0xa4, 0xaa); T.frame_hi = RGB(0x00, 0x00, 0x00);
        T.text = RGB(0x1d, 0x1d, 0x1f); T.text_dim = RGB(0x6e, 0x6e, 0x73); T.text_off = RGB(0xb0, 0xb0, 0xb6);
        T.separator = RGB(0xd2, 0xd2, 0xd7);
        T.glass_tint = RGB(0xf6, 0xf6, 0xf8); T.glass_a = 185;
        T.bar_tint = RGB(0xf4, 0xf4, 0xf6); T.bar_a = 120;
        T.dock_tint = RGB(0xf2, 0xf2, 0xf6); T.dock_a = 120;
        T.term_bg = RGB(0x1c, 0x1c, 0x20); T.term_fg = RGB(0xe6, 0xe6, 0xea);
    }
    T.accent = settings_accent(); T.sel_text = 0xFFFFFF;   /* the user's accent colour */
    extern void builtin_rerender(void);
    builtin_rerender();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i].used) { wins[i].chrome_dirty = 1; if (wins[i].term) term_render_all(wins[i].term, &wins[i]); }
    dmg_all();
}

/* ── Lock ──────────────────────────────────────────────────────────────── */
static volatile int g_lock_owner = -1;
static int g_lock_depth;
void wm_lock(void) {
    int me = task_current();
    for (;;) {
        uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
        if (g_lock_owner == me) { g_lock_depth++; __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory"); return; }
        if (g_lock_owner < 0) { g_lock_owner = me; g_lock_depth = 1; __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory"); return; }
        __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
        task_yield();
    }
}
void wm_unlock(void) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    if (--g_lock_depth <= 0) { g_lock_depth = 0; g_lock_owner = -1; }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
}
int wm_lock_drop(int task) {                      /* see fs_lock_drop (vfs2.c) */
    if (g_lock_owner != task) return 0;
    g_lock_owner = -1; g_lock_depth = 0;
    return 1;
}

/* ── Damage ────────────────────────────────────────────────────────────── */
#define DMG_MAX 24
typedef struct { int x, y, w, h; } rect_t;
static rect_t g_dmg[DMG_MAX];
static int g_ndmg;

static int rect_overlap(const rect_t *a, const rect_t *b, int slack) {
    return a->x - slack < b->x + b->w && b->x - slack < a->x + a->w &&
           a->y - slack < b->y + b->h && b->y - slack < a->y + a->h;
}
static void rect_union(rect_t *a, const rect_t *b) {
    int x0 = a->x < b->x ? a->x : b->x, y0 = a->y < b->y ? a->y : b->y;
    int x1 = a->x + a->w > b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h > b->y + b->h ? a->y + a->h : b->y + b->h;
    a->x = x0; a->y = y0; a->w = x1 - x0; a->h = y1 - y0;
}
void dmg_add(int x, int y, int w, int h) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > SW) w = SW - x;
    if (y + h > SH) h = SH - y;
    if (w <= 0 || h <= 0) return;
    rect_t r = { x, y, w, h };
    for (int i = 0; i < g_ndmg; i++)
        if (rect_overlap(&g_dmg[i], &r, 16)) {
            rect_union(&g_dmg[i], &r);
            /* the grown rect may now touch others: merge them too */
            for (int j = 0; j < g_ndmg; j++)
                if (j != i && rect_overlap(&g_dmg[i], &g_dmg[j], 16)) {
                    rect_union(&g_dmg[i], &g_dmg[j]);
                    g_dmg[j] = g_dmg[--g_ndmg]; j = -1;
                    if (i >= g_ndmg) i = g_ndmg - 1;
                }
            return;
        }
    if (g_ndmg < DMG_MAX) { g_dmg[g_ndmg++] = r; return; }
    rect_union(&g_dmg[0], &r);
}
void dmg_all(void) { g_ndmg = 0; dmg_add(0, 0, SW, SH); }

/* ── Windows ───────────────────────────────────────────────────────────── */
float anim_progress(const win_t *w) {
    if (!w->anim || w->anim_dur <= 0) return 1.f;
    float t = (float)(g_ticks - w->anim_t0) / (float)w->anim_dur;
    return t > 1.f ? 1.f : t;
}
void win_anim(win_t *w, int kind, int dur) { w->anim = kind; w->anim_t0 = g_ticks; w->anim_dur = dur; win_damage(w); }

/* Window bounds including the shadow, for damage. */
static void win_bounds(const win_t *w, rect_t *r) {
    r->x = w->x - 48; r->y = w->y - 40; r->w = w->w + 96; r->h = w->h + 104;
}
void win_damage(win_t *w) {
    rect_t r; win_bounds(w, &r);
    if (w->anim == ANIM_MIN || w->anim == ANIM_RESTORE) dmg_add(0, 0, SW, SH);
    else dmg_add(r.x, r.y, r.w, r.h);
}

int win_resize_surface(win_t *w, int nw, int nh) {
    uint32_t *ns = kmalloc((uint64_t)nw * nh * 4);
    if (!ns) return 0;
    for (int i = 0; i < nw * nh; i++) ns[i] = T.win_bg;
    if (w->surf) kfree(w->surf);
    w->surf = ns; w->sw = nw; w->sh = nh;
    w->chrome_dirty = 1;
    return 1;
}

static int title_font(void) { return FONT_UI13S; }

/* Renders the title bar (background, traffic lights, title) into the surface. */
void win_render_chrome(win_t *w) {
    if (!w->surf) return;
    if (!w->top) { w->chrome_dirty = 0; return; }          /* frameless: the client draws it */
    gfx_surface_t s; gfx_surface(&s, w->surf, w->sw, w->sh, w->sw);
    int focused = (w - wins) == focus_id;
    uint32_t bg = focused ? T.title_bg : T.title_bg_off;
    if (w->kind == WK_TERM) bg = focused ? RGB(0x2a, 0x2a, 0x2f) : RGB(0x23, 0x23, 0x27);
    if (w->kind == WK_ABOUT || w->kind == WK_ALERT || w->kind == WK_INSTALLER) bg = T.win_bg;
    gfx_fill(&s, 0, 0, w->sw, TITLE_H, bg);
    if (w->kind == WK_TERM || w->kind == WK_CLIENT)
        gfx_fill(&s, 0, TITLE_H - 1, w->sw, 1, T.dark || w->kind == WK_TERM ? RGB(0x12, 0x12, 0x14) : RGB(0xd0, 0xd0, 0xd4));
    /* traffic lights */
    static const uint32_t tl[3] = { RGB(0xff, 0x5f, 0x57), RGB(0xfe, 0xbc, 0x2e), RGB(0x28, 0xc8, 0x40) };
    static const uint32_t tl_rim[3] = { RGB(0xe0, 0x44, 0x3e), RGB(0xdf, 0xa0, 0x23), RGB(0x1d, 0xad, 0x2b) };
    int nbtn = (w->kind == WK_ALERT) ? 0 : 3;
    for (int i = 0; i < nbtn; i++) {
        float cx = TL_X0 + i * TL_STEP + .0f, cy = TITLE_H / 2.f;
        uint32_t c = focused || w->tl_hover ? tl[i] : (T.dark || w->kind == WK_TERM ? RGB(0x4a, 0x4a, 0x50) : RGB(0xd0, 0xd0, 0xd4));
        if (w->kind == WK_ABOUT && i > 0) c = T.dark ? RGB(0x4a, 0x4a, 0x50) : RGB(0xd8, 0xd8, 0xdc);
        gfx_circle(&s, cx, cy, TL_D / 2.f, c, 255);
        if (focused || w->tl_hover) gfx_ring(&s, cx, cy, TL_D / 2.f - .5f, 1.f, tl_rim[i], 120);
        if (w->tl_hover) {
            uint32_t g = RGB(0x4d, 0x10, 0x0a);
            if (i == 1) g = RGB(0x7a, 0x45, 0x00);
            if (i == 2) g = RGB(0x0a, 0x4b, 0x12);
            if (i == 0) { gfx_line(&s, cx - 3, cy - 3, cx + 3, cy + 3, 1.4f, g, 230); gfx_line(&s, cx - 3, cy + 3, cx + 3, cy - 3, 1.4f, g, 230); }
            if (i == 1) gfx_line(&s, cx - 3.5f, cy, cx + 3.5f, cy, 1.5f, g, 230);
            if (i == 2) { gfx_line(&s, cx - 3.5f, cy, cx + 3.5f, cy, 1.4f, g, 230); gfx_line(&s, cx, cy - 3.5f, cx, cy + 3.5f, 1.4f, g, 230); }
        }
    }
    if (w->kind != WK_ABOUT && w->kind != WK_ALERT && w->kind != WK_INSTALLER) {
        int f = title_font();
        uint32_t tc = focused ? (w->kind == WK_TERM ? RGB(0xe6, 0xe6, 0xea) : T.title_fg)
                              : (w->kind == WK_TERM ? RGB(0x80, 0x80, 0x88) : T.title_fg_off);
        /* Centred like macOS; when that would run into the traffic lights the
         * title moves right of them, and only what still does not fit is cut. */
        int left = TL_X0 + 2 * TL_STEP + 20, right = 12;
        int maxw = w->sw - left - right;
        int tw = gfx_text_w(f, w->title);
        int x = (w->sw - tw) / 2;
        if (x < left) x = left;
        if (maxw > 0)
            gfx_text_fit(&s, f, x, (TITLE_H - gfx_font_h(f)) / 2, w->title, maxw, tc, 255);
    }
    w->chrome_dirty = 0;
}

int win_alloc(int kind, int app, const char *title, int x, int y, int w, int h) {
    int id = -1;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (!wins[i].used) { id = i; break; }
    if (id < 0) return -1;
    win_t *win = &wins[id];
    mem_zero(win, sizeof *win);
    win->used = 1; win->kind = kind; win->app = app; win->state = WS_OPEN;
    if (w > SW) w = SW;
    if (h > SH + TITLE_H) h = SH + TITLE_H;            /* a display-sized client plus its frame */
    if (kind != WK_CLIENT) {                           /* the window server's own: fit small screens */
        int maxw = SW - 40, maxh = SH - MENUBAR_H - DOCK_H - 24;
        if (w > maxw) w = maxw;
        if (h > maxh) h = maxh;
        if (h < MIN_H) h = MIN_H;
    }
    if (x + w > SW) x = SW - w;                        /* placed for 1920×1080: keep it on screen */
    if (x < 0) x = 0;
    if (y + TITLE_H > SH) y = SH - TITLE_H - 8;
    if (y < MENUBAR_H) y = MENUBAR_H;
    win->x = x; win->y = y; win->w = w; win->h = h; win->top = TITLE_H; win->parent = -1;
    str_copy(win->title, title ? title : "", sizeof win->title);
    if (!win_resize_surface(win, w, h)) { win->used = 0; return -1; }
    zorder[nz++] = id;
    return id;
}

void win_free(int id) {
    win_t *w = &wins[id];
    if (!w->used) return;
    win_damage(w);
    for (int i = 0; i < nz; i++) if (zorder[i] == id) { for (int j = i; j < nz - 1; j++) zorder[j] = zorder[j + 1]; nz--; break; }
    if (w->surf) kfree(w->surf);
    if (w->cli_buf) pmm_free_frames(w->cli_buf, (uint32_t)w->cli_frames);
    if (w->cursor) { if (g_cursor_win == id) { cursor_set_image(0, 0, 0, 0, 0, 0); g_cursor_win = -1; } kfree(w->cursor); w->cursor = 0; }
    w->used = 0;
    if (focus_id == id) {
        focus_id = -1;
        for (int i = nz - 1; i >= 0; i--) if (wins[zorder[i]].state == WS_OPEN) { win_focus(zorder[i]); break; }
        shell_focus_changed();
    }
}

void win_raise(int id) {
    int pos = -1;
    for (int i = 0; i < nz; i++) if (zorder[i] == id) pos = i;
    if (pos < 0 || pos == nz - 1) return;
    for (int i = pos; i < nz - 1; i++) zorder[i] = zorder[i + 1];
    zorder[nz - 1] = id;
    win_damage(&wins[id]);
}

void win_focus(int id) {
    if (id >= 0 && wins[id].popup) { win_raise(id); return; }   /* menus never take focus */
    if (id == focus_id) { if (id >= 0) win_raise(id); return; }
    int old = focus_id;
    focus_id = id;
    if (old >= 0 && wins[old].used) {
        wins[old].chrome_dirty = 1; win_damage(&wins[old]);
        if (wins[old].kind == WK_CLIENT) client_push(&wins[old], 6 /*FOCUS*/, 0, 0, 0, 0);
        if (wins[old].term) term_blink(wins[old].term, &wins[old], 0);
    }
    if (id >= 0) {
        win_raise(id);
        wins[id].chrome_dirty = 1; win_damage(&wins[id]);
        if (wins[id].kind == WK_CLIENT) client_push(&wins[id], 6, 0, 0, 0, 1);
    }
    shell_focus_changed();
}

int win_top_at(int x, int y) {
    for (int i = nz - 1; i >= 0; i--) {
        win_t *w = &wins[zorder[i]];
        if (w->state != WS_OPEN || w->anim == ANIM_CLOSE) continue;
        if (x >= w->x - RESIZE_GRAB && x < w->x + w->w + RESIZE_GRAB &&
            y >= w->y - RESIZE_GRAB && y < w->y + w->h + RESIZE_GRAB) return zorder[i];
    }
    return -1;
}

static void focus_next_visible(void) {
    for (int i = nz - 1; i >= 0; i--)
        if (wins[zorder[i]].state == WS_OPEN && wins[zorder[i]].anim != ANIM_CLOSE) { win_focus(zorder[i]); return; }
    win_focus(-1);
}

void win_close(int id) {
    win_t *w = &wins[id];
    if (!w->used) return;
    if (w->kind == WK_CLIENT) {           /* ask the process to quit; it destroys the window */
        client_push(w, 4 /*CLOSE*/, 0, 0, 0, 0);
        w->close_requested = 1;
        win_anim(w, ANIM_CLOSE, 16);
        return;
    }
    if (w->kind == WK_TERM && w->tty) {    /* hang up: the shell and its jobs exit */
        extern void tty_detach(struct tty *);
        tty_detach(w->tty);
        if (w->term_pid) {
            proc_t *sh = proc_by_pid(w->term_pid);
            if (sh) proc_signal_group(sh->pgid, 1 /* SIGHUP */);
            proc_kill(w->term_pid, 9);
        }
        w->term_pid = 0;
        win_anim(w, ANIM_CLOSE, 16);
        return;
    }
    if (w->kind == WK_TERM) {              /* the kernel console keeps running: hide it */
        win_anim(w, ANIM_CLOSE, 16);
        return;
    }
    win_anim(w, ANIM_CLOSE, 16);
}

void win_minimize(int id) {
    win_t *w = &wins[id];
    if (!w->used || w->state != WS_OPEN) return;
    win_anim(w, ANIM_MIN, 26);
}
void win_restore(int id) {
    win_t *w = &wins[id];
    if (!w->used) return;
    if (w->state == WS_MIN || w->state == WS_HIDDEN) {
        int was_min = (w->state == WS_MIN);
        w->state = WS_OPEN;
        win_anim(w, was_min ? ANIM_RESTORE : ANIM_OPEN, was_min ? 24 : 18);
    }
    win_focus(id);
}

static void work_area(int *x, int *y, int *w, int *h) {
    *x = 0; *y = MENUBAR_H; *w = SW; *h = SH - MENUBAR_H - DOCK_H - DOCK_BOTTOM - 4;
}

static void win_set_rect(win_t *w, int x, int y, int nw, int nh) {
    win_damage(w);
    if (nw != w->w || nh != w->h) {
        if (w->kind == WK_CLIENT) {
            /* v1 clients have a fixed size; v2 clients are asked to redraw at
             * the new size and answer with WM_RESIZE */
            if (w->cli_resizable && nw >= 64 && nh > w->top + 32)
                client_push(w, 7 /*RESIZE*/, 0, nw, nh - w->top, w->zoom == ZOOM_FULL);
            nw = w->w; nh = w->h;
        }
        else if (win_resize_surface(w, nw, nh)) {
            w->w = nw; w->h = nh;
            if (w->term) {
                term_resize(w->term, w); term_render_all(w->term, w);
                extern void tty_set_size(struct tty *, int, int);
                if (w->tty) tty_set_size(w->tty, term_cols(w->term), term_rows(w->term));
            }
        }
    }
    w->x = x; w->y = y;
    if (w->y < MENUBAR_H) w->y = MENUBAR_H;
    win_damage(w);
}

void win_zoom(int id, int mode) {
    win_t *w = &wins[id];
    if (!w->used || w->kind == WK_ALERT) return;
    int ax, ay, aw, ah; work_area(&ax, &ay, &aw, &ah);
    if (mode == ZOOM_NONE || (w->zoom == mode && mode == ZOOM_FULL)) {
        if (w->zoom) { w->zoom = ZOOM_NONE; win_set_rect(w, w->rx, w->ry, w->rw, w->rh); }
        return;
    }
    if (!w->zoom) { w->rx = w->x; w->ry = w->y; w->rw = w->w; w->rh = w->h; }
    w->zoom = mode;
    if (mode == ZOOM_FULL)  win_set_rect(w, ax + 6, ay + 6, aw - 12, ah - 8);
    if (mode == ZOOM_LEFT)  win_set_rect(w, ax + 6, ay + 6, aw / 2 - 9, ah - 8);
    if (mode == ZOOM_RIGHT) win_set_rect(w, ax + aw / 2 + 3, ay + 6, aw / 2 - 9, ah - 8);
}

/* ── Display-server clients ────────────────────────────────────────────── */
void client_push(win_t *w, int type, int code, int x, int y, int value) {
    if (w->kind != WK_CLIENT) return;
    uint8_t *e;
    int last = (w->ev_head + 63) % 64;
    if ((type == 7 || type == 1) && w->ev_head != w->ev_tail && *(uint16_t *)&w->ev[last * 16] == type) {
        e = &w->ev[last * 16];                    /* coalesce resize / motion with the queued one */
    } else {
        int nh = (w->ev_head + 1) % 64;
        if (nh == w->ev_tail) return;             /* queue full: drop */
        e = &w->ev[w->ev_head * 16];
        w->ev_head = nh;
    }
    *(uint16_t *)(e + 0) = (uint16_t)type; *(uint16_t *)(e + 2) = (uint16_t)code;
    *(int32_t *)(e + 4) = x; *(int32_t *)(e + 8) = y; *(int32_t *)(e + 12) = value;
    extern void task_wake_events(void);
    task_wake_events();                           /* poll/epoll on /dev/wm */
}

static int client_valid(int id) {
    return id >= 0 && id < WM_MAX_WINDOWS && wins[id].used && wins[id].kind == WK_CLIENT;
}

int wm_client_create_ex(uint32_t bw, uint32_t bh, const char *title, uint32_t flags) {
    if (!g_ready || bw < 16 || bh < 16 || bw > (uint32_t)SW || bh > (uint32_t)SH) return -1;
    /* WMF_FULLSCREEN (8): the client asked for full screen before its window
     * existed (games do), so it opens that way */
    int full = (flags & 8) && !(flags & 2);
    wm_lock();
    uint32_t nf = (bw * bh * 4u + 4095u) / 4096u;
    uint32_t *buf = pmm_alloc_frames(nf);
    int id = -1;
    int popup = (flags & 2) != 0, top = (flags & 1) || full ? 0 : TITLE_H;
    if (buf) {
        mem_zero(buf, (uint64_t)nf * 4096u);
        int w = (int)bw, h = (int)bh + top;
        int x = (SW - w) / 2 + nz * 26 - 60, y = MENUBAR_H + (SH - MENUBAR_H - DOCK_H - h) / 2 + nz * 22 - 40;
        if (x < 8) x = 8;
        if (y < MENUBAR_H + 8) y = MENUBAR_H + 8;
        id = win_alloc(WK_CLIENT, APP_ABOUT, title ? title : "App", x, y, w, h);   /* app: wm_client_set_app */
        if (id >= 0) {
            win_t *win = &wins[id];
            win->top = top; win->popup = popup;
            win->cli_buf = buf; win->cli_phys = (uint64_t)(uintptr_t)buf - 0xFFFFFF8000000000ull;  /* V2P */
            win->cli_w = (int)bw; win->cli_h = (int)bh; win->cli_frames = (int)nf;
            win->owner = task_current();
            if (full) {                                   /* restore to a framed 2/3-size window */
                win->fullscreen = 1; win->x = 0; win->y = 0;
                win->ftop = (flags & 1) ? 0 : TITLE_H;
                win->fw = SW * 2 / 3; win->fh = SH * 2 / 3 + win->ftop;
                win->fx = (SW - win->fw) / 2; win->fy = MENUBAR_H + (SH - MENUBAR_H - win->fh) / 2;
            }
            if (popup) win_raise(id);                 /* menus: shown at once, never focused */
            else { win_focus(id); win_anim(win, ANIM_OPEN, 18); }
        } else pmm_free_frames(buf, nf);
    }
    wm_unlock();
    return id;
}
int wm_client_create(uint32_t bw, uint32_t bh, const char *title) { return wm_client_create_ex(bw, bh, title, 0); }
int wm_client_pending(int id) { return client_valid(id) && wins[id].ev_head != wins[id].ev_tail; }

/* Which application a client window belongs to (apps.c): called when it is
 * created (with the creating process) and when hyena-wl learns the Wayland
 * app_id / X11 WM_CLASS and pid of the program behind it. */
void wm_client_set_app(int id, int pid, const char *appid) {
    wm_lock();
    if (client_valid(id)) {
        win_t *w = &wins[id];
        int a = app_for_client(pid, appid, w->title);
        if (a != w->app) {
            w->app = a;
            dmg_add(0, SH - 260, SW, 260);             /* the Dock may gain an icon */
            if (id == focus_id) shell_focus_changed();
        }
    }
    wm_unlock();
}
void wm_client_set_title(int id, const char *title) {
    wm_lock();
    if (client_valid(id)) {
        win_t *w = &wins[id];
        str_copy(w->title, title, sizeof w->title);
        w->chrome_dirty = 1; win_damage(w);
        extern void shell_focus_changed(void);
        if (id == focus_id) shell_focus_changed();   /* the menu bar may show the app name */
    }
    wm_unlock();
}

/* Protocol v2: the client draws at bw×bh from now on.  Returns 1 when the
 * buffer moved (the caller's old mapping was removed: mmap again), 0 when it
 * was resized in place, -1 on error. */
int wm_client_resize(int id, uint32_t bw, uint32_t bh) {
    if (bw < 16 || bh < 16 || bw > (uint32_t)SW || bh > (uint32_t)SH) return -1;   /* full screen: the whole display */
    extern void proc_unmap_phys(uint64_t);
    wm_lock();
    int rc = -1;
    if (client_valid(id)) {
        win_t *w = &wins[id];
        uint32_t nf = (bw * bh * 4u + 4095u) / 4096u;
        rc = 0;
        if ((int)nf > w->cli_frames) {
            uint32_t *nb = pmm_alloc_frames(nf);
            if (!nb) { wm_unlock(); return -1; }
            mem_zero(nb, (uint64_t)nf * 4096u);
            proc_unmap_phys(w->cli_phys);                    /* the caller's old view */
            pmm_free_frames(w->cli_buf, (uint32_t)w->cli_frames);
            w->cli_buf = nb; w->cli_phys = (uint64_t)(uintptr_t)nb - 0xFFFFFF8000000000ull;
            w->cli_frames = (int)nf;
            rc = 1;
        }
        w->cli_resizable = 1;
        if ((int)bw != w->cli_w || (int)bh != w->cli_h) {
            win_damage(w);
            if (win_resize_surface(w, (int)bw, (int)bh + w->top)) { w->w = (int)bw; w->h = (int)bh + w->top; }
            w->cli_w = (int)bw; w->cli_h = (int)bh;
            win_damage(w);
        }
    }
    wm_unlock();
    return rc;
}


uint64_t wm_client_phys(int id)    { return client_valid(id) ? wins[id].cli_phys : 0; }
uint32_t wm_client_bufsize(int id) { return client_valid(id) ? (uint32_t)wins[id].cli_frames * 4096u : 0; }

void wm_client_present(int id) {
    wm_lock();
    if (client_valid(id)) {
        win_t *w = &wins[id];
        for (int y = 0; y < w->cli_h && y + w->top < w->sh; y++)
            mem_copy(&w->surf[(y + w->top) * w->sw], &w->cli_buf[y * w->cli_w], (uint64_t)w->cli_w * 4);
        if (w->state == WS_OPEN) dmg_add(w->x, w->y + w->top, w->w, w->h - w->top);
    }
    wm_unlock();
}

/* Drains up to `max_events` 16-byte events into `out`; returns the count. */
int wm_client_read_events(int id, uint8_t *out, int max_events) {
    int n = 0;
    wm_lock();
    if (client_valid(id)) {
        win_t *w = &wins[id];
        while (w->ev_tail != w->ev_head && n < max_events) {
            mem_copy(out + n * 16, &w->ev[w->ev_tail * 16], 16);
            n++; w->ev_tail = (w->ev_tail + 1) % 64;
        }
    }
    wm_unlock();
    return n;
}

void wm_client_destroy(int id) {
    wm_lock();
    if (client_valid(id)) {
        win_t *w = &wins[id];
        if (w->anim == ANIM_CLOSE) { w->close_requested = 2; }   /* finish the animation first */
        else win_free(id);
    }
    wm_unlock();
}

/* Session services started at login: the Wayland compositor bridge, so that
 * Linux GUI programs started from the Terminal find a display.  Missing
 * binaries are simply skipped. */
/* The session runs as the desktop user, not as root (kernel/arch/arm64/cred.c). */
struct cred;
extern void cred_session(struct cred *);
extern int  proc_spawn_as(const char *, char *const[], char *const[], struct tty *, const char *, const struct cred *, int *);
static uint32_t g_session_cred[24];                /* storage for a cred_t (opaque here) */
static const struct cred *session_cred(void) {
    static int init;
    if (!init) { cred_session((struct cred *)g_session_cred); init = 1; }
    return (const struct cred *)g_session_cred;
}
/* /run/user/1000: the user's runtime directory (Wayland socket), private. */
static void make_runtime_dir(void) {
    extern int vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
    extern int vfs2_mkdir(const char *, uint32_t, uint32_t);
    extern int vfs2_chmod(const char *, uint16_t);
    extern int vfs2_chown(const char *, uint16_t, uint16_t);
    uint16_t m;
    if (!vfs2_stat_full("/run", &m, 0, 0, 0)) { vfs2_mkdir("/run", 0, 0); vfs2_chmod("/run", 040755); }
    if (!vfs2_stat_full("/run/user", &m, 0, 0, 0)) { vfs2_mkdir("/run/user", 0, 0); vfs2_chmod("/run/user", 040755); }
    if (!vfs2_stat_full("/run/user/1000", &m, 0, 0, 0)) vfs2_mkdir("/run/user/1000", 0, 0);
    vfs2_chmod("/run/user/1000", 040700);
    vfs2_chown("/run/user/1000", 1000, 1000);
}
static int g_wl_pid;                               /* the Wayland bridge, kept running */
void wm_start_services(void) {
    extern int vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
    uint16_t m;
    make_runtime_dir();
    /* A machine id (D-Bus, and programs that key settings on it) */
    if (!vfs2_stat_full("/etc/machine-id", &m, 0, 0, 0)) {
        extern int vfs2_write(const char *, const uint8_t *, uint32_t, uint32_t, uint32_t);
        extern int vfs2_chmod(const char *, uint16_t);
        uint64_t x; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(x)); x ^= 0x9E3779B97F4A7C15ull;
        char id[33];
        for (int i = 0; i < 32; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; id[i] = "0123456789abcdef"[x & 15]; }
        id[32] = '\n';
        vfs2_write("/etc/machine-id", (const uint8_t *)id, 33, 0, 0);
        vfs2_chmod("/etc/machine-id", 0100444);
    }
    /* The administration service behind System Settings and the App Store (root) */
    static int admind_started;
    if (!admind_started && vfs2_stat_full("/usr/bin/hyena-admind", &m, 0, 0, 0)) {
        char *argv[] = { "hyena-admind", 0 };
        int pid = 0;
        if (!proc_spawn_as("/usr/bin/hyena-admind", argv, 0, 0, "/", 0 /* root */, &pid)) admind_started = 1;
    }
    /* The system message bus and hyena-logind (org.freedesktop.login1) on it (root) */
    static int sysbus_started;
    if (!sysbus_started && vfs2_stat_full("/usr/lib/hyenaos/system-bus", &m, 0, 0, 0) &&
        vfs2_stat_full("/usr/bin/dbus-daemon", &m, 0, 0, 0)) {
        char *argv[] = { "sh", "/usr/lib/hyenaos/system-bus", 0 };
        int pid = 0;
        if (!proc_spawn_as("/bin/sh", argv, 0, 0, "/", 0 /* root */, &pid)) sysbus_started = 1;
    }
    /* The session message bus, at $XDG_RUNTIME_DIR/bus (DBUS_SESSION_BUS_ADDRESS) */
    static int dbus_started;
    if (!dbus_started && vfs2_stat_full("/usr/bin/dbus-daemon", &m, 0, 0, 0)) {
        char *argv[] = { "dbus-daemon", "--session", "--address=unix:path=/run/user/1000/bus", "--nofork", "--nopidfile", 0 };
        int pid = 0;
        if (!proc_spawn_as("/usr/bin/dbus-daemon", argv, 0, 0, "/home/hyena", session_cred(), &pid)) dbus_started = 1;
    }
    if (vfs2_stat_full("/usr/bin/hyena-wl", &m, 0, 0, 0)) {
        char *argv[] = { "hyena-wl", 0 };
        int pid = 0;
        if (!proc_spawn_as("/usr/bin/hyena-wl", argv, 0, 0, "/home/hyena", session_cred(), &pid)) g_wl_pid = pid;
    }
}
/* Restarts the Wayland bridge if it died (its clients lose their windows,
 * new ones find a display again); gives up after 5 restarts in a minute. */
static void services_tick(void) {
    extern int proc_alive(int pid);
    static uint64_t next, window_start; static int restarts;
    if (!g_wl_pid || g_ticks < next) return;
    next = g_ticks + 100;                            /* once a second */
    if (proc_alive(g_wl_pid)) return;
    if (g_ticks - window_start > 6000) { window_start = g_ticks; restarts = 0; }
    if (++restarts > 5) { g_wl_pid = 0; return; }
    g_wl_pid = 0;
    wm_start_services();
}

/* A client process died: drop its windows (it can no longer close them). */
void wm_task_exited(int tid) {
    wm_lock();
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i].used && wins[i].kind == WK_CLIENT && wins[i].owner == tid) win_free(i);
    wm_unlock();
}

/* ── Compositor ────────────────────────────────────────────────────────── */
/* Blurs what is already composed under a window (translucent sidebars and
 * panels of DTK apps, which expect a compositor that does this): the area is
 * copied out, blurred on its own (no feedback from outside) and put back. */
static uint32_t *g_blur_tmp;
static void backdrop_blur(gfx_surface_t *s, int x, int y, int w, int h) {
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > SW ? SW : x + w, y1 = y + h > SH ? SH : y + h;
    int cw = x1 - x0, ch = y1 - y0;
    if (cw <= 0 || ch <= 0) return;
    if (!g_blur_tmp && !(g_blur_tmp = kmalloc((uint64_t)SW * SH * 4))) return;
    for (int yy = 0; yy < ch; yy++) mem_copy(&g_blur_tmp[yy * cw], &s->px[(y0 + yy) * s->stride + x0], (uint64_t)cw * 4);
    gfx_surface_t t; gfx_surface(&t, g_blur_tmp, cw, ch, cw);
    gfx_blur(&t, 0, 0, cw, ch, 40);
    gfx_blit(s, x0, y0, g_blur_tmp, cw, ch, cw);
}
static void draw_window(gfx_surface_t *s, win_t *w) {
    if (!w->surf) return;
    if (w->chrome_dirty) win_render_chrome(w);
    if (w->fullscreen && !w->anim) {                  /* edge to edge: no shadow, no corners */
        gfx_blit(s, w->x, w->y, w->surf, w->sw < SW ? w->sw : SW, w->sh < SH ? w->sh : SH, w->sw);
        return;
    }
    int focused = (w - wins) == focus_id;
    float t = anim_progress(w);
    int alpha = 255; float scale = 1.f;
    int x = w->x, y = w->y, ww = w->w, wh = w->h;
    switch (w->anim) {
    case ANIM_OPEN:  { float e = ease_out(t); alpha = (int)(255 * e); scale = .94f + .06f * e; break; }
    case ANIM_CLOSE: { float e = ease_out(t); alpha = (int)(255 * (1 - e)); scale = 1.f - .06f * e; break; }
    case ANIM_MIN: case ANIM_RESTORE: {
        int dx, dy, ds; dock_icon_rect(w->app, &dx, &dy, &ds);
        float e = ease_in_out(t); if (w->anim == ANIM_RESTORE) e = 1 - e;
        x  = (int)(w->x + (dx - w->x) * e);  y  = (int)(w->y + (dy - w->y) * e);
        ww = (int)(w->w + (ds - w->w) * e);  wh = (int)(w->h + (ds - w->h) * e);
        alpha = (int)(255 * (1 - e * .6f));
        break;
    }
    }
    if (scale != 1.f) {
        int nw = (int)(w->w * scale), nh = (int)(w->h * scale);
        x = w->x + (w->w - nw) / 2; y = w->y + (w->h - nh) / 2; ww = nw; wh = nh;
    }
    if (w->translucent) {                        /* the client's own shape: no frame */
        if (w->blur_behind) {                    /* a whole window (DTK): shadow + vibrancy */
            gfx_shadow(s, x, y, ww, wh, 8, focused ? 44 : 26, focused ? 18 : 9, (focused ? 150 : 95) * alpha / 255);
            backdrop_blur(s, x, y, ww, wh);
        }
        gfx_blit_premul(s, x, y, ww, wh, w->surf, w->sw, w->sh, w->sw, alpha);
        return;
    }
    int blur = focused ? 44 : 26, dy = focused ? 18 : 9, sa = focused ? 150 : 95;
    if (w->kind == WK_ALERT) { blur = 50; dy = 20; sa = 170; }
    gfx_shadow(s, x, y, ww, wh, WIN_RADIUS, blur, dy, sa * alpha / 255);
    if (ww == w->w && wh == w->h) gfx_blit_rr(s, x, y, w->surf, w->sw, w->sh, w->sw, WIN_RADIUS, alpha);
    else gfx_blit_scaled(s, x, y, ww, wh, w->surf, w->sw, w->sh, w->sw, WIN_RADIUS * ww / (w->w ? w->w : 1), alpha);
    /* hairline frame: light inner edge + dark outer edge, as on macOS */
    gfx_rrect_stroke(s, x, y, ww, wh, WIN_RADIUS, T.dark || w->kind == WK_TERM ? RGB(0xff, 0xff, 0xff) : 0, (T.dark || w->kind == WK_TERM ? 38 : 40) * alpha / 255);
    gfx_rrect_stroke(s, x - 1, y - 1, ww + 2, wh + 2, WIN_RADIUS + 1, 0, 70 * alpha / 255);
}

static void compose_rect(rect_t r) {
    shell_ui_expand_damage(&r.x, &r.y, &r.w, &r.h);
    /* a blurred backdrop depends on the whole area under the window */
    for (int i = 0; i < nz; i++) {
        win_t *w = &wins[zorder[i]];
        if (!w->blur_behind || !w->translucent || w->state != WS_OPEN) continue;
        rect_t b; win_bounds(w, &b);
        if (!rect_overlap(&b, &r, 0)) continue;
        int x1 = r.x + r.w > b.x + b.w ? r.x + r.w : b.x + b.w, y1 = r.y + r.h > b.y + b.h ? r.y + r.h : b.y + b.h;
        if (b.x < r.x) r.x = b.x;
        if (b.y < r.y) r.y = b.y;
        r.w = x1 - r.x; r.h = y1 - r.y;
    }
    gfx_noclip(&SCR);
    gfx_clip(&SCR, r.x, r.y, r.w, r.h);
    if (r.w <= 0 || r.h <= 0) return;
    gfx_blit(&SCR, 0, 0, g_wall, SW, SH, SW);
    shell_ui_draw_under(&SCR);
    if (!shell_ui_modal())
        for (int i = 0; i < nz; i++) {
            win_t *w = &wins[zorder[i]];
            if (w->state != WS_OPEN && !(w->state == WS_MIN && w->anim == ANIM_MIN)) continue;
            rect_t b; win_bounds(w, &b);
            if (w->anim != ANIM_MIN && w->anim != ANIM_RESTORE && !rect_overlap(&b, &r, 0)) continue;
            draw_window(&SCR, w);
        }
    shell_ui_draw(&SCR);
    fb_mark_dirty((uint32_t)SCR.cx0, (uint32_t)SCR.cy0, (uint32_t)(SCR.cx1 - SCR.cx0), (uint32_t)(SCR.cy1 - SCR.cy0));
}

/* Advances window animations; finishes close/minimize transitions. */
static void anim_tick(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        win_t *w = &wins[i];
        if (!w->used || !w->anim) continue;
        win_damage(w);
        if (anim_progress(w) < 1.f) continue;
        int kind = w->anim;
        w->anim = ANIM_NONE;
        if (kind == ANIM_CLOSE) {
            if (w->kind == WK_TERM && w->tty) { win_free(i); }
            else if (w->kind == WK_TERM) { w->state = WS_HIDDEN; if (focus_id == i) focus_next_visible(); }
            else if (w->kind == WK_CLIENT && w->close_requested != 2) { w->state = WS_HIDDEN; if (focus_id == i) focus_next_visible(); }
            else win_free(i);
        } else if (kind == ANIM_MIN) {
            w->state = WS_MIN;
            if (focus_id == i) focus_next_visible();
        }
        dmg_all();
    }
}

/* ── Input routing ─────────────────────────────────────────────────────── */
enum { DRAG_NONE, DRAG_MOVE, DRAG_RESIZE, DRAG_SELECT };
static int g_drag, g_drag_id, g_drag_edges, g_drag_ox, g_drag_oy;
static rect_t g_drag_r0;
static int g_hover_client = -1;
static uint64_t g_last_click_t; static int g_last_click_x, g_last_click_y;
static int g_ptr_x, g_ptr_y, g_ptr_btns;

/* ── Protocol v3: windows drawn entirely by the client (CSD), popups ────── */
#define WMF_FRAMELESS 1
#define WMF_POPUP     2
#define WMF_TRANSLUCENT 4
#define WMF_REPORT_MOVES 16
#define WMF_BLUR      32                      /* blur the backdrop of translucent parts */
/* A client's title-bar height changes: its surface grows or shrinks by it. */
static void win_set_top(win_t *w, int top) {
    if (top == w->top) return;
    win_damage(w);
    if (win_resize_surface(w, w->cli_w, w->cli_h + top)) { w->top = top; w->h = w->cli_h + top; }
    for (int y = 0; y < w->cli_h && y + w->top < w->sh; y++)
        mem_copy(&w->surf[(y + w->top) * w->sw], &w->cli_buf[y * w->cli_w], (uint64_t)w->cli_w * 4);
    win_damage(w);
}
/* Full screen, as on macOS: the window covers the whole display without a
 * frame; the menu bar and the Dock stay hidden while it has the focus.
 * Clients are asked to redraw at the display size (RESIZE, value bit 1). */
void win_fullscreen(int id, int on) {
    win_t *w = &wins[id];
    if (!w->used || w->kind == WK_ALERT || w->popup || on == w->fullscreen) return;
    win_damage(w);
    if (on) {
        w->fx = w->x; w->fy = w->y; w->fw = w->w; w->fh = w->h; w->ftop = w->top;
        w->fullscreen = 1;
        if (w->kind == WK_CLIENT) {
            win_set_top(w, 0);
            w->x = 0; w->y = 0;
            if (w->cli_resizable) client_push(w, 7 /*RESIZE*/, 0, SW, SH, 2);
        } else if (win_resize_surface(w, SW, SH)) {      /* native windows: the frame stays */
            w->w = SW; w->h = SH; w->x = 0; w->y = 0;
            if (w->term) {
                term_resize(w->term, w); term_render_all(w->term, w);
                extern void tty_set_size(struct tty *, int, int);
                if (w->tty) tty_set_size(w->tty, term_cols(w->term), term_rows(w->term));
            }
            w->chrome_dirty = 1;
        }
        win_focus(id);
    } else {
        w->fullscreen = 0;
        if (w->kind == WK_CLIENT) {
            win_set_top(w, w->ftop);
            w->x = w->fx; w->y = w->fy;
            if (w->cli_resizable) client_push(w, 7 /*RESIZE*/, 0, w->fw, w->fh - w->ftop, w->zoom == ZOOM_FULL);
        } else win_set_rect(w, w->fx, w->fy, w->fw, w->fh);
    }
    dmg_all();
}
int wm_fullscreen_focused(void) { return focus_id >= 0 && wins[focus_id].used && wins[focus_id].fullscreen && wins[focus_id].state == WS_OPEN; }
void wm_client_set_flags(int id, uint32_t flags) {
    wm_lock();
    if (client_valid(id)) {
        win_t *w = &wins[id];
        int top = (flags & WMF_FRAMELESS) ? 0 : TITLE_H;
        w->popup = (flags & WMF_POPUP) != 0;
        int tl = top == 0 && (flags & WMF_TRANSLUCENT);      /* only frameless windows */
        if ((flags & WMF_REPORT_MOVES) && !w->report_moves) { w->report_moves = 1; w->rep_x = w->rep_y = -100000; }
        if (!(flags & WMF_REPORT_MOVES)) w->report_moves = 0;
        if (tl != w->translucent) { w->translucent = tl; win_damage(w); }
        if (((flags & WMF_BLUR) != 0) != w->blur_behind) { w->blur_behind = (flags & WMF_BLUR) != 0; win_damage(w); }
        if (w->popup && focus_id == id) focus_next_visible();
        if (w->fullscreen) { w->ftop = top; top = 0; }            /* no frame until it leaves full screen */
        win_set_top(w, top);
    }
    wm_unlock();
}
/* Places a window relative to another one's content area, kept on screen
 * (menus open next to the item that opened them, even beyond the parent). */
void wm_client_place(int id, int parent, int x, int y) {
    wm_lock();
    if (client_valid(id) && parent >= 0 && parent < WM_MAX_WINDOWS && wins[parent].used) {
        win_t *w = &wins[id], *p = &wins[parent];
        int nx = p->x + x, ny = p->y + p->top + y;
        if (nx + w->w > SW) nx = SW - w->w;
        if (ny + w->h > SH) ny = SH - w->h;
        if (nx < 0) nx = 0;
        if (ny < MENUBAR_H) ny = MENUBAR_H;
        win_damage(w); w->x = nx; w->y = ny; w->parent = parent;
        if (w->anim == ANIM_OPEN) w->anim = ANIM_NONE;      /* menus appear at once */
        win_raise(id); win_damage(w);
    }
    wm_unlock();
}
/* Interactive move / resize requested by a client-side title bar. */
void wm_client_grab(int id, int resize_edges) {
    wm_lock();
    if (client_valid(id) && (g_ptr_btns & 1)) {
        win_t *w = &wins[id];
        g_drag_id = id;
        if (!resize_edges) { g_drag = DRAG_MOVE; g_drag_ox = g_ptr_x - w->x; g_drag_oy = g_ptr_y - w->y; }
        else {
            int e = 0;                                    /* xdg edges → ours */
            if (resize_edges & 1) e |= 4;
            if (resize_edges & 2) e |= 8;
            if (resize_edges & 4) e |= 1;
            if (resize_edges & 8) e |= 2;
            g_drag = DRAG_RESIZE; g_drag_edges = e; g_drag_ox = g_ptr_x; g_drag_oy = g_ptr_y;
            g_drag_r0 = (rect_t){ w->x, w->y, w->w, w->h };
            if (w->zoom) w->zoom = ZOOM_NONE;
        }
    }
    wm_unlock();
}
void wm_client_window_op(int id, int op) {             /* 0 minimize, 1 maximize, 2 restore */
    wm_lock();
    if (client_valid(id)) {
        if (op == 0) win_minimize(id);
        else if (op == 1) { if (wins[id].zoom != ZOOM_FULL) win_zoom(id, ZOOM_FULL); }
        else if (op == 3) win_fullscreen(id, 1);            /* set_fullscreen */
        else if (op == 4) win_fullscreen(id, 0);            /* unset_fullscreen */
        else { if (wins[id].fullscreen) win_fullscreen(id, 0); win_zoom(id, ZOOM_NONE); }
    }
    wm_unlock();
}
/* Client cursor: w×h premultiplied ARGB (kernel copy, ownership taken),
 * w == 0: system arrow, hidden: no pointer over the window. */
void wm_client_set_cursor(int id, uint32_t *img, int w, int h, int hx, int hy, int hidden) {
    wm_lock();
    if (client_valid(id)) {
        win_t *win = &wins[id];
        if (win->cursor) kfree(win->cursor);
        win->cursor = img; win->cur_w = w; win->cur_h = h; win->cur_hx = hx; win->cur_hy = hy;
        win->cur_hidden = hidden;
        img = 0;
        if (g_hover_client == id) { g_cursor_win = -2; cursor_select(id); }
    }
    wm_unlock();
    if (img) kfree(img);
}

static int edge_hit(win_t *w, int x, int y) {
    if (w->zoom == ZOOM_FULL || w->kind == WK_ALERT || w->kind == WK_ABOUT || w->kind == WK_INSTALLER) return 0;
    int e = 0;
    if (x < w->x + 4) e |= 1;
    if (x >= w->x + w->w - 4) e |= 2;
    if (y < w->y + 3) e |= 4;
    if (y >= w->y + w->h - 4) e |= 8;
    /* generous corners */
    if (x >= w->x + w->w - 14 && y >= w->y + w->h - 14) e = 2 | 8;
    if (x < w->x + 14 && y >= w->y + w->h - 14) e = 1 | 8;
    return e;
}

/* The pointer image follows the window under it: a client may set its own
 * cursor (I-beam, hand, resize…) or hide it; elsewhere the system arrow. */
static void cursor_select(int id) {
    win_t *w = id >= 0 ? &wins[id] : 0;
    int want = (w && (w->cursor || w->cur_hidden)) ? id : -1;
    if (want == g_cursor_win) return;
    g_cursor_win = want;
    if (want < 0) cursor_set_image(0, 0, 0, 0, 0, 0);
    else cursor_set_image(w->cursor, w->cur_w, w->cur_h, w->cur_hx, w->cur_hy, w->cur_hidden);
}

static int tl_hit(win_t *w, int x, int y) {      /* 0..2 = close/min/zoom, -1 none */
    if (!w->top) return -1;
    int ly = y - w->y - TITLE_H / 2;
    if (ly < -9 || ly > 9) return -1;
    for (int i = 0; i < 3; i++) {
        int lx = x - (w->x + TL_X0 + i * TL_STEP);
        if (lx >= -9 && lx <= 9) return i;
    }
    return -1;
}

static void pointer_event(int x, int y, int btns, int prev) {
    int pressed = (btns & 1) && !(prev & 1), released = !(btns & 1) && (prev & 1);
    int rpressed = (btns & 2) && !(prev & 2);
    g_ptr_x = x; g_ptr_y = y; g_ptr_btns = btns;

    if (g_drag != DRAG_NONE) {
        win_t *w = &wins[g_drag_id];
        if (!w->used) { g_drag = DRAG_NONE; return; }
        if (g_drag == DRAG_SELECT) {                           /* text selection in a terminal */
            int c, r;
            if (w->term && term_cell_at(w->term, w, x - w->x, y - w->y, &c, &r)) term_select(w->term, w, 1, c, r);
            if (released) { g_drag = DRAG_NONE; if (w->term) term_select(w->term, w, 2, 0, 0); }
            return;
        }
        if (released) { g_drag = DRAG_NONE; if (w->term) term_render_all(w->term, w); return; }
        if (g_drag == DRAG_MOVE) {
            if (w->zoom) {   /* dragging a zoomed window restores its size under the pointer */
                int rw = w->rw; w->zoom = ZOOM_NONE;
                g_drag_ox = g_drag_ox * rw / (w->w ? w->w : 1);
                win_set_rect(w, x - g_drag_ox, w->y, rw, w->rh);
            }
            int ny = y - g_drag_oy; if (ny < MENUBAR_H) ny = MENUBAR_H;
            win_damage(w); w->x = x - g_drag_ox; w->y = ny; win_damage(w);
        } else {
            rect_t r = g_drag_r0; int dx = x - g_drag_ox, dy = y - g_drag_oy;
            if (g_drag_edges & 2) r.w += dx;
            if (g_drag_edges & 8) r.h += dy;
            if (g_drag_edges & 1) { r.x += dx; r.w -= dx; }
            if (g_drag_edges & 4) { r.y += dy; r.h -= dy; }
            if (r.w < MIN_W) { if (g_drag_edges & 1) r.x -= MIN_W - r.w; r.w = MIN_W; }
            if (r.h < MIN_H) { if (g_drag_edges & 4) r.y -= MIN_H - r.h; r.h = MIN_H; }
            if (r.y < MENUBAR_H) { r.h -= MENUBAR_H - r.y; r.y = MENUBAR_H; }
            if (r.w != w->w || r.h != w->h || r.x != w->x || r.y != w->y) win_set_rect(w, r.x, r.y, r.w, r.h);
        }
        return;
    }

    if (shell_ui_mouse(x, y, btns, prev)) return;

    int id = win_top_at(x, y);
    /* hover state of traffic lights */
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        win_t *w = &wins[i]; if (!w->used) continue;
        int hv = (i == id && tl_hit(w, x, y) >= 0);
        if (hv != w->tl_hover) { w->tl_hover = hv; w->chrome_dirty = 1; dmg_add(w->x, w->y, TL_X0 + 3 * TL_STEP, TITLE_H); }
    }
    /* pointer enter/leave/motion for clients */
    int over_client = -1;
    if (id >= 0 && wins[id].kind == WK_CLIENT && y >= wins[id].y + wins[id].top &&
        x >= wins[id].x && x < wins[id].x + wins[id].w && y < wins[id].y + wins[id].h) over_client = id;
    if (over_client != g_hover_client) {
        if (client_valid(g_hover_client)) client_push(&wins[g_hover_client], 9 /*LEAVE*/, 0, 0, 0, 0);
        if (over_client >= 0) client_push(&wins[over_client], 8 /*ENTER*/, 0, x - wins[over_client].x, y - wins[over_client].y - wins[over_client].top, 0);
        g_hover_client = over_client;
    }
    cursor_select(over_client);
    if (over_client >= 0) {
        win_t *w = &wins[over_client];
        int lx = x - w->x, ly = y - w->y - w->top;
        int rreleased = !(btns & 2) && (prev & 2);
        int mpressed = (btns & 4) && !(prev & 4), mreleased = !(btns & 4) && (prev & 4);
        client_push(w, 1 /*MOTION*/, 0, lx, ly, 0);
        if ((pressed || rpressed || mpressed) && !w->popup) { if (focus_id != over_client) win_focus(over_client); }
        if (pressed)   client_push(w, 2, 0, lx, ly, 1);
        if (released)  client_push(w, 2, 0, lx, ly, 0);
        if (rpressed)  client_push(w, 2, 1, lx, ly, 1);
        if (rreleased) client_push(w, 2, 1, lx, ly, 0);
        if (mpressed)  client_push(w, 2, 2, lx, ly, 1);
        if (mreleased) client_push(w, 2, 2, lx, ly, 0);
        return;
    }

    if (!pressed) return;
    if (id < 0) { win_focus(-1); return; }
    win_t *w = &wins[id];
    win_focus(id);
    int e = edge_hit(w, x, y);
    int in_frame = x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h;
    if (e && (!in_frame || y > w->y + w->top || (e & 4))) {
        g_drag = DRAG_RESIZE; g_drag_id = id; g_drag_edges = e;
        g_drag_ox = x; g_drag_oy = y; g_drag_r0 = (rect_t){ w->x, w->y, w->w, w->h };
        if (w->zoom) w->zoom = ZOOM_NONE;
        return;
    }
    if (y < w->y + w->top) {
        int b = tl_hit(w, x, y);
        if (b == 0) { win_close(id); return; }
        if (b == 1 && w->kind != WK_ABOUT) { win_minimize(id); return; }
        if (b == 2 && w->kind != WK_ABOUT) { win_zoom(id, w->zoom ? ZOOM_NONE : ZOOM_FULL); return; }
        /* double click on the title bar zooms (macOS default) */
        if (g_ticks - g_last_click_t < 40 && g_last_click_x - x < 5 && x - g_last_click_x < 5 &&
            g_last_click_y - y < 5 && y - g_last_click_y < 5 && w->kind != WK_ABOUT && w->kind != WK_ALERT && w->kind != WK_INSTALLER) {
            win_zoom(id, w->zoom ? ZOOM_NONE : ZOOM_FULL); g_last_click_t = 0; return;
        }
        g_last_click_t = g_ticks; g_last_click_x = x; g_last_click_y = y;
        g_drag = DRAG_MOVE; g_drag_id = id; g_drag_ox = x - w->x; g_drag_oy = y - w->y;
        return;
    }
    extern int builtin_click(win_t *w, int lx, int ly);
    if (w->kind == WK_ABOUT || w->kind == WK_ALERT || w->kind == WK_INSTALLER) builtin_click(w, x - w->x, y - w->y);
    if (w->term) {                                         /* start a text selection */
        int c, r;
        if (term_cell_at(w->term, w, x - w->x, y - w->y, &c, &r)) {
            term_select(w->term, w, 0, c, r);
            g_drag = DRAG_SELECT; g_drag_id = id;
        }
    }
}

static void scroll_event(int d) {
    if (shell_ui_scroll(d)) return;
    int id = win_top_at(g_ptr_x, g_ptr_y);
    if (id < 0) return;
    win_t *w = &wins[id];
    if (w->term) term_scroll_view(w->term, w, d * 3);
    else if (w->kind == WK_CLIENT) client_push(w, 5 /*SCROLL*/, 0, g_ptr_x - w->x, g_ptr_y - w->y - w->top, d);
}

#define KEY_SWITCHER '\x14'
#define KEY_CLOSE    '\x1E'
#define KEY_MINIMIZE '\x87'
#define KEY_NEW_TERM '\x0E'
#define KEY_COPY     '\x90'
#define KEY_PASTE    '\x91'
#define KEY_SNAP_L   '\x89'
#define KEY_SNAP_R   '\x8A'
#define KEY_SNAP_MAX '\x8B'
#define KEY_SNAP_RES '\x8C'
#define KEY_FULLSCREEN '\x92'

static void key_event(int c) {
    if (shell_ui_key(c)) return;
    win_t *w = focus_id >= 0 ? &wins[focus_id] : 0;
    switch ((char)c) {
    case KEY_CLOSE:    if (w) win_close(focus_id); return;
    case KEY_MINIMIZE: if (w) win_minimize(focus_id); return;
    case KEY_SNAP_L:   if (w) win_zoom(focus_id, ZOOM_LEFT); return;
    case KEY_SNAP_R:   if (w) win_zoom(focus_id, ZOOM_RIGHT); return;
    case KEY_SNAP_MAX: if (w) win_zoom(focus_id, ZOOM_FULL); return;
    case KEY_SNAP_RES: if (w) win_zoom(focus_id, ZOOM_NONE); return;
    case KEY_FULLSCREEN: if (w) win_fullscreen(focus_id, !w->fullscreen); return;
    case KEY_NEW_TERM: wm_open_terminal(); return;
    case KEY_COPY:                                         /* ⌘C in a native terminal */
        if (w && w->term) {
            char *buf = kmalloc(256 * 1024);
            if (buf) { int n = term_selection_text(w->term, buf, 256 * 1024); if (n) clip_set(buf, (uint32_t)n); kfree(buf); }
        }
        return;
    case KEY_PASTE:                                        /* ⌘V: type the clipboard */
        if (w && w->term && w->tty) {
            extern void tty_input_byte(struct tty *, char);
            uint32_t n; char *txt = clip_get(&n);
            if (!txt) return;
            int bp = term_bracketed_paste(w->term);
            if (bp) for (const char *q = "\x1b[200~"; *q; q++) tty_input_byte(w->tty, *q);
            for (uint32_t i = 0; i < n; i++) tty_input_byte(w->tty, txt[i] == '\n' ? '\r' : txt[i]);
            if (bp) for (const char *q = "\x1b[201~"; *q; q++) tty_input_byte(w->tty, *q);
            kfree(txt);
        }
        return;
    }
    if (!w) return;
    if (w->kind == WK_TERM) {
        extern void tty_input_key(struct tty *, int);
        if (w->tty) tty_input_key(w->tty, c);   /* a process' terminal */
        else kb_putchar((char)c);               /* the kernel console reads kb_getchar */
    } else if (w->kind == WK_CLIENT) {
        client_push(w, 3 /*KEY*/, c & 0xFF, 0, 0, 1);
    } else if (w->kind == WK_ALERT || w->kind == WK_ABOUT || w->kind == WK_INSTALLER) {
        extern int builtin_key(win_t *w, int c);
        builtin_key(w, c);
    }
}

extern int kb_get_rawevent(void);
extern int shell_ui_captures_keys(void);
static int term_takes_keys(void) {
    return focus_id >= 0 && wins[focus_id].kind == WK_TERM && wins[focus_id].tty && wins[focus_id].term &&
           !ui_locked() && !shell_ui_captures_keys();
}
static void term_key_event(int code, int mods, int ch) {
    win_t *w = &wins[focus_id];
    char seq[16];
    int n = term_key_bytes(w->term, code, mods, ch, seq);
    extern void tty_input_byte(struct tty *, char);
    for (int i = 0; i < n; i++) tty_input_byte(w->tty, seq[i]);
}
static void process_input(void) {
    int type, a, b, c;
    /* Raw key transitions go to the focused client (games need key releases). */
    for (int ev; (ev = kb_get_rawevent()) >= 0; ) {
        if (ui_locked() || focus_id < 0 || wins[focus_id].kind != WK_CLIENT) continue;
        client_push(&wins[focus_id], 10 /*RAWKEY*/, (ev & 0xFF) | ((ev & 0x200) ? 0x100 : 0), 0, 0, (ev >> 8) & 1);
    }
    while (input_pop(&type, &a, &b, &c)) {
        if (type == 1) {
            /* A focused terminal takes the rich key events (type 4) instead of
             * the legacy characters; system shortcuts (c = 1) still apply,
             * except F3/F4 (Mission Control, Launchpad), which terminal
             * programs use: there they behave like on a PC keyboard. */
            if (term_takes_keys() && (!c || (b == 61 && a == 0x8D) || (b == 62 && a == 0x8F))) continue;
            key_event(a);
        }
        else if (type == 4) { if (term_takes_keys()) term_key_event(a, b, c); }
        else if (type == 2) { static int prev; pointer_event(a, b, c, prev); prev = c; }
        else if (type == 3) scroll_event(a);
    }
}

/* ── Compositor task ───────────────────────────────────────────────────── */
/* Clients that asked for it (the X window manager keeps X's idea of window
 * positions equal to the screen) hear where their content area now is. */
static void report_moves(void) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) {
        win_t *w = &wins[i];
        if (!w->used || w->kind != WK_CLIENT || !w->report_moves || w->state != WS_OPEN || w->anim) continue;
        int cx = w->x, cy = w->y + w->top;
        if (cx == w->rep_x && cy == w->rep_y) continue;
        w->rep_x = cx; w->rep_y = cy;
        client_push(w, 11 /*MOVE*/, 0, cx, cy, 0);
    }
}
static void compositor_main(void) {
    uint64_t last_blink = 0; int blink = 1;
    for (;;) {
        wm_lock();
        process_input();
        anim_tick();
        report_moves();
        shell_ui_tick();
        if (g_ticks - last_blink >= 53) {          /* terminal cursor blink */
            last_blink = g_ticks; blink ^= 1;
            if (focus_id >= 0 && wins[focus_id].term)
                term_blink(wins[focus_id].term, &wins[focus_id], blink);
        }
        int n = g_ndmg;
        rect_t list[DMG_MAX];
        for (int i = 0; i < n; i++) list[i] = g_dmg[i];
        g_ndmg = 0;
        for (int i = 0; i < n; i++) compose_rect(list[i]);
        wm_unlock();
        fb_present();
        services_tick();
        extern void sched_reap(void);
        sched_reap();                              /* free exited address spaces */
        task_sleep_ticks(1);
    }
}

/* ── Terminal windows running a real shell ─────────────────────────────── */
extern struct tty *tty_create(void (*out)(void *, const char *, int), void *ctx, int cols, int rows);
extern int proc_spawn(const char *path, char *const argv[], char *const envp[], struct tty *tty,
                      const char *cwd, int *pid_out);

/* tty output → the window's terminal emulator */
static void term_out(void *ctx, const char *s, int n) {
    int id = (int)(intptr_t)ctx;
    wm_lock();
    win_t *w = &wins[id];
    if (w->used && w->term) for (int i = 0; i < n; i++) term_putc(w->term, w, s[i]);
    wm_unlock();
}

static void term_title(win_t *w) {
    char t[64] = "hyena \xe2\x80\x94 sh \xe2\x80\x94 "; int p = str_len(t);
    int cols = term_cols(w->term), rows = term_rows(w->term);
    char num[12]; int k;
    k = 0; do { num[k++] = (char)('0' + cols % 10); cols /= 10; } while (cols); while (k) t[p++] = num[--k];
    t[p++] = (char)0xC3; t[p++] = (char)0x97;
    k = 0; do { num[k++] = (char)('0' + rows % 10); rows /= 10; } while (rows); while (k) t[p++] = num[--k];
    t[p] = 0;
    str_copy(w->title, t, sizeof w->title);
    w->chrome_dirty = 1;
}

static int open_terminal(const char *cmd);
int wm_open_terminal(void) { return open_terminal(0); }
/* A Terminal window running `cmd` (desktop entries with Terminal=true). */
static int open_terminal(const char *cmd) {
    wm_lock();
    int n = 0;
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wins[i].used && wins[i].tty) n++;
    int tw = 900, th = 560;
    int id = win_alloc(WK_TERM, APP_TERMINAL, "Terminal", (SW - tw) / 2 - 120 + n * 30, MENUBAR_H + 80 + n * 30, tw, th);
    if (id < 0) { wm_unlock(); return -1; }
    win_t *w = &wins[id];
    w->term = term_create(w);
    w->tty = w->term ? tty_create(term_out, (void *)(intptr_t)id, term_cols(w->term), term_rows(w->term)) : 0;
    if (!w->term || !w->tty) { win_free(id); wm_unlock(); return -1; }
    term_title(w);
    term_render_all(w->term, w);
    char *argv[] = { "-sh", 0, 0, 0 };             /* leading '-' → login shell */
    if (cmd) { argv[0] = "sh"; argv[1] = "-c"; argv[2] = (char *)cmd; }
    int pid = 0;
    int rc = proc_spawn_as("/bin/sh", argv, 0, w->tty, "/home/hyena", session_cred(), &pid);
    if (rc) rc = proc_spawn_as("/bin/busybox.static", argv, 0, w->tty, "/home/hyena", session_cred(), &pid);
    if (rc) {
        const char *msg = "\r\n  Could not start a shell (/bin/sh is missing from the system disk).\r\n";
        for (const char *c = msg; *c; c++) term_putc(w->term, w, *c);
    }
    w->term_pid = pid;
    win_focus(id);
    win_anim(w, ANIM_OPEN, 16);
    wm_unlock();
    return id;
}

/* A process exited: close the terminal it was running in. */
void wm_proc_exited(int pid) {
    if (!pid) return;
    wm_lock();
    { extern void installer_proc_exited(int); installer_proc_exited(pid); }
    for (int i = 0; i < WM_MAX_WINDOWS; i++)
        if (wins[i].used && wins[i].tty && wins[i].term_pid == pid) {
            extern void tty_detach(struct tty *);
            tty_detach(wins[i].tty);
            wins[i].term_pid = 0;
            win_anim(&wins[i], ANIM_CLOSE, 16);
        }
    wm_unlock();
}

/* ── Public API (include/wm.h) ─────────────────────────────────────────── */
void wm_init(void) {
    SW = (int)fb_width(); SH = (int)fb_height();
    gfx_surface(&SCR, fb_backbuffer(), SW, SH, SW);
    g_wall = kmalloc((uint64_t)SW * SH * 4);
    g_wall_blur = kmalloc((uint64_t)SW * SH * 4);
    mem_zero(wins, sizeof wins); nz = 0; focus_id = -1;
    theme_set(1);
    /* the kernel shell's terminal */
    int tw = 1060, th = 680;
    shell_win = win_alloc(WK_TERM, APP_CONSOLE, "Console", (SW - tw) / 2 - 140, MENUBAR_H + 70, tw, th);
    if (shell_win >= 0) {
        wins[shell_win].term = term_create(&wins[shell_win]);
        term_render_all(wins[shell_win].term, &wins[shell_win]);
        char t[64] = "Console — kernel shell — "; int p = str_len(t);
        int cols = term_cols(wins[shell_win].term), rows = term_rows(wins[shell_win].term);
        char num[12]; int k;
        k = 0; do { num[k++] = (char)('0' + cols % 10); cols /= 10; } while (cols); while (k) t[p++] = num[--k];
        t[p++] = (char)0xC3; t[p++] = (char)0x97;   /* × */
        k = 0; do { num[k++] = (char)('0' + rows % 10); rows /= 10; } while (rows); while (k) t[p++] = num[--k];
        t[p] = 0;
        str_copy(wins[shell_win].title, t, sizeof wins[shell_win].title);
        wins[shell_win].state = WS_HIDDEN;      /* debug console: Launchpad ▸ Console */
    }
    for (int i = 0; i < SW * SH; i++) g_wall[i] = g_wall_blur[i] = RGB(0x14, 0x12, 0x24);
    shell_ui_init();
    g_ready = 1;
    dmg_all();
}

/* Called once the system disk is mounted: loads artwork and starts compositing. */
void wm_try_wallpaper(void) {
    assets_load_icons();
    assets_load_wallpaper("savanna-dusk.png");
    settings_init();                               /* the user's appearance, wallpaper, Dock */
    dmg_all();
    task_create_named(compositor_main, "compositor");
}

void wm_terminal_putchar(char c) {
    if (!g_ready || shell_win < 0 || !wins[shell_win].term) return;
    wm_lock();
    term_putc(wins[shell_win].term, &wins[shell_win], c);
    wm_unlock();
}

int  wm_mouse_event(int32_t x, int32_t y, uint8_t b, uint8_t p) { (void)x; (void)y; (void)b; (void)p; return 0; }
void wm_scroll_event(int delta) { (void)delta; }
void wm_key_event(char c) { wm_lock(); key_event((uint8_t)c); wm_unlock(); }
void wm_cursor_tick(void) { }
int  wm_focused_is_shell(void) { return 1; }   /* the WM routes keys: the shell only sees its own */
uint32_t wm_cols(void) { return shell_win >= 0 && wins[shell_win].term ? (uint32_t)term_cols(wins[shell_win].term) : 80; }
uint32_t wm_rows(void) { return shell_win >= 0 && wins[shell_win].term ? (uint32_t)term_rows(wins[shell_win].term) : 25; }
void wm_resize_desktop(void) { }
int  wm_new_terminal(const char *title) { (void)title; return shell_win; }

void wm_notify(const char *msg, int duration_ms) {
    (void)duration_ms;
    if (!g_ready) return;
    wm_lock();
    shell_notify(APP_TERMINAL, "Terminal", msg);
    wm_unlock();
}

/* Deferred work that must run in a task that may block (spawning programs). */
static char g_spawn[128]; static volatile int g_spawn_pending;
void wm_request_spawn(const char *path) { str_copy(g_spawn, path, sizeof g_spawn); g_spawn_pending = 1; }
/* Applications started from the Dock, Launchpad or Spotlight: a command line
 * run by /bin/sh as the session user, with the session's environment;
 * output goes to /tmp/hyena-apps.log. */
#define EXEC_Q 8
static struct { char cmd[320]; int term; } g_execq[EXEC_Q];
static volatile int g_exec_head, g_exec_tail;
void wm_request_exec(const char *cmd, int in_terminal) {
    int n = (g_exec_tail + 1) % EXEC_Q;
    if (n == g_exec_head) return;                       /* full: drop */
    str_copy(g_execq[g_exec_tail].cmd, cmd, sizeof g_execq[0].cmd);
    g_execq[g_exec_tail].term = in_terminal;
    g_exec_tail = n;
}
void wm_service(void) {
    if (g_spawn_pending) { g_spawn_pending = 0; shell_spawn_path(g_spawn); }
    /* an installation medium: the installer opens by itself, once */
    static int installer_checked;
    if (!installer_checked && g_ticks > 300) {
        installer_checked = 1;
        extern int vfs2_stat_full(const char *, uint16_t *, uint16_t *, uint16_t *, uint32_t *);
        uint16_t m;
        if (vfs2_stat_full("/etc/hyenaos/live", &m, 0, 0, 0)) {
            extern void win_open_installer(void);
            wm_lock(); win_open_installer(); wm_unlock();
        }
    }
    while (g_exec_head != g_exec_tail) {
        char cmd[400]; int term = g_execq[g_exec_head].term;
        str_copy(cmd, "exec ", sizeof cmd);
        int k = str_len(cmd); const char *c = g_execq[g_exec_head].cmd;
        while (*c && k < (int)sizeof cmd - 40) cmd[k++] = *c++;
        cmd[k] = 0;
        g_exec_head = (g_exec_head + 1) % EXEC_Q;
        if (term) { open_terminal(cmd + 5); continue; }
        const char *redir = " </dev/null >>/tmp/hyena-apps.log 2>&1";
        for (const char *r = redir; *r && k < (int)sizeof cmd - 1; ) cmd[k++] = *r++;
        cmd[k] = 0;
        char *argv[] = { "sh", "-c", cmd, 0 };
        int pid = 0;
        proc_spawn_as("/bin/sh", argv, 0, 0, "/home/hyena", session_cred(), &pid);
    }
}
