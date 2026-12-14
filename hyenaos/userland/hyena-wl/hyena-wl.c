/* hyena-wl — Wayland compositor bridge for HyenaOS.
 *
 * Linux GUI programs speak Wayland; HyenaOS has its own window server
 * (/dev/wm).  hyena-wl is a Wayland compositor that runs as an ordinary
 * process and maps Wayland surfaces onto native HyenaOS windows:
 *
 *   wl_compositor/wl_surface   attach/damage/frame/commit, frame pacing
 *   wl_shm                     client buffers in shared memory (libwayland)
 *   wl_subcompositor           sub-surfaces, composited into their window
 *   xdg_wm_base                toplevels → windows; popups (menus) → borderless
 *                              popup windows placed next to their parent
 *   decorations                zxdg_decoration + org_kde_kwin_server_decoration:
 *                              apps that ask for it get the HyenaOS title bar;
 *                              apps that draw their own (GTK header bars) get a
 *                              frameless window and drive move/resize/min/max
 *   wl_seat                    pointer (with the app's cursor image) and
 *                              keyboard (XKB keymap; ⌘ acts as Ctrl, as on macOS)
 *   wl_data_device_manager     clipboard, mirrored with the system clipboard
 *                              (/dev/clipboard) so text moves to native apps
 *   wl_output                  the display
 *   X11                        Xwayland (rootless) and an X window manager:
 *                              X windows become HyenaOS windows (xwm.c)
 *
 * Each window keeps the last committed pixels of every surface in its tree;
 * a commit recomposes the window (premultiplied ARGB over the window colour,
 * or over transparency for shaped windows) into its /dev/wm buffer and
 * presents it.  Input read from each window's
 * /dev/wm descriptor is routed to the surface under the pointer.
 *
 * Built statically against libwayland-server (tools/build-wayland.sh). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <wayland-server.h>
#include "xdg-shell-server-protocol.h"
#include "xdg-decoration-unstable-v1-server-protocol.h"
#include "server-decoration-server-protocol.h"

/* ── /dev/wm (HyenaOS display protocol) ───────────────────────────────── */
#define WM_CREATE     0x5700u
#define WM_PRESENT    0x5701u
#define WM_SET_TITLE  0x5702u
#define WM_RESIZE     0x5703u
#define WM_SET_FLAGS  0x5704u
#define WM_GET_ID     0x5705u
#define WM_PLACE      0x5706u
#define WM_GRAB       0x5707u
#define WM_WINDOW_OP  0x5708u
#define WM_SET_CURSOR 0x5709u
#define WM_CREATE_EX  0x570Au
#define WM_SET_APP_ID 0x570Bu                    /* {pid, app_id[64]}: which application the window is */
#define WMF_FRAMELESS 1
#define WMF_POPUP     2
#define WMF_TRANSLUCENT 4                       /* premultiplied ARGB, blended by the WM */
#define WMF_FULLSCREEN 8                        /* at creation: open in full screen */
#define WMF_REPORT_MOVES 16                     /* MOVE events with the content origin */
#define WMF_BLUR      32                        /* translucent parts over a blurred backdrop */
#define CLIP_GEN      0x4301u
enum { EV_MOTION = 1, EV_BUTTON = 2, EV_KEY = 3, EV_CLOSE = 4, EV_SCROLL = 5, EV_FOCUS = 6,
       EV_RESIZE = 7, EV_ENTER = 8, EV_LEAVE = 9, EV_RAWKEY = 10, EV_MOVE = 11 };
#define WIN_BG 0x00202022u

static struct wl_display *g_display;
static uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
static void logf_(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void logf_(const char *fmt, ...) {
    if (!getenv("HYENA_WL_DEBUG")) return;
    va_list ap; va_start(ap, fmt); fprintf(stderr, "hyena-wl: "); vfprintf(stderr, fmt, ap); va_end(ap);
}

/* ── surfaces and windows ──────────────────────────────────────────────── */
enum { ROLE_NONE, ROLE_TOPLEVEL, ROLE_POPUP, ROLE_SUB, ROLE_CURSOR, ROLE_XWAYLAND };

struct window;
struct xwin;
static int xwin_identity(struct xwin *xw, char *cls, int max);
static void window_send_app_id(struct window *w);
/* A wl_region: its add/subtract rectangles in order (input regions). */
struct rop { int32_t x, y, w, h; int add; };
struct region { struct rop *ops; int n; };

struct surface {
    struct wl_resource *res;
    struct rop *in_ops; int in_n, in_set;       /* input region (in_set 0: the whole surface) */
    struct rop *pin_ops; int pin_n, pin_state;  /* pending: 0 unchanged, 1 a region, 2 the whole surface */
    struct wl_resource *pending_buffer; int pending_attach;
    struct wl_list pending_frames;              /* wl_callback links */
    uint32_t *pix; int pw, ph, alpha;           /* last committed content */
    int role;
    struct window *win;                         /* window whose root this is */
    struct surface *parent;                     /* subsurface parent */
    int sx, sy, pending_sx, pending_sy;         /* subsurface position */
    struct wl_list children, child_link;        /* subsurfaces */
    struct wl_resource *xdg_surface, *role_res; /* xdg_surface, xdg_toplevel/xdg_popup */
    int gx, gy, gw, gh, has_geom;               /* window geometry */
    int pgx, pgy, pgw, pgh, pending_geom;
    int configured, mapped;
    char title[64], app_id[64];
    int csd;                                    /* the client draws its decorations */
    int own_bar, own_bar_known;                 /* a toolkit that always draws its title bar (DTK) */
    int want_fullscreen;                        /* xdg_toplevel.set_fullscreen */
    /* popups */
    struct surface *popup_parent;               /* xdg parent (toplevel or popup) */
    struct window *owner;                       /* toplevel window it belongs to */
    int rel_x, rel_y, pop_w, pop_h;             /* placement relative to the parent */
    /* Objects whose user data is this surface.  A client that dies has its
     * resources destroyed in any order: when the surface goes first, these
     * are detached so their destructors do not touch freed memory. */
    struct wl_resource *sub_res, *deco_res, *kdeco_res;
    struct xwin *xw;                            /* the X window it shows (Xwayland) */
    struct wl_list link;                        /* g_surfaces */
};
static struct wl_list g_surfaces;

struct window {
    struct surface *root;
    int fd, id; uint32_t *buf; int bw, bh; size_t maplen;
    struct wl_event_source *src;
    int popup;                                  /* a menu window */
    struct window *owner;                       /* popup → its toplevel window */
    int focused, maximized, resizing, fullscreen;
    int translucent;                            /* composed with alpha (see window_flags) */
    unsigned flags_sent;
    struct wl_list link;
};
static struct wl_list g_windows;
static struct wl_list g_pending_frames;         /* committed callbacks awaiting done */

/* ── seat ──────────────────────────────────────────────────────────────── */
static struct wl_list g_pointers, g_keyboards, g_data_devices;   /* resource links */
static struct surface *g_ptr_focus, *g_kbd_focus;
static struct window *g_ptr_window;
static int g_keymap_fd = -1; static uint32_t g_keymap_size;
static uint32_t g_mods_depressed, g_mods_locked;
#define MOD_SHIFT (1u << 0)
#define MOD_LOCK  (1u << 1)
#define MOD_CTRL  (1u << 2)
#define MOD_ALT   (1u << 3)
#define MOD_LOGO  (1u << 6)
#define MOD_LVL3  (1u << 7)

static void pointer_set_focus(struct surface *s, int x, int y);
static void keyboard_set_focus(struct surface *s);
static void selection_send(struct wl_client *c);
static void popups_dismiss(struct window *owner);
static void commit_xwayland(struct surface *s);
static void xwm_surface_created(struct surface *s);
static void xwm_surface_destroyed(struct surface *s);
static struct wl_client *g_xwl_client;          /* Xwayland's connection (xwm.c) */
static void xwm_take_clipboard(void);           /* the system clipboard changed: X apps see it */

/* ── composition ───────────────────────────────────────────────────────── */
static inline uint32_t blend(uint32_t dst, uint32_t src) {   /* premultiplied ARGB over XRGB */
    uint32_t a = src >> 24;
    if (a == 255) return src & 0xFFFFFF;
    if (a == 0) return dst;
    uint32_t ia = 255 - a;
    uint32_t r = ((src >> 16) & 255) + (((dst >> 16) & 255) * ia + 127) / 255;
    uint32_t g = ((src >> 8) & 255) + (((dst >> 8) & 255) * ia + 127) / 255;
    uint32_t b = (src & 255) + ((dst & 255) * ia + 127) / 255;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    return (r << 16) | (g << 8) | b;
}
static inline uint32_t blend_premul(uint32_t dst, uint32_t src) {   /* both premultiplied */
    uint32_t a = src >> 24;
    if (a == 255) return src;
    uint32_t ia = 255 - a, out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        uint32_t c = ((src >> sh) & 255) + (((dst >> sh) & 255) * ia + 127) / 255;
        out |= (c > 255 ? 255 : c) << sh;
    }
    return out;
}
static void draw_pixels(struct window *w, struct surface *s, int ox, int oy) {
    if (!s->pix) return;
    for (int y = 0; y < s->ph; y++) {
        int dy = oy + y; if (dy < 0 || dy >= w->bh) continue;
        const uint32_t *sp = s->pix + (size_t)y * s->pw;
        uint32_t *dp = w->buf + (size_t)dy * w->bw;
        int x0 = ox < 0 ? -ox : 0, x1 = s->pw; if (ox + x1 > w->bw) x1 = w->bw - ox;
        if (w->translucent) {
            if (s->alpha) for (int x = x0; x < x1; x++) dp[ox + x] = blend_premul(dp[ox + x], sp[x]);
            else for (int x = x0; x < x1; x++) dp[ox + x] = sp[x] | 0xFF000000u;
        } else if (s->alpha) for (int x = x0; x < x1; x++) dp[ox + x] = blend(dp[ox + x], sp[x]);
        else for (int x = x0; x < x1; x++) dp[ox + x] = sp[x] & 0xFFFFFF;
    }
}
static void draw_tree(struct window *w, struct surface *s, int ox, int oy) {
    draw_pixels(w, s, ox, oy);
    struct surface *c;
    wl_list_for_each(c, &s->children, child_link) draw_tree(w, c, ox + c->sx, oy + c->sy);
}
static void window_apply_flags(struct window *w);
static void window_compose(struct window *w) {
    if (!w->buf || !w->root) return;
    window_apply_flags(w);
    uint32_t bg = w->translucent ? 0 : WIN_BG;
    for (int i = 0; i < w->bw * w->bh; i++) w->buf[i] = bg;
    struct surface *r = w->root;
    draw_tree(w, r, -(r->has_geom ? r->gx : 0), -(r->has_geom ? r->gy : 0));
    ioctl(w->fd, WM_PRESENT, 0);
}
static struct window *tree_window(struct surface *s) {
    while (s && !s->win && s->parent) s = s->parent;
    return s ? s->win : 0;
}

