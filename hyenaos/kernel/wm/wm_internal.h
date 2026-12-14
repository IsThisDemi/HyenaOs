/* wm_internal.h — shared state of the HyenaOS window server (compositor,
 * window manager, desktop shell, terminal).  Not a public interface: the rest
 * of the kernel uses include/wm.h.
 *
 * Threading model
 *   • IRQ handlers never touch WM state: input is queued (arm64_input.c) and
 *     drained by the compositor task.
 *   • Every other entry point (shell output, client syscalls, compositor loop)
 *     runs in task context and holds the WM lock (wm_lock/wm_unlock).
 *   • Drawing happens only in the compositor task, inside damaged regions. */
#pragma once
#include <stdint.h>
#include "../../include/gfx.h"
#include "../../include/wm.h"

/* ── Geometry ──────────────────────────────────────────────────────────── */
#define MENUBAR_H      28
#define TITLE_H        34
#define WIN_RADIUS     11
#define TL_D           13      /* traffic light diameter          */
#define TL_X0          21      /* centre of the first light       */
#define TL_STEP        21      /* distance between light centres  */
extern int g_dock_icon, g_dock_mag;   /* settings.c: user-adjustable    */
#define DOCK_ICON      g_dock_icon  /* resting icon size (58 by default) */
#define DOCK_MAG       g_dock_mag   /* magnified icon size               */
#define DOCK_PAD       9
#define DOCK_GAP       6
#define DOCK_BOTTOM    6
#define DOCK_H         (DOCK_ICON + 2 * DOCK_PAD)
#define DOCK_R         20
#define RESIZE_GRAB    7
#define MIN_W          360
#define MIN_H          220

/* ── Theme ─────────────────────────────────────────────────────────────── */
typedef struct {
    int      dark;
    uint32_t win_bg, title_bg, title_bg_off, title_fg, title_fg_off, frame_hi;
    uint32_t text, text_dim, text_off, accent, sel_text, separator;
    uint32_t glass_tint; int glass_a;         /* overlay panels               */
    uint32_t bar_tint;   int bar_a;           /* menu bar                     */
    uint32_t dock_tint;  int dock_a;
    uint32_t term_bg, term_fg;
} theme_t;
extern theme_t T;
void theme_set(int dark);

/* ── Images & apps ─────────────────────────────────────────────────────── */
typedef struct { uint32_t *px; int w, h; } image_t;   /* ARGB, straight alpha */
int  img_load(const char *path, image_t *out);
void img_free(image_t *im);

/* Applications (apps.c): built-in entries at fixed indices, then the desktop
 * entries found on disk and programs seen running without one. */
enum { APP_LAUNCHPAD, APP_TERMINAL, APP_TRASH, APP_ABOUT, APP_CONSOLE, APP_BUILTINS };
enum { AK_BUILTIN = 1, AK_DESKTOP, AK_RUNNING };
#define MAX_APPS 512
typedef struct {
    int     used, kind;
    int     hidden;                 /* NoDisplay, not for this desktop: not listed     */
    int     terminal;               /* Terminal=true: runs in a Terminal window        */
    char    id[64];                 /* desktop-file id ("deepin-calculator")           */
    char    name[64], generic[64];
    char    keywords[256];          /* GenericName, Keywords, Comment, Categories      */
    char    exec[256];              /* Exec line                                       */
    char    bin[64];                /* basename of the program it runs                 */
    char    wmclass[64];            /* StartupWMClass                                  */
    char    icon_name[96], icon_path[160];
    int     icon_state;             /* 0 not loaded yet, 1 loaded, -1 none, 2 borrowed */
    int     theme_skip;             /* icon themes ruled out (their file rendered empty) */
    image_t icon[4];                /* 256, 128, 64, 32                                */
    int     seen;                   /* rescan generation                               */
} app_t;
extern app_t g_apps[MAX_APPS];
extern int   g_napps;
void apps_init(void);
void apps_tick(void);
int  app_find(const char *id);
int  apps_visible(int *out, int max);           /* Launchpad order (by name) */
int  apps_dock_list(int *out, int max);         /* pinned, then running      */
int  app_match(int idx, const char *query);     /* Spotlight score, 0 = none */
int  app_pinned(int idx);
void app_pin(int idx, int on);
void app_pin_at(int idx, int before);   /* pin / move before another pinned app */
void app_exec(int idx);
int  app_for_client(int pid, const char *appid, const char *title);
const image_t *app_icon(int app, int size);     /* best mip >= size */
void draw_icon(gfx_surface_t *s, int app, int x, int y, int size, int alpha);