/* ── HyenaOS windows ───────────────────────────────────────────────────── */
static int on_wm_event(int fd, uint32_t mask, void *data);

static int window_map_buffer(struct window *w) {
    if (w->buf) munmap(w->buf, w->maplen);
    w->maplen = (size_t)w->bw * w->bh * 4;
    void *b = mmap(0, w->maplen, PROT_READ | PROT_WRITE, MAP_SHARED, w->fd, 0);
    w->buf = b == MAP_FAILED ? 0 : b;
    return w->buf ? 0 : -1;
}
/* A frameless window whose ARGB buffer is shown whole (no window geometry,
 * or one covering the entire buffer) is a shaped window, such as a clock
 * face or a splash screen: its transparent pixels must show the desktop.
 * When the geometry crops the buffer (GTK's shadow margins), the window gets
 * the WM's rounded frame and shadow instead of the client's. */
/* The client process behind a surface: Wayland credentials, or _NET_WM_PID. */
static pid_t surface_pid(struct surface *s) {
    if (s->xw) { char tmp[64]; return xwin_identity(s->xw, tmp, sizeof tmp); }
    pid_t pid = 0; uid_t u; gid_t g;
    if (s->res) wl_client_get_credentials(wl_resource_get_client(s->res), &pid, &u, &g);
    return pid;
}
/* deepin's DTK puts its own title bar (with its window buttons, the app
 * menu, tabs, a search field) inside every main window whatever the
 * decoration mode; with ours on top there would be two.  Such windows get no
 * frame from us: theirs is the title bar, and it moves/resizes the window
 * through the usual requests.  Detected from the libraries the process maps. */
static int surface_draws_own_bar(struct surface *s) {
    if (s->own_bar_known) return s->own_bar;
    pid_t pid = surface_pid(s);
    if (pid <= 0) return 0;
    s->own_bar_known = 1;
    char path[64]; snprintf(path, sizeof path, "/proc/%d/maps", (int)pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[512];
    while (fgets(line, sizeof line, f))
        if (strstr(line, "libdtk6widget") || strstr(line, "libdtkwidget") || strstr(line, "libdtk6declarative") ||
            strstr(line, "libdtkdeclarative")) { s->own_bar = 1; break; }
    fclose(f);
    return s->own_bar;
}
static unsigned window_flags(struct window *w) {
    struct surface *r = w->root;
    unsigned f = w->popup ? WMF_FRAMELESS | WMF_POPUP : (r && (r->csd || surface_draws_own_bar(r))) ? WMF_FRAMELESS : 0;
    int whole = r && (!r->has_geom || (r->gx <= 0 && r->gy <= 0 && r->gw >= r->pw && r->gh >= r->ph));
    if ((f & WMF_FRAMELESS) && r && r->alpha && whole) f |= WMF_TRANSLUCENT;
    /* DTK sidebars expect the backdrop blurred; not X11 windows (Wine's invisible
     * full-screen desktop window would blur the whole wallpaper) */
    if ((f & WMF_TRANSLUCENT) && !w->popup && r && !r->xw && (r->own_bar || r->csd)) f |= WMF_BLUR;
    if (r && r->xw && !w->popup) f |= WMF_REPORT_MOVES;   /* X keeps window positions in root coordinates */
    return f;
}
static void window_apply_flags(struct window *w) {
    unsigned f = window_flags(w);
    w->translucent = (f & WMF_TRANSLUCENT) != 0;
    if (w->fd >= 0 && f != w->flags_sent) { ioctl(w->fd, WM_SET_FLAGS, (unsigned long)f); w->flags_sent = f; }
}
static void window_place_popup(struct window *w) {
    struct surface *s = w->root;
    if (!w->popup || !s || !w->owner || w->owner->fd < 0) return;
    int x = s->rel_x, y = s->rel_y;                      /* relative to the parent's geometry */
    for (struct surface *p = s->popup_parent; p && p->role == ROLE_POPUP; p = p->popup_parent) { x += p->rel_x; y += p->rel_y; }
    int32_t place[3] = { w->owner->id, x, y };
    ioctl(w->fd, WM_PLACE, place);
}
/* Creates the native window, or resizes it, to bw×bh. */
static int window_ensure(struct window *w, int bw, int bh) {
    if (bw < 16) bw = 16;
    if (bh < 16) bh = 16;
    if (w->fd >= 0 && bw == w->bw && bh == w->bh) return 0;
    if (w->fd < 0) {
        int fd = open("/dev/wm", O_RDWR | O_CLOEXEC);
        if (fd < 0) return -1;
        /* flags at creation: a menu never takes focus, a CSD window never shows our bar */
        struct { uint32_t w, h, flags, pad; char title[64]; } cr = { (uint32_t)bw, (uint32_t)bh,
            window_flags(w) | (w->root && w->root->want_fullscreen && !w->popup ? WMF_FULLSCREEN : 0), 0, { 0 } };
        snprintf(cr.title, sizeof cr.title, "%s", w->root && w->root->title[0] ? w->root->title : "Wayland");
        if (ioctl(fd, WM_CREATE_EX, &cr) < 0) { close(fd); return -1; }
        w->fd = fd; w->bw = bw; w->bh = bh;
        w->id = ioctl(fd, WM_GET_ID, 0);
        window_send_app_id(w);
        uint32_t sz[2] = { (uint32_t)bw, (uint32_t)bh };
        ioctl(fd, WM_RESIZE, sz);                       /* opt in to RESIZE events */
        window_place_popup(w);
        w->src = wl_event_loop_add_fd(wl_display_get_event_loop(g_display), fd, WL_EVENT_READABLE, on_wm_event, w);
        return window_map_buffer(w);
    }
    uint32_t sz[2] = { (uint32_t)bw, (uint32_t)bh };
    int r = ioctl(w->fd, WM_RESIZE, sz);
    if (r < 0) return -1;
    if (r == 1) w->buf = 0;                             /* the kernel removed the old view */
    w->bw = bw; w->bh = bh;
    window_place_popup(w);
    return window_map_buffer(w);
}
/* Tells the window server which application a window belongs to, so the Dock
 * and the menu bar show it: the Wayland app_id (or X11 WM_CLASS) and the pid
 * of the client process. */
static void window_send_app_id(struct window *w) {
    if (!w || w->fd < 0 || w->popup || !w->root) return;
    struct { int32_t pid; char id[64]; } a; memset(&a, 0, sizeof a);
    if (w->root->xw) a.pid = xwin_identity(w->root->xw, a.id, sizeof a.id);
    else {
        pid_t pid = 0; uid_t u; gid_t g;
        if (w->root->res) wl_client_get_credentials(wl_resource_get_client(w->root->res), &pid, &u, &g);
        a.pid = pid; snprintf(a.id, sizeof a.id, "%s", w->root->app_id);
    }
    ioctl(w->fd, WM_SET_APP_ID, &a);
}
static struct window *window_new(struct surface *root) {
    struct window *w = calloc(1, sizeof *w);
    if (!w) return 0;
    w->fd = -1; w->id = -1; w->root = root; root->win = w;
    wl_list_insert(&g_windows, &w->link);
    return w;
}
static void window_destroy(struct window *w) {
    if (!w) return;
    if (!w->popup) popups_dismiss(w);                    /* its menus close with it */
    struct window *o;
    wl_list_for_each(o, &g_windows, link) if (o->owner == w) o->owner = 0;
    struct surface *sf;                                  /* popups not mapped yet, too */
    wl_list_for_each(sf, &g_surfaces, link) if (sf->owner == w) sf->owner = 0;
    if (g_ptr_window == w) g_ptr_window = 0;
    if (w->src) wl_event_source_remove(w->src);
    if (w->buf) munmap(w->buf, w->maplen);
    if (w->fd >= 0) close(w->fd);
    if (w->root) { w->root->win = 0; w->root->mapped = 0; }
    wl_list_remove(&w->link);
    free(w);
}

/* ── configure ─────────────────────────────────────────────────────────── */
static void toplevel_configure(struct surface *s, int w, int h) {
    if (!s->role_res || !s->xdg_surface) return;
    struct wl_array states; wl_array_init(&states);
    struct window *win = s->win;
    #define STATE(v) do { uint32_t *st_ = wl_array_add(&states, 4); if (st_) *st_ = (v); } while (0)
    if (win && win->focused) STATE(XDG_TOPLEVEL_STATE_ACTIVATED);
    if (win && win->maximized) STATE(XDG_TOPLEVEL_STATE_MAXIMIZED);
    if (win ? win->fullscreen : s->want_fullscreen) STATE(XDG_TOPLEVEL_STATE_FULLSCREEN);
    if (win && win->resizing) STATE(XDG_TOPLEVEL_STATE_RESIZING);
    #undef STATE
    xdg_toplevel_send_configure(s->role_res, w, h, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(s->xdg_surface, wl_display_next_serial(g_display));
}

/* ── frame pacing ──────────────────────────────────────────────────────── */
static struct wl_event_source *g_frame_timer;
static int frame_tick(void *data) {
    (void)data;
    uint32_t t = now_ms();
    struct wl_resource *cb, *tmp;
    wl_resource_for_each_safe(cb, tmp, &g_pending_frames) { wl_callback_send_done(cb, t); wl_resource_destroy(cb); }
    return 0;
}

/* ── buffer → surface store ────────────────────────────────────────────── */
static void surface_take_buffer(struct surface *s, struct wl_resource *buffer) {
    struct wl_shm_buffer *b = wl_shm_buffer_get(buffer);
    if (!b) { wl_buffer_send_release(buffer); return; }           /* no GPU buffers */
    int w = wl_shm_buffer_get_width(b), h = wl_shm_buffer_get_height(b);
    int stride = wl_shm_buffer_get_stride(b);
    uint32_t fmt = wl_shm_buffer_get_format(b);
    if (w != s->pw || h != s->ph || !s->pix) {
        free(s->pix);
        s->pix = malloc((size_t)w * h * 4);
        s->pw = s->pix ? w : 0; s->ph = s->pix ? h : 0;
    }
    if (s->pix) {
        wl_shm_buffer_begin_access(b);
        const uint8_t *src = wl_shm_buffer_get_data(b);
        for (int y = 0; y < h; y++) memcpy(s->pix + (size_t)y * w, src + (size_t)y * stride, (size_t)w * 4);
        wl_shm_buffer_end_access(b);
        s->alpha = fmt == WL_SHM_FORMAT_ARGB8888;
    }
    wl_buffer_send_release(buffer);
}

/* ── cursor ────────────────────────────────────────────────────────────── */
static struct surface *g_cursor_surf; static int g_cursor_hx, g_cursor_hy;
static void cursor_upload(struct window *w, struct surface *cs, int hx, int hy, int hidden) {
    if (!w || w->fd < 0) return;
    struct { int32_t w, h, hx, hy, hidden, pad; const uint32_t *px; } c = { 0, 0, hx, hy, hidden, 0, 0 };
    if (cs && cs->pix && cs->pw <= 128 && cs->ph <= 128) { c.w = cs->pw; c.h = cs->ph; c.px = cs->pix; }
    ioctl(w->fd, WM_SET_CURSOR, &c);
}

/* ── wl_surface ────────────────────────────────────────────────────────── */
static void surface_destroy_req(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void surface_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buffer, int32_t x, int32_t y) {
    (void)c; (void)x; (void)y;
    struct surface *s = wl_resource_get_user_data(r);
    s->pending_buffer = buffer; s->pending_attach = 1;
}
static void surface_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)r; (void)x; (void)y; (void)w; (void)h;
}
static void callback_unlink(struct wl_resource *r) { wl_list_remove(wl_resource_get_link(r)); }
static void surface_frame(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
    if (!cb) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(cb, NULL, NULL, callback_unlink);
    wl_list_insert(s->pending_frames.prev, wl_resource_get_link(cb));
}
static void surface_set_opaque_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region) { (void)c; (void)r; (void)region; }
/* The input region: where the surface takes pointer events.  Firefox covers its
 * window with a rendering subsurface that has an empty one, so that the events
 * go to the window's own surface. */
static void surface_set_input_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    free(s->pin_ops); s->pin_ops = 0; s->pin_n = 0;
    struct region *rg = region ? wl_resource_get_user_data(region) : 0;
    if (!rg) { s->pin_state = 2; return; }
    s->pin_state = 1;
    if (rg->n && (s->pin_ops = malloc(sizeof(struct rop) * (size_t)rg->n))) {
        memcpy(s->pin_ops, rg->ops, sizeof(struct rop) * (size_t)rg->n); s->pin_n = rg->n;
    }
}
static int surface_accepts_input(struct surface *s, int x, int y) {
    if (!s->in_set) return 1;
    int inside = 0;
    for (int i = 0; i < s->in_n; i++) {
        const struct rop *o = &s->in_ops[i];
        int in = x >= o->x && y >= o->y && x < o->x + o->w && y < o->y + o->h;
        if (o->add) inside |= in; else if (in) inside = 0;
    }
    return inside;
}

#define SCREEN_W 1920                            /* the display (wl_output's mode) */
#define SCREEN_H 1080
static void commit_toplevel(struct surface *s) {
    if (!s->configured) {                                                               /* initial commit */
        s->configured = 1;
        if (s->want_fullscreen) toplevel_configure(s, SCREEN_W, SCREEN_H);
        else toplevel_configure(s, 0, 0);
        return;
    }
    if (!s->pix) { if (s->win) window_destroy(s->win); return; }                      /* unmapped */
    struct window *w = s->win ? s->win : window_new(s);
    if (!w) return;
    int bw = s->has_geom ? s->gw : s->pw, bh = s->has_geom ? s->gh : s->ph;
    int fresh = w->fd < 0;
    if (window_ensure(w, bw, bh) < 0) { logf_("cannot create a %dx%d window\n", bw, bh); return; }
    if (fresh && s->want_fullscreen) { w->fullscreen = 1; ioctl(w->fd, WM_WINDOW_OP, 3ul); }   /* asked before it existed */
    s->mapped = 1; w->resizing = 0;
    window_compose(w);
}
static void commit_popup(struct surface *s) {
    if (!s->configured) {
        s->configured = 1;
        xdg_popup_send_configure(s->role_res, s->rel_x, s->rel_y, s->pop_w, s->pop_h);
        xdg_surface_send_configure(s->xdg_surface, wl_display_next_serial(g_display));
        return;
    }
    if (!s->pix) { if (s->win) window_destroy(s->win); return; }
    if (!s->owner) return;                               /* parent window already gone */
    struct window *w = s->win;
    if (!w) { w = window_new(s); if (!w) return; w->popup = 1; w->owner = s->owner; }
    int bw = s->has_geom ? s->gw : s->pw, bh = s->has_geom ? s->gh : s->ph;
    if (window_ensure(w, bw, bh) < 0) return;
    s->mapped = 1;
    window_compose(w);
}
static void surface_commit(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s->pin_state) {                                 /* the input region, double-buffered */
        free(s->in_ops);
        s->in_ops = s->pin_ops; s->in_n = s->pin_n; s->in_set = s->pin_state == 1;
        s->pin_ops = 0; s->pin_n = 0; s->pin_state = 0;
    }
    struct wl_resource *cb, *tmp;                       /* frame callbacks fire on the next tick */
    wl_resource_for_each_safe(cb, tmp, &s->pending_frames) {
        wl_list_remove(wl_resource_get_link(cb));
        wl_list_insert(g_pending_frames.prev, wl_resource_get_link(cb));
    }
    if (!wl_list_empty(&g_pending_frames)) wl_event_source_timer_update(g_frame_timer, 16);

    if (s->pending_geom) { s->gx = s->pgx; s->gy = s->pgy; s->gw = s->pgw; s->gh = s->pgh; s->has_geom = s->gw > 0 && s->gh > 0; s->pending_geom = 0; }
    if (s->role == ROLE_SUB) { s->sx = s->pending_sx; s->sy = s->pending_sy; }
    if (s->pending_attach) {
        if (s->pending_buffer) surface_take_buffer(s, s->pending_buffer);
        else { free(s->pix); s->pix = 0; s->pw = s->ph = 0; }
    }
    s->pending_attach = 0; s->pending_buffer = NULL;

    switch (s->role) {
    case ROLE_TOPLEVEL: commit_toplevel(s); return;
    case ROLE_POPUP:    commit_popup(s); return;
    case ROLE_XWAYLAND: commit_xwayland(s); return;
    case ROLE_CURSOR:
        if (s == g_cursor_surf) cursor_upload(g_ptr_window, s, g_cursor_hx, g_cursor_hy, 0);
        return;
    }
    struct window *w = tree_window(s);                   /* a subsurface changed */
    if (w && w->root && w->root->mapped) window_compose(w);
}
static void surface_set_buffer_transform(struct wl_client *c, struct wl_resource *r, int32_t t) { (void)c; (void)r; (void)t; }
static void surface_set_buffer_scale(struct wl_client *c, struct wl_resource *r, int32_t s) { (void)c; (void)r; (void)s; }
static void surface_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) { (void)c; (void)r; (void)x; (void)y; }
static const struct wl_surface_interface surface_impl = {
    surface_destroy_req, surface_attach, surface_damage, surface_frame,
    surface_set_opaque_region, surface_set_input_region, surface_commit,
    surface_set_buffer_transform, surface_set_buffer_scale, surface_damage, surface_offset,
};
static void surface_resource_destroy(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *roles[] = { s->sub_res, s->xdg_surface, s->role_res, s->deco_res, s->kdeco_res };
    for (unsigned i = 0; i < sizeof roles / sizeof *roles; i++) if (roles[i]) wl_resource_set_user_data(roles[i], NULL);
    wl_list_remove(&s->link);
    xwm_surface_destroyed(s);
    free(s->in_ops); free(s->pin_ops); s->in_ops = s->pin_ops = 0;
    if (g_ptr_focus == s) g_ptr_focus = 0;
    if (g_kbd_focus == s) g_kbd_focus = 0;
    if (g_cursor_surf == s) g_cursor_surf = 0;
    struct wl_resource *cb, *tmp;
    wl_resource_for_each_safe(cb, tmp, &s->pending_frames) wl_resource_destroy(cb);
    struct surface *ch, *t2;
    wl_list_for_each_safe(ch, t2, &s->children, child_link) { wl_list_remove(&ch->child_link); wl_list_init(&ch->child_link); ch->parent = 0; }
    struct window *pw = s->parent ? tree_window(s) : 0;
    if (s->parent) { wl_list_remove(&s->child_link); wl_list_init(&s->child_link); }
    struct window *o;                                    /* popups of this surface lose their parent */
    wl_list_for_each(o, &g_windows, link) if (o->root && o->root->popup_parent == s) o->root->popup_parent = 0;
    if (s->win) window_destroy(s->win);
    free(s->pix);
    free(s);
    if (pw && pw->root && pw->root->mapped) window_compose(pw);
}