typedef struct { image_t logo16, logo18, wifi18, search16, control16, volume18; image_t avatar; } symbols_t;
extern symbols_t SYM;

/* ── Windows ───────────────────────────────────────────────────────────── */
enum { WK_TERM = 1, WK_CLIENT, WK_ABOUT, WK_ALERT, WK_INSTALLER };
enum { WS_OPEN = 1, WS_MIN, WS_HIDDEN };
enum { ANIM_NONE, ANIM_OPEN, ANIM_CLOSE, ANIM_MIN, ANIM_RESTORE };
enum { ZOOM_NONE, ZOOM_FULL, ZOOM_LEFT, ZOOM_RIGHT };

struct term;
typedef struct {
    int      used, kind, state, app;
    int      x, y, w, h;               /* frame rect (screen)               */
    int      rx, ry, rw, rh, zoom;     /* restore rect for zoom/snap        */
    int      fullscreen;               /* covers the display, no frame      */
    int      fx, fy, fw, fh, ftop;     /* frame to restore when leaving it  */
    char     title[64];
    uint32_t *surf;                    /* w*h pixels: title bar + content   */
    int      sw, sh;                   /* surface size                      */
    int      chrome_dirty;             /* title bar must be re-rendered     */
    int      tl_hover;                 /* pointer over the traffic lights   */
    int      anim; uint64_t anim_t0; int anim_dur;
    struct term *term;
    /* client (display-server) windows */
    uint32_t *cli_buf; uint64_t cli_phys; int cli_w, cli_h, cli_frames;
    int      cli_resizable;            /* protocol v2: client follows RESIZE events */
    int      report_moves;             /* WMF_REPORT_MOVES: MOVE events with the content origin */
    int      rep_x, rep_y;             /* last origin reported                              */
    int      top;                      /* title-bar height: TITLE_H, or 0 when frameless */
    int      popup, parent;            /* popup window (menus): no focus, follows parent */
    int      translucent;              /* premultiplied ARGB content: the client draws its
                                          own shape and shadow, the WM only blends it */
    int      blur_behind;              /* translucent parts show a blurred backdrop (WMF_BLUR) */
    uint32_t *cursor; int cur_w, cur_h, cur_hx, cur_hy, cur_hidden;   /* client cursor */
    uint8_t  ev[16 * 64]; int ev_head, ev_tail;
    int      close_requested;
    int      owner;                    /* task id of the client process     */
    struct tty *tty;                   /* terminal windows running a process */
    int      term_pid;                 /* process attached to the terminal  */
    /* alert dialog */
    int      alert_action;             /* what the default button does      */
} win_t;

extern win_t    wins[WM_MAX_WINDOWS];
extern int      zorder[WM_MAX_WINDOWS], nz;     /* bottom → top */
extern int      focus_id, shell_win;
extern gfx_surface_t SCR;                       /* screen backbuffer   */
extern int      SW, SH;
extern uint32_t *g_wall, *g_wall_blur;          /* SW×SH, opaque       */
extern volatile uint64_t g_ticks;

/* content area of a window, in window-local coordinates */
static inline int win_cx(const win_t *w) { (void)w; return 0; }
static inline int win_cy(const win_t *w) { return w->top; }
static inline int win_cw(const win_t *w) { return w->w; }
static inline int win_ch(const win_t *w) { return w->h - w->top; }