/* ── wl_region (used for input regions; opaque regions are ignored) ───── */
static void region_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void region_free(struct wl_resource *r) {
    struct region *rg = wl_resource_get_user_data(r);
    if (rg) { free(rg->ops); free(rg); }
}
static void region_push(struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h, int add) {
    struct region *rg = wl_resource_get_user_data(r);
    if (!rg || w <= 0 || h <= 0 || rg->n >= 4096) return;
    struct rop *n = realloc(rg->ops, sizeof(struct rop) * (size_t)(rg->n + 1));
    if (!n) return;
    rg->ops = n; rg->ops[rg->n++] = (struct rop){ x, y, w, h, add };
}
static void region_add(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c; region_push(r, x, y, w, h, 1); }
static void region_subtract(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c; region_push(r, x, y, w, h, 0); }
static const struct wl_region_interface region_impl = { region_destroy, region_add, region_subtract };

/* ── wl_compositor ─────────────────────────────────────────────────────── */
static void compositor_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct surface *s = calloc(1, sizeof *s);
    if (!s) { wl_client_post_no_memory(c); return; }
    s->res = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    if (!s->res) { free(s); wl_client_post_no_memory(c); return; }
    s->csd = 1;                                          /* until the client asks for server-side */
    wl_list_init(&s->pending_frames); wl_list_init(&s->children); wl_list_init(&s->child_link);
    wl_list_insert(&g_surfaces, &s->link);
    if (c == g_xwl_client) { s->csd = 0; xwm_surface_created(s); }  /* an X window's surface */
    wl_resource_set_implementation(s->res, &surface_impl, s, surface_resource_destroy);
}
static void compositor_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *rg = wl_resource_create(c, &wl_region_interface, wl_resource_get_version(r), id);
    if (!rg) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(rg, &region_impl, calloc(1, sizeof(struct region)), region_free);
}
static const struct wl_compositor_interface compositor_impl = { compositor_create_surface, compositor_create_region };
static void bind_compositor(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wl_compositor_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &compositor_impl, NULL, NULL);
}

/* ── wl_subcompositor ──────────────────────────────────────────────────── */
static void sub_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void sub_set_position(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
    (void)c; struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->pending_sx = x; s->pending_sy = y; }
}
static void sub_place(struct wl_client *c, struct wl_resource *r, struct wl_resource *sib) { (void)c; (void)r; (void)sib; }
static void sub_sync(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static const struct wl_subsurface_interface subsurface_impl = { sub_destroy, sub_set_position, sub_place, sub_place, sub_sync, sub_sync };
static void subsurface_resource_destroy(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->sub_res = 0;
    if (s->parent) {
        struct window *w = tree_window(s->parent);
        wl_list_remove(&s->child_link); wl_list_init(&s->child_link); s->parent = 0;
        if (w && w->root && w->root->mapped) window_compose(w);
    }
    s->role = ROLE_NONE;
}
static void subcomp_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void subcomp_get_subsurface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf, struct wl_resource *parent) {
    struct surface *s = wl_resource_get_user_data(surf), *p = wl_resource_get_user_data(parent);
    struct wl_resource *sr = wl_resource_create(c, &wl_subsurface_interface, wl_resource_get_version(r), id);
    if (!sr) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(sr, &subsurface_impl, s, subsurface_resource_destroy);
    s->role = ROLE_SUB; s->parent = p; s->sub_res = sr;
    wl_list_insert(p->children.prev, &s->child_link);
}
static const struct wl_subcompositor_interface subcompositor_impl = { subcomp_destroy, subcomp_get_subsurface };
static void bind_subcompositor(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wl_subcompositor_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &subcompositor_impl, NULL, NULL);
}

/* ── xdg_positioner ────────────────────────────────────────────────────── */
struct positioner { int w, h, ax, ay, aw, ah, anchor, gravity, ox, oy; };
static void pos_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c; struct positioner *p = wl_resource_get_user_data(r); p->w = w; p->h = h; }
static void pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c; struct positioner *p = wl_resource_get_user_data(r); p->ax = x; p->ay = y; p->aw = w; p->ah = h; }
static void pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) { (void)c; ((struct positioner *)wl_resource_get_user_data(r))->anchor = (int)a; }
static void pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g) { (void)c; ((struct positioner *)wl_resource_get_user_data(r))->gravity = (int)g; }
static void pos_set_constraint(struct wl_client *c, struct wl_resource *r, uint32_t v) { (void)c; (void)r; (void)v; }
static void pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) { (void)c; struct positioner *p = wl_resource_get_user_data(r); p->ox = x; p->oy = y; }
static void pos_set_reactive(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void pos_set_parent_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c; (void)r; (void)w; (void)h; }
static void pos_set_parent_configure(struct wl_client *c, struct wl_resource *r, uint32_t s) { (void)c; (void)r; (void)s; }
static const struct xdg_positioner_interface positioner_impl = {
    pos_destroy, pos_set_size, pos_set_anchor_rect, pos_set_anchor, pos_set_gravity, pos_set_constraint,
    pos_set_offset, pos_set_reactive, pos_set_parent_size, pos_set_parent_configure,
};
static void positioner_free(struct wl_resource *r) { free(wl_resource_get_user_data(r)); }
/* Popup position relative to the parent's window geometry (xdg-shell rules;
 * the window server keeps the resulting window on screen). */
static void positioner_place(const struct positioner *p, int *x, int *y) {
    int px = p->ax + p->aw / 2, py = p->ay + p->ah / 2;
    switch (p->anchor) {
    case XDG_POSITIONER_ANCHOR_TOP: py = p->ay; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM: py = p->ay + p->ah; break;
    case XDG_POSITIONER_ANCHOR_LEFT: px = p->ax; break;
    case XDG_POSITIONER_ANCHOR_RIGHT: px = p->ax + p->aw; break;
    case XDG_POSITIONER_ANCHOR_TOP_LEFT: px = p->ax; py = p->ay; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM_LEFT: px = p->ax; py = p->ay + p->ah; break;
    case XDG_POSITIONER_ANCHOR_TOP_RIGHT: px = p->ax + p->aw; py = p->ay; break;
    case XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT: px = p->ax + p->aw; py = p->ay + p->ah; break;
    }
    int gx = px - p->w / 2, gy = py - p->h / 2;
    switch (p->gravity) {
    case XDG_POSITIONER_GRAVITY_TOP: gy = py - p->h; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM: gy = py; break;
    case XDG_POSITIONER_GRAVITY_LEFT: gx = px - p->w; break;
    case XDG_POSITIONER_GRAVITY_RIGHT: gx = px; break;
    case XDG_POSITIONER_GRAVITY_TOP_LEFT: gx = px - p->w; gy = py - p->h; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM_LEFT: gx = px - p->w; gy = py; break;
    case XDG_POSITIONER_GRAVITY_TOP_RIGHT: gx = px; gy = py - p->h; break;
    case XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT: gx = px; gy = py; break;
    }
    *x = gx + p->ox; *y = gy + p->oy;
}