int   win_alloc(int kind, int app, const char *title, int x, int y, int w, int h);
void  win_free(int id);
void  win_focus(int id);
void  win_raise(int id);
int   win_resize_surface(win_t *w, int nw, int nh);
void  win_render_chrome(win_t *w);
void  win_damage(win_t *w);
void  win_close(int id);
void  win_minimize(int id);
void  win_restore(int id);
void  win_zoom(int id, int mode);
void  win_fullscreen(int id, int on);
int   wm_fullscreen_focused(void);
int   win_top_at(int x, int y);
void  win_anim(win_t *w, int kind, int dur_ticks);
void  client_push(win_t *w, int type, int code, int x, int y, int value);

/* ── Damage ────────────────────────────────────────────────────────────── */
void  dmg_add(int x, int y, int w, int h);
void  dmg_all(void);

/* ── Terminal ──────────────────────────────────────────────────────────── */
struct term *term_create(win_t *w);
void  term_resize(struct term *t, win_t *w);
void  term_putc(struct term *t, win_t *w, char c);
void  term_render_all(struct term *t, win_t *w);
void  term_blink(struct term *t, win_t *w, int on);
void  term_scroll_view(struct term *t, win_t *w, int lines);
int   term_key_bytes(struct term *t, int code, int mods, int ch, char *out);
int   term_cell_at(struct term *t, win_t *w, int lx, int ly, int *col, int *row);
void  term_select(struct term *t, win_t *w, int phase, int col, int row);
void  term_select_clear(struct term *t, win_t *w);
int   term_selection_text(struct term *t, char *out, int max);
int   term_bracketed_paste(struct term *t);
int   term_cols(struct term *t);
int   term_rows(struct term *t);
int   wm_open_terminal(void);

/* ── Desktop shell (menu bar, dock, overlays) ──────────────────────────── */
void  shell_ui_init(void);
void  shell_ui_draw(gfx_surface_t *s);          /* layers above windows */
void  shell_ui_draw_under(gfx_surface_t *s);    /* layers between wallpaper and windows */
int   shell_ui_mouse(int x, int y, int btns, int prev);   /* 1 = consumed */
int   shell_ui_key(int c);                               /* 1 = consumed */
int   shell_ui_scroll(int d);
void  shell_ui_tick(void);
void  shell_ui_expand_damage(int *x, int *y, int *w, int *h);
int   shell_ui_modal(void);          /* lock screen / launchpad etc. hide windows */
void  shell_notify(int app, const char *title, const char *body);
void  shell_launch(int app);
void  shell_focus_changed(void);
void  dock_icon_rect(int app, int *x, int *y, int *size);
int   ui_locked(void);
const char *app_name_of_focus(void);
/* ── Settings (settings.c) ─────────────────────────────────────────────── */
extern int  g_clock_24h, g_clock_date;
extern char g_wallpaper[64];
void settings_init(void);
void settings_tick(void);
void settings_set_dark(int dark);
void settings_set_wallpaper(const char *name);
uint32_t settings_accent(void);

/* ── Misc helpers ──────────────────────────────────────────────────────── */
void  wm_lock(void);
void  wm_unlock(void);
uint64_t wall_time(void);             /* seconds since epoch (local time) */
void  fmt_time(char *out, int with_date);
int   str_len(const char *s);
void  str_copy(char *d, const char *s, int max);
int   str_eq(const char *a, const char *b);
void  mem_zero(void *p, uint64_t n);
void  mem_copy(void *d, const void *s, uint64_t n);
static inline float ease_out(float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; float u = 1 - t; return 1 - u * u * u; }
static inline float ease_in_out(float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return t < .5f ? 4 * t * t * t : 1 - (-2 * t + 2) * (-2 * t + 2) * (-2 * t + 2) / 2; }
float anim_progress(const win_t *w);

extern void *kmalloc(uint64_t);
extern void  kfree(void *);