/* ── xdg_toplevel ──────────────────────────────────────────────────────── */
/* user data of an xdg_toplevel resource: its surface */
static void tl_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void tl_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) { (void)c; (void)r; (void)p; }
static void tl_set_title(struct wl_client *c, struct wl_resource *r, const char *title) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    snprintf(s->title, sizeof s->title, "%s", title);
    if (s->win && s->win->fd >= 0) { char buf[64]; snprintf(buf, sizeof buf, "%s", title); ioctl(s->win->fd, WM_SET_TITLE, buf); }
}
static void tl_set_app_id(struct wl_client *c, struct wl_resource *r, const char *id) {
    (void)c; struct surface *s = wl_resource_get_user_data(r);
    if (s) snprintf(s->app_id, sizeof s->app_id, "%s", id);
    if (s && s->win) window_send_app_id(s->win);
}
static void tl_show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial, int32_t x, int32_t y) { (void)c; (void)r; (void)seat; (void)serial; (void)x; (void)y; }
static void tl_op(struct wl_resource *r, unsigned req, unsigned long arg) {
    struct surface *s = wl_resource_get_user_data(r);
    if (s && s->win && s->win->fd >= 0) ioctl(s->win->fd, req, arg);
}
/* client-side title bars ask the window server to move/resize the window */
static void tl_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial) { (void)c; (void)seat; (void)serial; tl_op(r, WM_GRAB, 0); }
static void tl_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial, uint32_t edges) { (void)c; (void)seat; (void)serial; tl_op(r, WM_GRAB, edges ? edges : 0); }
static void tl_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) { (void)c; (void)r; (void)w; (void)h; }
static void tl_set_maximized(struct wl_client *c, struct wl_resource *r) { (void)c; tl_op(r, WM_WINDOW_OP, 1); }
static void tl_unset_maximized(struct wl_client *c, struct wl_resource *r) { (void)c; tl_op(r, WM_WINDOW_OP, 2); }
static void tl_set_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) {
    (void)c; (void)o;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->want_fullscreen = 1;
    if (s->win && s->win->fd >= 0) tl_op(r, WM_WINDOW_OP, 3);
    else if (s->configured) toplevel_configure(s, SCREEN_W, SCREEN_H);
}
static void tl_unset_fullscreen(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->want_fullscreen = 0;
    if (s->win && s->win->fd >= 0) tl_op(r, WM_WINDOW_OP, 4);
}
static void tl_set_minimized(struct wl_client *c, struct wl_resource *r) { (void)c; tl_op(r, WM_WINDOW_OP, 0); }
static const struct xdg_toplevel_interface toplevel_impl = {
    tl_destroy, tl_set_parent, tl_set_title, tl_set_app_id, tl_show_menu, tl_move, tl_resize,
    tl_set_size, tl_set_size, tl_set_maximized, tl_unset_maximized, tl_set_fullscreen, tl_unset_fullscreen, tl_set_minimized,
};
static void toplevel_resource_destroy(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->role_res = 0;
    if (s->win) window_destroy(s->win);
}

/* ── xdg_popup ─────────────────────────────────────────────────────────── */
static void popups_dismiss(struct window *owner) {
    struct window *w, *tmp;
    wl_list_for_each_safe(w, tmp, &g_windows, link)
        if (w->popup && w->owner == owner && w->root && w->root->role_res) xdg_popup_send_popup_done(w->root->role_res);
}
static void popup_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t serial) {
    (void)c; (void)seat; (void)serial;
    struct surface *s = wl_resource_get_user_data(r);
    if (s) keyboard_set_focus(s);                        /* menus take the keyboard */
}
static void popup_reposition(struct wl_client *c, struct wl_resource *r, struct wl_resource *pos, uint32_t token) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    struct positioner *p = wl_resource_get_user_data(pos);
    if (!s || !p) return;
    positioner_place(p, &s->rel_x, &s->rel_y); s->pop_w = p->w; s->pop_h = p->h;
    if (wl_resource_get_version(r) >= 3) xdg_popup_send_repositioned(r, token);
    xdg_popup_send_configure(r, s->rel_x, s->rel_y, p->w, p->h);
    xdg_surface_send_configure(s->xdg_surface, wl_display_next_serial(g_display));
    if (s->win) window_place_popup(s->win);
}
static const struct xdg_popup_interface popup_impl = { popup_destroy, popup_grab, popup_reposition };
static void popup_resource_destroy(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    struct window *owner = s->owner;
    s->role_res = 0;
    if (s->win) window_destroy(s->win);
    if (g_kbd_focus == s) keyboard_set_focus(owner ? owner->root : 0);
}

/* ── xdg_surface ───────────────────────────────────────────────────────── */
static void xs_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xs_get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) { wl_resource_post_error(r, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT, "surface destroyed"); return; }
    struct wl_resource *t = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(r), id);
    if (!t) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(t, &toplevel_impl, s, toplevel_resource_destroy);
    s->role = ROLE_TOPLEVEL; s->role_res = t;
    if (wl_resource_get_version(t) >= 5) {                /* what our window server can do */
        struct wl_array caps; wl_array_init(&caps);
        uint32_t *v;
        if ((v = wl_array_add(&caps, 4))) *v = XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE;
        if ((v = wl_array_add(&caps, 4))) *v = XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE;
        xdg_toplevel_send_wm_capabilities(t, &caps);
        wl_array_release(&caps);
    }
}
static void xs_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *parent_xs, struct wl_resource *pos) {
    struct surface *s = wl_resource_get_user_data(r);
    if (!s) { wl_resource_post_error(r, XDG_SURFACE_ERROR_DEFUNCT_ROLE_OBJECT, "surface destroyed"); return; }
    struct wl_resource *p = wl_resource_create(c, &xdg_popup_interface, wl_resource_get_version(r), id);
    if (!p) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(p, &popup_impl, s, popup_resource_destroy);
    s->role = ROLE_POPUP; s->role_res = p;
    struct surface *par = parent_xs ? wl_resource_get_user_data(parent_xs) : 0;
    s->popup_parent = par;
    s->owner = par ? (par->role == ROLE_POPUP ? par->owner : par->win) : 0;
    struct positioner *ps = wl_resource_get_user_data(pos);
    if (ps) { positioner_place(ps, &s->rel_x, &s->rel_y); s->pop_w = ps->w; s->pop_h = ps->h; }
}
static void xs_set_geometry(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; struct surface *s = wl_resource_get_user_data(r);
    if (!s) return;
    s->pgx = x; s->pgy = y; s->pgw = w; s->pgh = h; s->pending_geom = 1;
}
static void xs_ack(struct wl_client *c, struct wl_resource *r, uint32_t serial) { (void)c; (void)r; (void)serial; }
static const struct xdg_surface_interface xdg_surface_impl = { xs_destroy, xs_get_toplevel, xs_get_popup, xs_set_geometry, xs_ack };
static void xdg_surface_resource_destroy(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    if (s && s->xdg_surface == r) s->xdg_surface = 0;
}

/* ── xdg_wm_base ───────────────────────────────────────────────────────── */
static void wmb_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void wmb_create_positioner(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct positioner *p = calloc(1, sizeof *p);
    struct wl_resource *pr = p ? wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(r), id) : 0;
    if (!pr) { free(p); wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(pr, &positioner_impl, p, positioner_free);
}
static void wmb_get_xdg_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf) {
    struct surface *s = wl_resource_get_user_data(surf);
    struct wl_resource *xs = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
    if (!xs) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(xs, &xdg_surface_impl, s, xdg_surface_resource_destroy);
    s->xdg_surface = xs;
}
static void wmb_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial) { (void)c; (void)r; (void)serial; }
static const struct xdg_wm_base_interface wm_base_impl = { wmb_destroy, wmb_create_positioner, wmb_get_xdg_surface, wmb_pong };
static void bind_wm_base(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &xdg_wm_base_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &wm_base_impl, NULL, NULL);
}

/* ── decorations ───────────────────────────────────────────────────────── */
static void set_csd(struct surface *s, int csd) {
    if (!s || s->csd == csd) return;
    s->csd = csd;
    if (s->win) window_apply_flags(s->win);
}
/* xdg-decoration: server-side unless the client insists on drawing its own */
/* the client dropping its decoration object goes back to drawing its own (as the
 * protocol says): Qt does it for windows that become frameless (DTK's) */
static void deco_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    if (s) { s->deco_res = 0; set_csd(s, 1); }
    wl_resource_destroy(r);
}
static void deco_resource_destroy(struct wl_resource *r) { struct surface *s = wl_resource_get_user_data(r); if (s) s->deco_res = 0; }
static void kdeco_resource_destroy(struct wl_resource *r) { struct surface *s = wl_resource_get_user_data(r); if (s) s->kdeco_res = 0; }
static void deco_set_mode(struct wl_client *c, struct wl_resource *r, uint32_t m) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    set_csd(s, m == ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    zxdg_toplevel_decoration_v1_send_configure(r, s && s->csd ? ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE : ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static void deco_unset_mode(struct wl_client *c, struct wl_resource *r) { deco_set_mode(c, r, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE); }
static const struct zxdg_toplevel_decoration_v1_interface deco_impl = { deco_destroy, deco_set_mode, deco_unset_mode };
static void decoman_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void decoman_get(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *tl) {
    struct surface *s = tl ? wl_resource_get_user_data(tl) : 0;
    struct wl_resource *d = wl_resource_create(c, &zxdg_toplevel_decoration_v1_interface, wl_resource_get_version(r), id);
    if (!d) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(d, &deco_impl, s, deco_resource_destroy);
    if (s) s->deco_res = d;
    set_csd(s, 0);
    zxdg_toplevel_decoration_v1_send_configure(d, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
}
static const struct zxdg_decoration_manager_v1_interface decoman_impl = { decoman_destroy, decoman_get };
static void bind_decoman(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &zxdg_decoration_manager_v1_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &decoman_impl, NULL, NULL);
}
/* KDE server-decoration (used by GTK 3): Server mode = our title bar */
static void kdeco_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void kdeco_request_mode(struct wl_client *c, struct wl_resource *r, uint32_t m) {
    (void)c;
    struct surface *s = wl_resource_get_user_data(r);
    set_csd(s, m != ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER);
    org_kde_kwin_server_decoration_send_mode(r, m);
}
static const struct org_kde_kwin_server_decoration_interface kdeco_impl = { kdeco_release, kdeco_request_mode };
static void kdecoman_create(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surf) {
    struct surface *s = wl_resource_get_user_data(surf);
    struct wl_resource *d = wl_resource_create(c, &org_kde_kwin_server_decoration_interface, wl_resource_get_version(r), id);
    if (!d) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(d, &kdeco_impl, s, kdeco_resource_destroy);
    if (s) s->kdeco_res = d;
    set_csd(s, 0);
    org_kde_kwin_server_decoration_send_mode(d, ORG_KDE_KWIN_SERVER_DECORATION_MODE_SERVER);
}
static const struct org_kde_kwin_server_decoration_manager_interface kdecoman_impl = { kdecoman_create };
static void bind_kdecoman(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &org_kde_kwin_server_decoration_manager_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &kdecoman_impl, NULL, NULL);
    org_kde_kwin_server_decoration_manager_send_default_mode(r, ORG_KDE_KWIN_SERVER_DECORATION_MANAGER_MODE_SERVER);
}

/* ── wl_output ─────────────────────────────────────────────────────────── */
static void output_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_output_interface output_impl = { output_release };
static void bind_output(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wl_output_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &output_impl, NULL, NULL);
    wl_output_send_geometry(r, 0, 0, 527, 296, WL_OUTPUT_SUBPIXEL_UNKNOWN, "HyenaOS", "Display", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, 1920, 1080, 60000);
    if (version >= 2) wl_output_send_scale(r, 1);
    if (version >= 4) { wl_output_send_name(r, "HYENA-1"); wl_output_send_description(r, "HyenaOS display"); }
    if (version >= 2) wl_output_send_done(r);
}

/* ── clipboard ─────────────────────────────────────────────────────────── *
 * The current selection is either a Wayland data source or the system
 * clipboard (/dev/clipboard, where native apps copy).  Text selections set
 * by Wayland apps are copied into the system clipboard as well. */
struct source { struct wl_resource *res; char mime[16][64]; int nmime; };
static struct source *g_sel;                    /* NULL: the system clipboard */
static uint32_t g_clip_gen;                     /* generation we last mirrored */
static int g_clip_fd = -1;
static const char *text_mimes[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "TEXT", "STRING" };

static void src_offer(struct wl_client *c, struct wl_resource *r, const char *mime) {
    (void)c; struct source *s = wl_resource_get_user_data(r);
    if (s->nmime < 16) snprintf(s->mime[s->nmime++], 64, "%s", mime);
}
static void src_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void src_actions(struct wl_client *c, struct wl_resource *r, uint32_t a) { (void)c; (void)r; (void)a; }
static const struct wl_data_source_interface data_source_impl = { src_offer, src_destroy, src_actions };
static void source_free(struct wl_resource *r) {
    struct source *s = wl_resource_get_user_data(r);
    if (g_sel == s) g_sel = 0;                          /* its text stays in the system clipboard */
    free(s);
}
static uint32_t clip_generation(void) { uint32_t g = 0; if (g_clip_fd >= 0) ioctl(g_clip_fd, CLIP_GEN, &g); return g; }

/* text from a Wayland source flows into /dev/clipboard */
struct export { int fd; char *buf; size_t len, cap; struct wl_event_source *src; };
static int export_read(int fd, uint32_t mask, void *data) {
    struct export *e = data;
    for (;;) {
        if (e->len == e->cap) { size_t nc = e->cap ? e->cap * 2 : 4096; char *nb = realloc(e->buf, nc); if (!nb) break; e->buf = nb; e->cap = nc; }
        ssize_t n = read(fd, e->buf + e->len, e->cap - e->len);
        if (n > 0) { e->len += (size_t)n; continue; }
        if (n < 0 && errno == EAGAIN && !(mask & WL_EVENT_HANGUP)) return 0;
        break;
    }
    int out = open("/dev/clipboard", O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (out >= 0) { if (e->len) write(out, e->buf, e->len); close(out); }
    g_clip_gen = clip_generation();                     /* our own change, not a native copy */
    xwm_take_clipboard();
    wl_event_source_remove(e->src); close(fd); free(e->buf); free(e);
    return 0;
}
static void selection_export(struct source *s) {
    const char *mime = 0;
    for (int i = 0; i < s->nmime && !mime; i++)
        for (unsigned k = 0; k < sizeof text_mimes / sizeof *text_mimes; k++) if (!strcmp(s->mime[i], text_mimes[k])) { mime = s->mime[i]; break; }
    if (!mime) return;
    int p[2]; if (pipe2(p, O_CLOEXEC | O_NONBLOCK) < 0) return;
    struct export *e = calloc(1, sizeof *e);
    if (!e) { close(p[0]); close(p[1]); return; }
    e->fd = p[0];
    e->src = wl_event_loop_add_fd(wl_display_get_event_loop(g_display), p[0], WL_EVENT_READABLE, export_read, e);
    wl_data_source_send_send(s->res, mime, p[1]);
    close(p[1]);
}

/* data offers: user data = the source (or NULL for the system clipboard) */
static void offer_accept(struct wl_client *c, struct wl_resource *r, uint32_t serial, const char *m) { (void)c; (void)r; (void)serial; (void)m; }
static void offer_receive(struct wl_client *c, struct wl_resource *r, const char *mime, int32_t fd) {
    (void)c;
    struct source *s = wl_resource_get_user_data(r);
    if (s && s == g_sel) { wl_data_source_send_send(s->res, mime, fd); close(fd); return; }
    int in = open("/dev/clipboard", O_RDONLY | O_CLOEXEC);           /* native text */
    if (in >= 0) {
        char buf[4096]; ssize_t n;
        int fl = fcntl(fd, F_GETFL); fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
        while ((n = read(in, buf, sizeof buf)) > 0) if (write(fd, buf, (size_t)n) < 0) break;
        close(in);
    }
    close(fd);
}
static void offer_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void offer_finish(struct wl_client *c, struct wl_resource *r) { (void)c; (void)r; }
static void offer_actions(struct wl_client *c, struct wl_resource *r, uint32_t a, uint32_t p) { (void)c; (void)r; (void)a; (void)p; }
static const struct wl_data_offer_interface data_offer_impl = { offer_accept, offer_receive, offer_destroy, offer_finish, offer_actions };

/* Sends the current selection to every data device of client `c`. */
static void selection_send(struct wl_client *c) {
    if (!c) return;
    struct wl_resource *dev;
    wl_resource_for_each(dev, &g_data_devices) {
        if (wl_resource_get_client(dev) != c) continue;
        int native = !g_sel;
        if (native) {                                   /* empty system clipboard: no selection */
            struct stat st; int f = open("/dev/clipboard", O_RDONLY | O_CLOEXEC);
            int empty = f < 0 || fstat(f, &st) < 0 || st.st_size == 0;
            if (f >= 0) close(f);
            if (empty) { wl_data_device_send_selection(dev, NULL); continue; }
        }
        struct wl_resource *o = wl_resource_create(c, &wl_data_offer_interface, wl_resource_get_version(dev), 0);
        if (!o) continue;
        wl_resource_set_implementation(o, &data_offer_impl, g_sel, NULL);
        wl_data_device_send_data_offer(dev, o);
        if (native) for (unsigned k = 0; k < sizeof text_mimes / sizeof *text_mimes; k++) wl_data_offer_send_offer(o, text_mimes[k]);
        else for (int i = 0; i < g_sel->nmime; i++) wl_data_offer_send_offer(o, g_sel->mime[i]);
        wl_data_device_send_selection(dev, o);
    }
}
static struct wl_event_source *g_clip_timer;
static int clipboard_poll(void *data) {                 /* native copies (⌘C in Terminal) */
    (void)data;
    uint32_t g = clip_generation();
    if (g != g_clip_gen) {
        g_clip_gen = g;
        if (g_sel) { wl_data_source_send_cancelled(g_sel->res); g_sel = 0; }
        if (g_kbd_focus) selection_send(wl_resource_get_client(g_kbd_focus->res));
        xwm_take_clipboard();
        wl_display_flush_clients(g_display);
    }
    wl_event_source_timer_update(g_clip_timer, 400);
    return 0;
}

static void dd_start_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, struct wl_resource *o, struct wl_resource *i, uint32_t serial) { (void)c; (void)r; (void)s; (void)o; (void)i; (void)serial; }
static void dd_set_selection(struct wl_client *c, struct wl_resource *r, struct wl_resource *src, uint32_t serial) {
    (void)c; (void)r; (void)serial;
    struct source *s = src ? wl_resource_get_user_data(src) : 0;
    if (g_sel && g_sel != s) wl_data_source_send_cancelled(g_sel->res);
    g_sel = s;
    if (s) selection_export(s);
    if (g_kbd_focus) selection_send(wl_resource_get_client(g_kbd_focus->res));
}
static void dd_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_data_device_interface data_device_impl = { dd_start_drag, dd_set_selection, dd_release };
static void unlink_resource(struct wl_resource *r) { wl_list_remove(wl_resource_get_link(r)); }
static void ddm_create_source(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct source *s = calloc(1, sizeof *s);
    struct wl_resource *sr = s ? wl_resource_create(c, &wl_data_source_interface, wl_resource_get_version(r), id) : 0;
    if (!sr) { free(s); wl_client_post_no_memory(c); return; }
    s->res = sr;
    wl_resource_set_implementation(sr, &data_source_impl, s, source_free);
}
static void ddm_get_device(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *seat) {
    (void)seat;
    struct wl_resource *d = wl_resource_create(c, &wl_data_device_interface, wl_resource_get_version(r), id);
    if (!d) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(d, &data_device_impl, NULL, unlink_resource);
    wl_list_insert(&g_data_devices, wl_resource_get_link(d));
    if (g_kbd_focus && wl_resource_get_client(g_kbd_focus->res) == c) selection_send(c);
}
static const struct wl_data_device_manager_interface ddm_impl = { ddm_create_source, ddm_get_device };
static void bind_ddm(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wl_data_device_manager_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &ddm_impl, NULL, NULL);
}

/* ── wl_seat ───────────────────────────────────────────────────────────── */
static void pointer_set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t serial, struct wl_resource *surf, int32_t x, int32_t y) {
    (void)c; (void)r; (void)serial;
    struct surface *s = surf ? wl_resource_get_user_data(surf) : 0;
    if (s && s->role == ROLE_NONE) s->role = ROLE_CURSOR;
    g_cursor_surf = s; g_cursor_hx = x; g_cursor_hy = y;
    cursor_upload(g_ptr_window, s, x, y, s == 0);
}
static void res_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_pointer_interface pointer_impl = { pointer_set_cursor, res_release };
static const struct wl_keyboard_interface keyboard_impl = { res_release };
static void seat_get_pointer(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *p = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(r), id);
    if (!p) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(p, &pointer_impl, NULL, unlink_resource);
    wl_list_insert(&g_pointers, wl_resource_get_link(p));
}
/* ⌘ acts as Ctrl for Linux apps (macOS shortcuts: ⌘C, ⌘V, ⌘S…); in terminal
 * emulators, where Ctrl+C is an interrupt, it acts as Ctrl+Shift. */
static int client_is_terminal(struct surface *s) {
    struct window *w = s ? tree_window(s) : 0;
    struct surface *r = w ? w->root : s;
    if (r && r->role == ROLE_POPUP && r->owner) r = r->owner->root;
    return r && (strstr(r->app_id, "foot") || strstr(r->app_id, "term") || strstr(r->app_id, "Term") || strstr(r->app_id, "Console"));
}
static uint32_t client_mods(struct surface *s) {
    uint32_t m = g_mods_depressed;
    if (m & MOD_LOGO) { m = (m & ~MOD_LOGO) | MOD_CTRL; if (client_is_terminal(s)) m |= MOD_SHIFT; }
    return m;
}
static void send_modifiers(struct wl_resource *k, struct surface *s) {
    wl_keyboard_send_modifiers(k, wl_display_next_serial(g_display), client_mods(s), 0, g_mods_locked, 0);
}
static void seat_get_keyboard(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct wl_resource *k = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
    if (!k) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(k, &keyboard_impl, NULL, unlink_resource);
    wl_list_insert(&g_keyboards, wl_resource_get_link(k));
    if (g_keymap_fd >= 0) wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, g_keymap_fd, g_keymap_size);
    else { int nfd = open("/dev/null", O_RDONLY); wl_keyboard_send_keymap(k, WL_KEYBOARD_KEYMAP_FORMAT_NO_KEYMAP, nfd, 0); close(nfd); }
    if (wl_resource_get_version(k) >= 4) wl_keyboard_send_repeat_info(k, 30, 450);
    if (g_kbd_focus && wl_resource_get_client(g_kbd_focus->res) == c) {
        struct wl_array keys; wl_array_init(&keys);
        wl_keyboard_send_enter(k, wl_display_next_serial(g_display), g_kbd_focus->res, &keys);
        wl_array_release(&keys);
        send_modifiers(k, g_kbd_focus);
    }
}
static void seat_get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c; (void)r; (void)id; }
static const struct wl_seat_interface seat_impl = { seat_get_pointer, seat_get_keyboard, seat_get_touch, res_release };
static void bind_seat(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, (int)version, id);
    if (!r) { wl_client_post_no_memory(c); return; }
    wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
    if (version >= 2) wl_seat_send_name(r, "seat0");
}

#include "xwm.c"

/* ── input routing ─────────────────────────────────────────────────────── */
#define FOR_CLIENT(list, s, var) \
    struct wl_resource *var; \
    wl_resource_for_each(var, list) if (s && wl_resource_get_client(var) == wl_resource_get_client(s->res))

static void pointer_frame(struct surface *s) {
    FOR_CLIENT(&g_pointers, s, p) if (wl_resource_get_version(p) >= 5) wl_pointer_send_frame(p);
}
static void pointer_set_focus(struct surface *s, int x, int y) {
    if (s == g_ptr_focus) return;
    uint32_t serial = wl_display_next_serial(g_display);
    if (g_ptr_focus) { FOR_CLIENT(&g_pointers, g_ptr_focus, p) wl_pointer_send_leave(p, serial, g_ptr_focus->res); pointer_frame(g_ptr_focus); }
    g_ptr_focus = s;
    if (s) { FOR_CLIENT(&g_pointers, s, p) wl_pointer_send_enter(p, serial, s->res, wl_fixed_from_int(x), wl_fixed_from_int(y)); pointer_frame(s); }
}
static void keyboard_set_focus(struct surface *s) {
    if (s == g_kbd_focus) return;
    uint32_t serial = wl_display_next_serial(g_display);
    struct wl_client *oldc = g_kbd_focus ? wl_resource_get_client(g_kbd_focus->res) : 0;
    if (g_kbd_focus) { FOR_CLIENT(&g_keyboards, g_kbd_focus, k) wl_keyboard_send_leave(k, serial, g_kbd_focus->res); }
    g_kbd_focus = s;
    if (s) {
        struct wl_array keys; wl_array_init(&keys);
        FOR_CLIENT(&g_keyboards, s, k) { wl_keyboard_send_enter(k, serial, s->res, &keys); send_modifiers(k, s); }
        wl_array_release(&keys);
        if (wl_resource_get_client(s->res) != oldc) selection_send(wl_resource_get_client(s->res));
    }
}
/* Surface under window-local point (x, y), with surface-local coordinates. */
static struct surface *hit(struct window *w, int x, int y, int *lx, int *ly) {
    struct surface *r = w->root;
    if (!r) return 0;
    int ox = -(r->has_geom ? r->gx : 0), oy = -(r->has_geom ? r->gy : 0);
    struct surface *c;                                         /* topmost subsurface first */
    wl_list_for_each_reverse(c, &r->children, child_link)
        if (c->pix && x >= ox + c->sx && y >= oy + c->sy && x < ox + c->sx + c->pw && y < oy + c->sy + c->ph &&
            surface_accepts_input(c, x - ox - c->sx, y - oy - c->sy)) {   /* its input region */
            *lx = x - ox - c->sx; *ly = y - oy - c->sy; return c;
        }
    *lx = x - ox; *ly = y - oy;
    return r;
}
/* Linux keycode of a /dev/wm RAWKEY (PC set-1 scancode, 0x100 = E0 prefix). */
static uint32_t evdev_key(int code) {
    if (!(code & 0x100)) return (uint32_t)(code & 0xFF);
    switch (code & 0xFF) {
    case 0x48: return 103; case 0x50: return 108; case 0x4B: return 105; case 0x4D: return 106;
    case 0x47: return 102; case 0x4F: return 107; case 0x49: return 104; case 0x51: return 109;
    case 0x52: return 110; case 0x53: return 111; case 0x1D: return 97;  case 0x38: return 100;
    case 0x1C: return 96;  case 0x5B: return 125; case 0x5C: return 126; case 0x35: return 98;
    }
    return 0;
}
static void update_mods(uint32_t key, int pressed) {
    uint32_t bit = 0;
    switch (key) {
    case 42: case 54: bit = MOD_SHIFT; break;
    case 29: case 97: bit = MOD_CTRL; break;
    case 56: bit = MOD_ALT; break;
    case 100: bit = MOD_LVL3; break;                 /* AltGr (ISO_Level3_Shift) */
    case 125: case 126: bit = MOD_LOGO; break;
    case 58: if (pressed) g_mods_locked ^= MOD_LOCK; break;
    }
    if (bit) { if (pressed) g_mods_depressed |= bit; else g_mods_depressed &= ~bit; }
}

static int on_wm_event(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct window *w = data;
    uint8_t e[16];
    while (read(fd, e, 16) == 16) {
        int type = *(uint16_t *)e, code = *(uint16_t *)(e + 2);
        int x = *(int32_t *)(e + 4), y = *(int32_t *)(e + 8), value = *(int32_t *)(e + 12);
        uint32_t t = now_ms();
        if (!w->root) continue;
        switch (type) {
        case EV_ENTER: case EV_MOTION: {
            int lx, ly; struct surface *s = hit(w, x, y, &lx, &ly);
            if (g_ptr_window != w) { g_ptr_window = w; }
            if (s != g_ptr_focus) pointer_set_focus(s, lx, ly);
            else if (s) { FOR_CLIENT(&g_pointers, s, p) wl_pointer_send_motion(p, t, wl_fixed_from_int(lx), wl_fixed_from_int(ly)); pointer_frame(s); }
            break;
        }
        case EV_LEAVE: if (g_ptr_window == w) { g_ptr_window = 0; pointer_set_focus(0, 0, 0); } break;
        case EV_BUTTON: {
            int lx, ly; struct surface *s = hit(w, x, y, &lx, &ly);
            g_ptr_window = w;
            if (s != g_ptr_focus) pointer_set_focus(s, lx, ly);
            if (value && !w->popup) popups_dismiss(w);   /* a click outside the menu closes it */
            uint32_t btn = code == 1 ? 0x111 : code == 2 ? 0x112 : 0x110;
            if (s) { FOR_CLIENT(&g_pointers, s, p) wl_pointer_send_button(p, wl_display_next_serial(g_display), t, btn, value ? 1 : 0); pointer_frame(s); }
            break;
        }
        case EV_SCROLL: {
            struct surface *s = g_ptr_focus;
            if (!s) break;
            FOR_CLIENT(&g_pointers, s, p) {
                if (wl_resource_get_version(p) >= 5) {
                    wl_pointer_send_axis_source(p, WL_POINTER_AXIS_SOURCE_WHEEL);
                    if (wl_resource_get_version(p) < 8) wl_pointer_send_axis_discrete(p, WL_POINTER_AXIS_VERTICAL_SCROLL, -value);
                }
                wl_pointer_send_axis(p, t, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(-value * 10));
            }
            pointer_frame(s);
            break;
        }
        case EV_FOCUS:
            if (w->popup) break;
            w->focused = value;
            if (w->root->xw) xwm_focus(w->root->xw, value);
            if (value) keyboard_set_focus(w->root);
            else {
                popups_dismiss(w);                        /* focus elsewhere closes menus */
                if (g_kbd_focus && (tree_window(g_kbd_focus) == w || g_kbd_focus->owner == w)) keyboard_set_focus(0);
            }
            if (w->root->mapped) toplevel_configure(w->root, 0, 0);
            break;
        case EV_RAWKEY: {
            uint32_t key = evdev_key(code);
            if (!key) break;
            uint32_t before_d = g_mods_depressed, before_l = g_mods_locked;
            update_mods(key, value);
            struct surface *s = g_kbd_focus;
            if (!s) break;
            FOR_CLIENT(&g_keyboards, s, k) {
                if (before_d != g_mods_depressed || before_l != g_mods_locked) send_modifiers(k, s);
                if (key != 125 && key != 126) wl_keyboard_send_key(k, wl_display_next_serial(g_display), t, key, value ? 1 : 0);
            }
            break;
        }
        case EV_CLOSE:
            if (w->root->xw) { xwm_close(w->root->xw); break; }
            if (w->root->role == ROLE_TOPLEVEL && w->root->role_res) xdg_toplevel_send_close(w->root->role_res);
            else if (w->root->role_res) xdg_popup_send_popup_done(w->root->role_res);
            break;
        case EV_MOVE:
            if (w->root->xw && !w->popup) xwm_moved(w->root->xw, x, y);
            break;
        case EV_RESIZE:
            if (w->popup) break;
            if (w->root->xw) { w->maximized = value & 1; w->fullscreen = (value & 2) != 0; xwm_resize(w->root->xw, x, y, value); break; }
            w->resizing = 1; w->maximized = value & 1; w->fullscreen = (value & 2) != 0;
            if (w->root) w->root->want_fullscreen = w->fullscreen;
            toplevel_configure(w->root, x, y);
            break;
        }
    }
    wl_display_flush_clients(g_display);
    return 0;
}

/* ── keymap ────────────────────────────────────────────────────────────── */
static void load_keymap(void) {
    const char *layout = getenv("XKB_DEFAULT_LAYOUT");
    char path[128];
    snprintf(path, sizeof path, "/usr/share/hyena-wl/xkb/%s.xkb", layout && *layout ? layout : "us");
    int f = open(path, O_RDONLY | O_CLOEXEC);
    if (f < 0) f = open("/usr/share/hyena-wl/xkb/us.xkb", O_RDONLY | O_CLOEXEC);
    if (f < 0) { fprintf(stderr, "hyena-wl: no keymap, keyboard disabled\n"); return; }
    struct stat st; fstat(f, &st);
    char *text = malloc((size_t)st.st_size + 1);
    ssize_t n = text ? read(f, text, (size_t)st.st_size) : -1;
    close(f);
    if (n <= 0) { free(text); return; }
    text[n] = 0;
    g_keymap_fd = memfd_create("keymap", MFD_CLOEXEC);
    g_keymap_size = (uint32_t)n + 1;
    if (g_keymap_fd < 0 || write(g_keymap_fd, text, g_keymap_size) != (ssize_t)g_keymap_size) g_keymap_fd = -1;
    free(text);
}

/* ── main ──────────────────────────────────────────────────────────────── */
int main(void) {
    signal(SIGPIPE, SIG_IGN);
    if (!getenv("XDG_RUNTIME_DIR")) setenv("XDG_RUNTIME_DIR", "/tmp/xdg-runtime", 1);
    mkdir(getenv("XDG_RUNTIME_DIR"), 0700);
    wl_list_init(&g_windows); wl_list_init(&g_surfaces); wl_list_init(&g_pointers); wl_list_init(&g_keyboards);
    wl_list_init(&g_data_devices); wl_list_init(&g_pending_frames);

    g_display = wl_display_create();
    if (!g_display) { fprintf(stderr, "hyena-wl: wl_display_create failed\n"); return 1; }
    const char *name = getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "wayland-0";
    if (wl_display_add_socket(g_display, name) < 0) { fprintf(stderr, "hyena-wl: cannot listen on %s\n", name); return 1; }
    wl_display_init_shm(g_display);
    wl_global_create(g_display, &wl_compositor_interface, 5, NULL, bind_compositor);
    wl_global_create(g_display, &wl_subcompositor_interface, 1, NULL, bind_subcompositor);
    wl_global_create(g_display, &xdg_wm_base_interface, 5, NULL, bind_wm_base);
    wl_global_create(g_display, &zxdg_decoration_manager_v1_interface, 1, NULL, bind_decoman);
    wl_global_create(g_display, &org_kde_kwin_server_decoration_manager_interface, 1, NULL, bind_kdecoman);
    wl_global_create(g_display, &wl_seat_interface, 7, NULL, bind_seat);
    wl_global_create(g_display, &wl_output_interface, 4, NULL, bind_output);
    wl_global_create(g_display, &wl_data_device_manager_interface, 3, NULL, bind_ddm);
    load_keymap();
    struct wl_event_loop *loop = wl_display_get_event_loop(g_display);
    g_frame_timer = wl_event_loop_add_timer(loop, frame_tick, NULL);
    g_clip_fd = open("/dev/clipboard", O_RDONLY | O_CLOEXEC);
    g_clip_gen = clip_generation();
    g_clip_timer = wl_event_loop_add_timer(loop, clipboard_poll, NULL);
    wl_event_source_timer_update(g_clip_timer, 400);

    fprintf(stderr, "hyena-wl: Wayland compositor on %s/%s\n", getenv("XDG_RUNTIME_DIR"), name);
    xwayland_start();                                    /* X11 apps: Xwayland + window manager */
    wl_display_run(g_display);
    wl_display_destroy(g_display);
    return 0;
}
