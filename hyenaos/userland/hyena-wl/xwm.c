/* xwm.c — X11 support for hyena-wl: Xwayland in rootless mode and the X
 * window manager that turns X windows into HyenaOS windows.
 *
 * Included by hyena-wl.c (one translation unit: it works on the bridge's
 * surfaces and windows directly).
 *
 * Start-up: if /usr/bin/Xwayland exists, hyena-wl starts it on display :0
 * with three private channels: a Wayland connection (WAYLAND_SOCKET, so
 * Xwayland is a client of this compositor), the window manager's X
 * connection (-wm) and a pipe on which Xwayland writes the display number
 * when it is ready (-displayfd).  X clients reach the server through the
 * usual /tmp/.X11-unix/X0 socket; DISPLAY=:0 is in the session environment.
 *
 * Window management, as wlroots and Weston do it:
 *   - the WM redirects the root's substructure (it decides about every map
 *     and configure request) and redirects rendering with Composite, so each
 *     X toplevel gets its own wl_surface from Xwayland;
 *   - Xwayland names that surface with a WL_SURFACE_ID client message; the
 *     X window and the surface are paired (in either order of arrival);
 *   - a managed X window becomes a native window with the HyenaOS title bar
 *     (or frameless when its Motif hints remove decorations); its title,
 *     close button (WM_DELETE_WINDOW), focus (SetInputFocus + WM_TAKE_FOCUS),
 *     full screen / maximize (_NET_WM_STATE), minimize (WM_CHANGE_STATE) and
 *     client-side move/resize (_NET_WM_MOVERESIZE) map to the window server;
 *   - override-redirect windows (menus, tooltips, drop-downs) become popup
 *     windows placed relative to the toplevel they belong to;
 *   - X's idea of where a window is follows the screen: the window server
 *     reports moves (WMF_REPORT_MOVES) and the WM configures the X window to
 *     the same root coordinates, so absolute positions computed by clients
 *     (menus, tooltips) land where the user sees them.
 *
 * The clipboard: /dev/clipboard is the system's, mirrored with Wayland by
 * hyena-wl.  When an X client takes CLIPBOARD (XFixes tells), the WM
 * converts it to text (INCR transfers included) and stores it there; when
 * the system clipboard changes elsewhere, the WM becomes the X owner and
 * answers conversions from X clients.
 *
 * Not yet: drag and drop between X and Wayland. */
#include <sys/socket.h>
#include <sys/wait.h>
#include <xcb/xcb.h>
#include <xcb/composite.h>
#include <xcb/render.h>
#include <xcb/xfixes.h>

enum {
    A_WL_SURFACE_ID, A_WM_PROTOCOLS, A_WM_DELETE_WINDOW, A_WM_TAKE_FOCUS, A_WM_STATE, A_WM_CHANGE_STATE,
    A_NET_WM_NAME, A_UTF8_STRING, A_NET_SUPPORTED, A_NET_SUPPORTING_WM_CHECK, A_NET_ACTIVE_WINDOW,
    A_NET_WM_STATE, A_NET_WM_STATE_FULLSCREEN, A_NET_WM_STATE_MAXIMIZED_VERT, A_NET_WM_STATE_MAXIMIZED_HORZ,
    A_NET_WM_STATE_HIDDEN, A_NET_WM_STATE_FOCUSED, A_NET_WM_WINDOW_TYPE,
    A_TYPE_MENU, A_TYPE_DROPDOWN_MENU, A_TYPE_POPUP_MENU, A_TYPE_TOOLTIP, A_TYPE_NOTIFICATION, A_TYPE_COMBO,
    A_TYPE_DND, A_TYPE_SPLASH, A_TYPE_UTILITY, A_TYPE_DIALOG, A_TYPE_NORMAL,
    A_MOTIF_WM_HINTS, A_NET_WM_MOVERESIZE, A_NET_WM_PID, A_WM_S0, A_NET_WM_CM_S0, A_NET_CLIENT_LIST,
    A_NET_CLOSE_WINDOW, A_CLIPBOARD, A_TARGETS, A_TEXT, A_INCR, A_HYENA_SEL, A_MIME_TEXT, A_COUNT
};
static const char *const k_atom_names[A_COUNT] = {
    "WL_SURFACE_ID", "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS", "WM_STATE", "WM_CHANGE_STATE",
    "_NET_WM_NAME", "UTF8_STRING", "_NET_SUPPORTED", "_NET_SUPPORTING_WM_CHECK", "_NET_ACTIVE_WINDOW",
    "_NET_WM_STATE", "_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ",
    "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_FOCUSED", "_NET_WM_WINDOW_TYPE",
    "_NET_WM_WINDOW_TYPE_MENU", "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", "_NET_WM_WINDOW_TYPE_POPUP_MENU",
    "_NET_WM_WINDOW_TYPE_TOOLTIP", "_NET_WM_WINDOW_TYPE_NOTIFICATION", "_NET_WM_WINDOW_TYPE_COMBO",
    "_NET_WM_WINDOW_TYPE_DND", "_NET_WM_WINDOW_TYPE_SPLASH", "_NET_WM_WINDOW_TYPE_UTILITY",
    "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_WINDOW_TYPE_NORMAL",
    "_MOTIF_WM_HINTS", "_NET_WM_MOVERESIZE", "_NET_WM_PID", "WM_S0", "_NET_WM_CM_S0", "_NET_CLIENT_LIST",
    "_NET_CLOSE_WINDOW", "CLIPBOARD", "TARGETS", "TEXT", "INCR", "_HYENA_SELECTION", "text/plain;charset=utf-8",
};
static xcb_atom_t A[A_COUNT];

struct xwin {
    xcb_window_t id;
    int x, y, w, h;                             /* X geometry (root coordinates) */
    int override_redirect, mapped, managed;
    uint32_t surface_id;                        /* WL_SURFACE_ID not yet paired */
    struct surface *surf;
    xcb_window_t transient_for;
    int decorated;                              /* Motif hints allow decorations */
    int del_window, take_focus;                 /* WM_PROTOCOLS */
    int fullscreen, maximized;
    int popup_type;                             /* menu, tooltip, combo… */
    char title[64];
    char wmclass[64];                           /* WM_CLASS class (else instance) */
    int pid;                                    /* _NET_WM_PID */
    struct wl_list link;
};
static struct wl_list g_xwins;
static xcb_connection_t *g_xc;
static xcb_screen_t *g_xscreen;
static xcb_window_t g_xwm_win;
static struct wl_client *g_xwl_client;
static pid_t g_xwl_pid;
static int g_xwm_fd = -1;
static struct wl_event_source *g_xc_src, *g_xready_src;
static struct xwin *g_xfocus;

static int xwin_identity(struct xwin *xw, char *cls, int max) { snprintf(cls, (size_t)max, "%s", xw->wmclass); return xw->pid; }
static struct xwin *xwin_find(xcb_window_t id) {
    struct xwin *xw;
    wl_list_for_each(xw, &g_xwins, link) if (xw->id == id) return xw;
    return 0;
}

/* ── properties ────────────────────────────────────────────────────────── */
static xcb_get_property_cookie_t prop_req(xcb_window_t w, xcb_atom_t a) { return xcb_get_property(g_xc, 0, w, a, XCB_ATOM_ANY, 0, 2048); }
static void read_props(struct xwin *xw) {
    xcb_atom_t which[] = { XCB_ATOM_WM_NAME, A[A_NET_WM_NAME], A[A_WM_PROTOCOLS], XCB_ATOM_WM_TRANSIENT_FOR,
                           A[A_MOTIF_WM_HINTS], A[A_NET_WM_WINDOW_TYPE], A[A_NET_WM_STATE], XCB_ATOM_WM_CLASS, A[A_NET_WM_PID] };
    enum { N = sizeof which / sizeof *which };
    xcb_get_property_cookie_t ck[N];
    for (int i = 0; i < N; i++) ck[i] = prop_req(xw->id, which[i]);
    char name[64] = "", net_name[64] = "";
    for (int i = 0; i < N; i++) {
        xcb_get_property_reply_t *r = xcb_get_property_reply(g_xc, ck[i], NULL);
        if (!r) continue;
        int len = xcb_get_property_value_length(r);
        void *v = xcb_get_property_value(r);
        xcb_atom_t a = which[i];
        if (r->type != XCB_ATOM_NONE) {
            if (a == XCB_ATOM_WM_NAME) snprintf(name, sizeof name, "%.*s", len, (char *)v);
            else if (a == A[A_NET_WM_NAME]) snprintf(net_name, sizeof net_name, "%.*s", len, (char *)v);
            else if (a == A[A_WM_PROTOCOLS]) {
                xw->del_window = xw->take_focus = 0;
                for (int k = 0; k < len / 4; k++) {
                    xcb_atom_t p = ((xcb_atom_t *)v)[k];
                    if (p == A[A_WM_DELETE_WINDOW]) xw->del_window = 1;
                    if (p == A[A_WM_TAKE_FOCUS]) xw->take_focus = 1;
                }
            }
            else if (a == XCB_ATOM_WM_CLASS && len > 0) {      /* "instance\0class\0" */
                const char *inst = v; int il = (int)strnlen(inst, (size_t)len);
                const char *cls = il + 1 < len ? inst + il + 1 : "";
                snprintf(xw->wmclass, sizeof xw->wmclass, "%.*s", (int)strnlen(cls, (size_t)(len - il - 1 > 0 ? len - il - 1 : 0)), cls);
                if (!xw->wmclass[0]) snprintf(xw->wmclass, sizeof xw->wmclass, "%.*s", il, inst);
            }
            else if (a == A[A_NET_WM_PID] && len >= 4) xw->pid = (int)*(uint32_t *)v;
            else if (a == XCB_ATOM_WM_TRANSIENT_FOR && len >= 4) xw->transient_for = *(xcb_window_t *)v;
            else if (a == A[A_MOTIF_WM_HINTS] && len >= 12) {
                uint32_t *m = v;                       /* flags, functions, decorations, … */
                if (m[0] & 2) xw->decorated = m[2] != 0;
            }
            else if (a == A[A_NET_WM_WINDOW_TYPE]) {
                xw->popup_type = 0;
                for (int k = 0; k < len / 4; k++) {
                    xcb_atom_t t = ((xcb_atom_t *)v)[k];
                    if (t == A[A_TYPE_MENU] || t == A[A_TYPE_DROPDOWN_MENU] || t == A[A_TYPE_POPUP_MENU] ||
                        t == A[A_TYPE_TOOLTIP] || t == A[A_TYPE_COMBO] || t == A[A_TYPE_DND] ||
                        t == A[A_TYPE_NOTIFICATION]) xw->popup_type = 1;
                }
            }
            else if (a == A[A_NET_WM_STATE]) {
                for (int k = 0; k < len / 4; k++) {
                    xcb_atom_t t = ((xcb_atom_t *)v)[k];
                    if (t == A[A_NET_WM_STATE_FULLSCREEN]) xw->fullscreen = 1;
                    if (t == A[A_NET_WM_STATE_MAXIMIZED_VERT] || t == A[A_NET_WM_STATE_MAXIMIZED_HORZ]) xw->maximized = 1;
                }
            }
        }
        free(r);
    }
    snprintf(xw->title, sizeof xw->title, "%s", net_name[0] ? net_name : name);
}
static void set_wm_state(struct xwin *xw, uint32_t state) {    /* ICCCM: 0 withdrawn, 1 normal, 3 iconic */
    uint32_t v[2] = { state, XCB_WINDOW_NONE };
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, xw->id, A[A_WM_STATE], A[A_WM_STATE], 32, 2, v);
}
static void set_net_wm_state(struct xwin *xw) {
    uint32_t v[4]; int n = 0;
    if (xw->fullscreen) v[n++] = A[A_NET_WM_STATE_FULLSCREEN];
    if (xw->maximized) { v[n++] = A[A_NET_WM_STATE_MAXIMIZED_VERT]; v[n++] = A[A_NET_WM_STATE_MAXIMIZED_HORZ]; }
    if (xw == g_xfocus) v[n++] = A[A_NET_WM_STATE_FOCUSED];
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, xw->id, A[A_NET_WM_STATE], XCB_ATOM_ATOM, 32, (uint32_t)n, v);
}
static void update_client_list(void) {
    uint32_t ids[256]; int n = 0;
    struct xwin *xw;
    wl_list_for_each_reverse(xw, &g_xwins, link) if (xw->managed && n < 256) ids[n++] = xw->id;
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xscreen->root, A[A_NET_CLIENT_LIST], XCB_ATOM_WINDOW, 32, (uint32_t)n, ids);
}
static void send_protocol(struct xwin *xw, xcb_atom_t proto) {
    xcb_client_message_event_t ev = { 0 };
    ev.response_type = XCB_CLIENT_MESSAGE; ev.format = 32; ev.window = xw->id; ev.type = A[A_WM_PROTOCOLS];
    ev.data.data32[0] = proto; ev.data.data32[1] = XCB_CURRENT_TIME;
    xcb_send_event(g_xc, 0, xw->id, XCB_EVENT_MASK_NO_EVENT, (const char *)&ev);
}

/* ── X windows ↔ native windows ────────────────────────────────────────── */
static struct window *xwin_window(struct xwin *xw) { return xw && xw->surf ? xw->surf->win : 0; }
/* the toplevel a menu or tooltip belongs to */
static struct xwin *xwin_owner(struct xwin *xw) {
    struct xwin *o = xw->transient_for ? xwin_find(xw->transient_for) : 0;
    while (o && (o->override_redirect || o->popup_type) && o->transient_for && o != xw) o = xwin_find(o->transient_for);
    if (o && xwin_window(o) && !xwin_window(o)->popup) return o;
    if (g_xfocus && xwin_window(g_xfocus)) return g_xfocus;
    struct xwin *c;
    wl_list_for_each(c, &g_xwins, link) if (c->managed && c->mapped && xwin_window(c) && !xwin_window(c)->popup) return c;
    return 0;
}
static void xwin_place_popup(struct xwin *xw) {
    struct window *w = xwin_window(xw);
    if (!w || !w->popup || !w->owner || !w->owner->root || !w->owner->root->xw) return;
    struct xwin *o = w->owner->root->xw;
    xw->surf->rel_x = xw->x - o->x; xw->surf->rel_y = xw->y - o->y;
    window_place_popup(w);
}
static void commit_xwayland(struct surface *s) {
    struct xwin *xw = s->xw;
    if (!s->pix) { if (s->win) window_destroy(s->win); return; }
    if (!xw) return;                                    /* paired later (xwm_link) */
    struct window *w = s->win;
    if (!w) {
        w = window_new(s); if (!w) return;
        if (xw->override_redirect || xw->popup_type) {
            struct xwin *o = xwin_owner(xw);
            if (o && o != xw) { w->popup = 1; w->owner = xwin_window(o); s->popup_parent = 0; }
        }
        if (w->popup) { struct xwin *o = w->owner->root->xw; s->rel_x = xw->x - o->x; s->rel_y = xw->y - o->y; }
    }
    if (window_ensure(w, s->pw, s->ph) < 0) { logf_("X window %dx%d refused\n", s->pw, s->ph); return; }
    s->mapped = 1;
    window_compose(w);
}
static void xwm_link(struct xwin *xw, struct surface *s) {
    if (s->xw && s->xw != xw) s->xw->surf = 0;
    xw->surf = s; xw->surface_id = 0;
    s->xw = xw; s->role = ROLE_XWAYLAND;
    s->csd = xw->override_redirect || xw->popup_type || !xw->decorated;
    s->want_fullscreen = xw->fullscreen;
    snprintf(s->title, sizeof s->title, "%s", xw->title[0] ? xw->title : "X11");
    if (s->pix) commit_xwayland(s);
}
/* a surface created by Xwayland: an X window may already be waiting for it */
static void xwm_surface_created(struct surface *s) {
    uint32_t id = wl_resource_get_id(s->res);
    struct xwin *xw;
    wl_list_for_each(xw, &g_xwins, link) if (xw->surface_id == id && !xw->surf) { xwm_link(xw, s); return; }
}
static void xwm_surface_destroyed(struct surface *s) {
    if (s->xw) { s->xw->surf = 0; s->xw = 0; }
}

/* ── requests from the window server ───────────────────────────────────── */
static void xwm_focus(struct xwin *xw, int on) {
    if (!g_xc) return;
    if (on) {
        struct xwin *old = g_xfocus;
        g_xfocus = xw;
        if (old && old != xw) set_net_wm_state(old);
        if (xw->take_focus) send_protocol(xw, A[A_WM_TAKE_FOCUS]);
        xcb_set_input_focus(g_xc, XCB_INPUT_FOCUS_POINTER_ROOT, xw->id, XCB_CURRENT_TIME);
        uint32_t above = XCB_STACK_MODE_ABOVE;
        xcb_configure_window(g_xc, xw->id, XCB_CONFIG_WINDOW_STACK_MODE, &above);
        xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xscreen->root, A[A_NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW, 32, 1, &xw->id);
        set_net_wm_state(xw);
    } else if (g_xfocus == xw) {
        g_xfocus = 0;
        set_net_wm_state(xw);
        uint32_t none = XCB_WINDOW_NONE;
        xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xscreen->root, A[A_NET_ACTIVE_WINDOW], XCB_ATOM_WINDOW, 32, 1, &none);
    }
    xcb_flush(g_xc);
}
static void xwm_close(struct xwin *xw) {
    if (!g_xc) return;
    if (xw->del_window) send_protocol(xw, A[A_WM_DELETE_WINDOW]);
    else xcb_kill_client(g_xc, xw->id);
    xcb_flush(g_xc);
}
static void xwm_resize(struct xwin *xw, int w, int h, int state) {
    if (!g_xc || w < 1 || h < 1) return;
    xw->maximized = state & 1; xw->fullscreen = (state & 2) != 0;
    if (xw->surf) xw->surf->want_fullscreen = xw->fullscreen;
    uint32_t v[2] = { (uint32_t)w, (uint32_t)h };
    xcb_configure_window(g_xc, xw->id, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, v);
    set_net_wm_state(xw);
    xcb_flush(g_xc);
}
static void xwm_moved(struct xwin *xw, int x, int y) {
    if (!g_xc || (xw->x == x && xw->y == y)) return;
    xw->x = x; xw->y = y;
    uint32_t v[2] = { (uint32_t)x, (uint32_t)y };
    xcb_configure_window(g_xc, xw->id, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, v);
    xcb_flush(g_xc);
}

/* ── the clipboard ─────────────────────────────────────────────────────── */
#define CLIP_MAX (4u << 20)
static uint8_t g_xfixes_ev;
static int g_x_owns_clip;                       /* the WM owns CLIPBOARD for the system clipboard */
static struct { int busy, incr; xcb_atom_t target; uint8_t *buf; size_t len, cap; } g_xsel;

static void xsel_append(const void *data, size_t n) {
    if (g_xsel.len + n > CLIP_MAX) n = CLIP_MAX - g_xsel.len;
    if (g_xsel.len + n > g_xsel.cap) {
        size_t nc = g_xsel.cap ? g_xsel.cap : 4096; while (nc < g_xsel.len + n) nc *= 2;
        uint8_t *nb = realloc(g_xsel.buf, nc); if (!nb) return;
        g_xsel.buf = nb; g_xsel.cap = nc;
    }
    memcpy(g_xsel.buf + g_xsel.len, data, n); g_xsel.len += n;
}
/* An X selection arrived: it becomes the system clipboard (and Wayland's). */
static void xsel_finish(void) {
    int out = open("/dev/clipboard", O_WRONLY | O_TRUNC | O_CLOEXEC);
    if (out >= 0) { if (g_xsel.len) write(out, g_xsel.buf, g_xsel.len); close(out); }
    g_clip_gen = clip_generation();
    if (g_sel) { wl_data_source_send_cancelled(g_sel->res); g_sel = 0; }
    if (g_kbd_focus) selection_send(wl_resource_get_client(g_kbd_focus->res));
    free(g_xsel.buf); memset(&g_xsel, 0, sizeof g_xsel);
}
static void xsel_fetch(xcb_atom_t target, xcb_timestamp_t t) {
    g_xsel.busy = 1; g_xsel.incr = 0; g_xsel.target = target; g_xsel.len = 0;
    xcb_convert_selection(g_xc, g_xwm_win, A[A_CLIPBOARD], target, A[A_HYENA_SEL], t);
}
static void on_xfixes_selection(xcb_xfixes_selection_notify_event_t *e) {
    if (e->selection != A[A_CLIPBOARD] || e->owner == g_xwm_win) return;
    g_x_owns_clip = 0;
    if (e->owner != XCB_WINDOW_NONE) xsel_fetch(A[A_UTF8_STRING], e->selection_timestamp);
}
static void on_selection_notify(xcb_selection_notify_event_t *e) {
    if (e->requestor != g_xwm_win || !g_xsel.busy) return;
    if (e->property == XCB_ATOM_NONE) {                  /* refused: try Latin-1 text */
        if (g_xsel.target == A[A_UTF8_STRING]) xsel_fetch(XCB_ATOM_STRING, e->time);
        else { free(g_xsel.buf); memset(&g_xsel, 0, sizeof g_xsel); }
        return;
    }
    xcb_get_property_reply_t *r = xcb_get_property_reply(g_xc,
        xcb_get_property(g_xc, 1, g_xwm_win, A[A_HYENA_SEL], XCB_ATOM_ANY, 0, CLIP_MAX / 4), NULL);
    if (!r) { g_xsel.busy = 0; return; }
    if (r->type == A[A_INCR]) g_xsel.incr = 1;           /* deleting the property started the transfer */
    else { xsel_append(xcb_get_property_value(r), (size_t)xcb_get_property_value_length(r)); xsel_finish(); }
    free(r);
}
static void on_incr_chunk(void) {                        /* a PropertyNotify(NewValue) on our window */
    xcb_get_property_reply_t *r = xcb_get_property_reply(g_xc,
        xcb_get_property(g_xc, 1, g_xwm_win, A[A_HYENA_SEL], XCB_ATOM_ANY, 0, CLIP_MAX / 4), NULL);
    if (!r) return;
    int n = xcb_get_property_value_length(r);
    if (n > 0) xsel_append(xcb_get_property_value(r), (size_t)n);
    else xsel_finish();                                  /* a zero-length chunk ends it */
    free(r);
}
static void on_selection_request(xcb_selection_request_event_t *e) {
    xcb_selection_notify_event_t n = { 0 };
    n.response_type = XCB_SELECTION_NOTIFY; n.time = e->time; n.requestor = e->requestor;
    n.selection = e->selection; n.target = e->target; n.property = XCB_ATOM_NONE;
    xcb_atom_t prop = e->property != XCB_ATOM_NONE ? e->property : e->target;
    int text = e->target == A[A_UTF8_STRING] || e->target == XCB_ATOM_STRING || e->target == A[A_TEXT] || e->target == A[A_MIME_TEXT];
    if (e->selection == A[A_CLIPBOARD] && g_x_owns_clip) {
        if (e->target == A[A_TARGETS]) {
            xcb_atom_t t[] = { A[A_TARGETS], A[A_UTF8_STRING], XCB_ATOM_STRING, A[A_TEXT], A[A_MIME_TEXT] };
            xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, e->requestor, prop, XCB_ATOM_ATOM, 32, sizeof t / sizeof *t, t);
            n.property = prop;
        } else if (text) {
            uint8_t *buf = malloc(CLIP_MAX); size_t len = 0;
            int in = open("/dev/clipboard", O_RDONLY | O_CLOEXEC);
            if (buf && in >= 0) { ssize_t k; while (len < CLIP_MAX && (k = read(in, buf + len, CLIP_MAX - len)) > 0) len += (size_t)k; }
            if (in >= 0) close(in);
            if (buf) {
                xcb_atom_t type = e->target == XCB_ATOM_STRING ? XCB_ATOM_STRING : e->target == A[A_MIME_TEXT] ? A[A_MIME_TEXT] : A[A_UTF8_STRING];
                xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, e->requestor, prop, type, 8, (uint32_t)len, buf);
                n.property = prop;
                free(buf);
            }
        }
    }
    xcb_send_event(g_xc, 0, e->requestor, XCB_EVENT_MASK_NO_EVENT, (const char *)&n);
}
/* The system clipboard has new contents (a native copy or a Wayland app). */
static void xwm_take_clipboard(void) {
    if (!g_xc) return;
    xcb_set_selection_owner(g_xc, g_xwm_win, A[A_CLIPBOARD], XCB_CURRENT_TIME);
    g_x_owns_clip = 1;
    xcb_flush(g_xc);
}

/* ── X events ──────────────────────────────────────────────────────────── */
static void on_create(xcb_create_notify_event_t *e) {
    if (e->window == g_xwm_win || xwin_find(e->window)) return;
    struct xwin *xw = calloc(1, sizeof *xw);
    if (!xw) return;
    xw->id = e->window; xw->x = e->x; xw->y = e->y; xw->w = e->width; xw->h = e->height;
    xw->override_redirect = e->override_redirect; xw->decorated = 1;
    wl_list_insert(&g_xwins, &xw->link);
}
static void on_destroy(xcb_destroy_notify_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    if (!xw) return;
    if (xw->surf) { if (xw->surf->win) window_destroy(xw->surf->win); xw->surf->xw = 0; }
    if (g_xfocus == xw) g_xfocus = 0;
    int managed = xw->managed;
    wl_list_remove(&xw->link); free(xw);
    if (managed) update_client_list();
}
static void on_map_request(xcb_map_request_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    if (!xw) return;
    read_props(xw);
    xw->managed = 1;
    set_wm_state(xw, 1);
    set_net_wm_state(xw);
    xcb_map_window(g_xc, xw->id);
    update_client_list();
}
static void on_map_notify(xcb_map_notify_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    if (!xw) return;
    xw->mapped = 1;
    if (xw->override_redirect) read_props(xw);
}
static void on_unmap(xcb_unmap_notify_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    if (!xw) return;
    xw->mapped = 0;
    if (xw->surf && xw->surf->win) window_destroy(xw->surf->win);
    if (xw->managed) { set_wm_state(xw, 0); xw->managed = 0; update_client_list(); }
    if (g_xfocus == xw) g_xfocus = 0;
}
static void on_configure_request(xcb_configure_request_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    uint32_t v[7]; int n = 0; uint16_t mask = 0;
    struct window *w = xwin_window(xw);
    int placed = w && !w->popup;                         /* our window server decides where it is */
    if ((e->value_mask & XCB_CONFIG_WINDOW_X) && !placed) { mask |= XCB_CONFIG_WINDOW_X; v[n++] = (uint32_t)e->x; }
    if ((e->value_mask & XCB_CONFIG_WINDOW_Y) && !placed) { mask |= XCB_CONFIG_WINDOW_Y; v[n++] = (uint32_t)e->y; }
    if (!(xw && xw->fullscreen)) {
        if (e->value_mask & XCB_CONFIG_WINDOW_WIDTH) { mask |= XCB_CONFIG_WINDOW_WIDTH; v[n++] = e->width; }
        if (e->value_mask & XCB_CONFIG_WINDOW_HEIGHT) { mask |= XCB_CONFIG_WINDOW_HEIGHT; v[n++] = e->height; }
    }
    if (e->value_mask & XCB_CONFIG_WINDOW_BORDER_WIDTH) { mask |= XCB_CONFIG_WINDOW_BORDER_WIDTH; v[n++] = 0; }
    if (mask) xcb_configure_window(g_xc, e->window, mask, v);
    else {                                               /* nothing changes: tell the client where it is */
        xcb_configure_notify_event_t ce = { 0 };
        ce.response_type = XCB_CONFIGURE_NOTIFY; ce.event = ce.window = e->window;
        ce.x = (int16_t)(xw ? xw->x : 0); ce.y = (int16_t)(xw ? xw->y : 0);
        ce.width = (uint16_t)(xw ? xw->w : 1); ce.height = (uint16_t)(xw ? xw->h : 1);
        xcb_send_event(g_xc, 0, e->window, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&ce);
    }
}
static void on_configure_notify(xcb_configure_notify_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    if (!xw) return;
    xw->x = e->x; xw->y = e->y; xw->w = e->width; xw->h = e->height;
    xw->override_redirect = e->override_redirect;
    xwin_place_popup(xw);
}
static void on_property(xcb_property_notify_event_t *e) {
    if (e->window == g_xwm_win) {
        if (e->atom == A[A_HYENA_SEL] && e->state == XCB_PROPERTY_NEW_VALUE && g_xsel.busy && g_xsel.incr) on_incr_chunk();
        return;
    }
    struct xwin *xw = xwin_find(e->window);
    if (!xw) return;
    if (e->atom == XCB_ATOM_WM_NAME || e->atom == A[A_NET_WM_NAME]) {
        read_props(xw);
        struct window *w = xwin_window(xw);
        if (xw->surf) snprintf(xw->surf->title, sizeof xw->surf->title, "%s", xw->title);
        if (w && w->fd >= 0) { char buf[64]; snprintf(buf, sizeof buf, "%s", xw->title); ioctl(w->fd, WM_SET_TITLE, buf); }
    } else if (e->atom == A[A_MOTIF_WM_HINTS] || e->atom == A[A_WM_PROTOCOLS] || e->atom == XCB_ATOM_WM_TRANSIENT_FOR) {
        read_props(xw);
        if (xw->surf) {
            xw->surf->csd = xw->override_redirect || xw->popup_type || !xw->decorated;
            if (xw->surf->win) window_apply_flags(xw->surf->win);
        }
    }
}
static void net_wm_state_change(struct xwin *xw, uint32_t action, xcb_atom_t prop) {
    int *flag = prop == A[A_NET_WM_STATE_FULLSCREEN] ? &xw->fullscreen :
                (prop == A[A_NET_WM_STATE_MAXIMIZED_VERT] || prop == A[A_NET_WM_STATE_MAXIMIZED_HORZ]) ? &xw->maximized : 0;
    if (!flag) return;
    int on = action == 2 ? !*flag : action == 1;           /* 0 remove, 1 add, 2 toggle */
    if (on == *flag) return;
    *flag = on;
    struct window *w = xwin_window(xw);
    if (xw->surf) xw->surf->want_fullscreen = xw->fullscreen;
    if (w && w->fd >= 0) {
        if (flag == &xw->fullscreen) ioctl(w->fd, WM_WINDOW_OP, on ? 3ul : 4ul);
        else ioctl(w->fd, WM_WINDOW_OP, on ? 1ul : 2ul);
    }
    set_net_wm_state(xw);
}
static void on_client_message(xcb_client_message_event_t *e) {
    struct xwin *xw = xwin_find(e->window);
    if (e->type == A[A_WL_SURFACE_ID]) {
        if (!xw) return;
        uint32_t id = e->data.data32[0];
        struct wl_resource *r = g_xwl_client ? wl_client_get_object(g_xwl_client, id) : 0;
        if (r && wl_resource_instance_of(r, &wl_surface_interface, &surface_impl)) xwm_link(xw, wl_resource_get_user_data(r));
        else xw->surface_id = id;                          /* the surface is not created yet */
        return;
    }
    if (!xw) return;
    struct window *w = xwin_window(xw);
    if (e->type == A[A_NET_WM_STATE]) {
        net_wm_state_change(xw, e->data.data32[0], e->data.data32[1]);
        if (e->data.data32[2]) net_wm_state_change(xw, e->data.data32[0], e->data.data32[2]);
    } else if (e->type == A[A_WM_CHANGE_STATE] && e->data.data32[0] == 3) {
        if (w && w->fd >= 0) ioctl(w->fd, WM_WINDOW_OP, 0ul);   /* iconify → minimize */
    } else if (e->type == A[A_NET_CLOSE_WINDOW]) {
        xwm_close(xw);
    } else if (e->type == A[A_NET_WM_MOVERESIZE] && w && w->fd >= 0) {
        static const unsigned edges[8] = { 5, 1, 9, 8, 10, 2, 6, 4 };   /* X direction → xdg edges */
        uint32_t dir = e->data.data32[2];
        if (dir == 8) ioctl(w->fd, WM_GRAB, 0ul);                      /* move */
        else if (dir < 8) ioctl(w->fd, WM_GRAB, (unsigned long)edges[dir]);
    }
}
static int xwm_dispatch(int fd, uint32_t mask, void *data) {
    (void)fd; (void)data;
    if (!g_xc) return 0;
    if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) || xcb_connection_has_error(g_xc)) {
        fprintf(stderr, "hyena-wl: lost the X server\n");
        if (g_xc_src) { wl_event_source_remove(g_xc_src); g_xc_src = 0; }
        struct xwin *xw, *t;
        wl_list_for_each_safe(xw, t, &g_xwins, link) { if (xw->surf) xw->surf->xw = 0; wl_list_remove(&xw->link); free(xw); }
        g_xfocus = 0;
        xcb_disconnect(g_xc); g_xc = 0;
        return 0;
    }
    int n = 0;
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(g_xc))) {
        switch (ev->response_type & 0x7F) {
        case XCB_CREATE_NOTIFY:     on_create((void *)ev); break;
        case XCB_DESTROY_NOTIFY:    on_destroy((void *)ev); break;
        case XCB_MAP_REQUEST:       on_map_request((void *)ev); break;
        case XCB_MAP_NOTIFY:        on_map_notify((void *)ev); break;
        case XCB_UNMAP_NOTIFY:      on_unmap((void *)ev); break;
        case XCB_CONFIGURE_REQUEST: on_configure_request((void *)ev); break;
        case XCB_CONFIGURE_NOTIFY:  on_configure_notify((void *)ev); break;
        case XCB_PROPERTY_NOTIFY:   on_property((void *)ev); break;
        case XCB_CLIENT_MESSAGE:    on_client_message((void *)ev); break;
        case XCB_SELECTION_NOTIFY:  on_selection_notify((void *)ev); break;
        case XCB_SELECTION_REQUEST: on_selection_request((void *)ev); break;
        case XCB_SELECTION_CLEAR:   if (((xcb_selection_clear_event_t *)ev)->selection == A[A_CLIPBOARD]) g_x_owns_clip = 0; break;
        case 0: break;                                   /* errors: a window already gone */
        default:
            if (g_xfixes_ev && (ev->response_type & 0x7F) == g_xfixes_ev + XCB_XFIXES_SELECTION_NOTIFY)
                on_xfixes_selection((void *)ev);
        }
        free(ev); n++;
    }
    xcb_flush(g_xc);
    wl_display_flush_clients(g_display);
    return n;
}

/* ── the root cursor ───────────────────────────────────────────────────── */
/* X windows that define no cursor show the root's: without one, X's "✕".
 * The root gets the system arrow (black, white outline, anti-aliased),
 * rasterized here and handed to X as an ARGB cursor (RENDER). */
static int arrow_inside(float x, float y) {
    static const float P[][2] = { { 0, 0 }, { 0, 17 }, { 4.2f, 13.2f }, { 7, 19.6f }, { 9.6f, 18.6f }, { 6.9f, 12.2f }, { 12.4f, 12.2f } };
    enum { N = sizeof P / sizeof *P };
    int in = 0;
    for (int i = 0, j = N - 1; i < N; j = i++)
        if (((P[i][1] > y) != (P[j][1] > y)) && x < (P[j][0] - P[i][0]) * (y - P[i][1]) / (P[j][1] - P[i][1]) + P[i][0]) in = !in;
    return in;
}
static void set_root_cursor(void) {
    enum { W = 20, H = 26, SS = 4 };
    const float sc = 1.15f, ox = 1.6f, oy = 1.6f;                /* scale, room for the outline */
    uint32_t px[W * H];
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int black = 0, white = 0;
            for (int sy = 0; sy < SS; sy++)
                for (int sx = 0; sx < SS; sx++) {
                    float fx = (x + (sx + 0.5f) / SS - ox) / sc, fy = (y + (sy + 0.5f) / SS - oy) / sc;
                    if (arrow_inside(fx, fy)) { black++; continue; }
                    for (int k = 0; k < 8; k++) {                /* within the outline's width */
                        static const float d[8][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { .7f, .7f }, { -.7f, .7f }, { .7f, -.7f }, { -.7f, -.7f } };
                        if (arrow_inside(fx + d[k][0] * 1.3f, fy + d[k][1] * 1.3f)) { white++; break; }
                    }
                }
            uint32_t a = (uint32_t)((black + white) * 255 / (SS * SS)), w = (uint32_t)(white * 255 / (SS * SS));
            px[y * W + x] = (a << 24) | (w << 16) | (w << 8) | w;          /* premultiplied */
        }
    xcb_render_query_pict_formats_reply_t *fr = xcb_render_query_pict_formats_reply(g_xc, xcb_render_query_pict_formats(g_xc), NULL);
    if (!fr) return;
    xcb_render_pictformat_t fmt = 0;
    for (xcb_render_pictforminfo_iterator_t it = xcb_render_query_pict_formats_formats_iterator(fr); it.rem; xcb_render_pictforminfo_next(&it)) {
        xcb_render_pictforminfo_t *f = it.data;
        if (f->type == XCB_RENDER_PICT_TYPE_DIRECT && f->depth == 32 && f->direct.alpha_mask == 0xFF && f->direct.alpha_shift == 24 &&
            f->direct.red_shift == 16 && f->direct.green_shift == 8 && f->direct.blue_shift == 0) { fmt = f->id; break; }
    }
    free(fr);
    if (!fmt) return;
    xcb_window_t root = g_xscreen->root;
    xcb_pixmap_t pm = xcb_generate_id(g_xc); xcb_create_pixmap(g_xc, 32, pm, root, W, H);
    xcb_gcontext_t gc = xcb_generate_id(g_xc); xcb_create_gc(g_xc, gc, pm, 0, NULL);
    xcb_put_image(g_xc, XCB_IMAGE_FORMAT_Z_PIXMAP, pm, gc, W, H, 0, 0, 0, 32, sizeof px, (const uint8_t *)px);
    xcb_render_picture_t pic = xcb_generate_id(g_xc); xcb_render_create_picture(g_xc, pic, pm, fmt, 0, NULL);
    xcb_cursor_t cur = xcb_generate_id(g_xc); xcb_render_create_cursor(g_xc, cur, pic, 2, 2);
    xcb_change_window_attributes(g_xc, root, XCB_CW_CURSOR, &cur);
    xcb_render_free_picture(g_xc, pic); xcb_free_gc(g_xc, gc); xcb_free_pixmap(g_xc, pm);
}

/* ── start-up ──────────────────────────────────────────────────────────── */
static void xwm_init(int fd) {
    g_xc = xcb_connect_to_fd(fd, NULL);
    if (xcb_connection_has_error(g_xc)) { fprintf(stderr, "hyena-wl: cannot connect to Xwayland\n"); xcb_disconnect(g_xc); g_xc = 0; return; }
    g_xscreen = xcb_setup_roots_iterator(xcb_get_setup(g_xc)).data;
    xcb_intern_atom_cookie_t ck[A_COUNT];
    for (int i = 0; i < A_COUNT; i++) ck[i] = xcb_intern_atom(g_xc, 0, (uint16_t)strlen(k_atom_names[i]), k_atom_names[i]);
    for (int i = 0; i < A_COUNT; i++) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(g_xc, ck[i], NULL);
        A[i] = r ? r->atom : XCB_ATOM_NONE; free(r);
    }
    xcb_window_t root = g_xscreen->root;
    uint32_t events = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_PROPERTY_CHANGE;
    xcb_generic_error_t *err = xcb_request_check(g_xc, xcb_change_window_attributes_checked(g_xc, root, XCB_CW_EVENT_MASK, &events));
    if (err) { fprintf(stderr, "hyena-wl: another X window manager is running\n"); free(err); }
    xcb_composite_redirect_subwindows(g_xc, root, XCB_COMPOSITE_REDIRECT_MANUAL);
    set_root_cursor();

    g_xwm_win = xcb_generate_id(g_xc);                   /* EWMH: the WM's check window */
    uint32_t wm_events = XCB_EVENT_MASK_PROPERTY_CHANGE;  /* INCR transfers to us */
    xcb_create_window(g_xc, XCB_COPY_FROM_PARENT, g_xwm_win, root, -1, -1, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, g_xscreen->root_visual, XCB_CW_EVENT_MASK, &wm_events);
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, root, A[A_NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW, 32, 1, &g_xwm_win);
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xwm_win, A[A_NET_SUPPORTING_WM_CHECK], XCB_ATOM_WINDOW, 32, 1, &g_xwm_win);
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, g_xwm_win, A[A_NET_WM_NAME], A[A_UTF8_STRING], 8, 7, "HyenaOS");
    xcb_set_selection_owner(g_xc, g_xwm_win, A[A_WM_S0], XCB_CURRENT_TIME);
    xcb_set_selection_owner(g_xc, g_xwm_win, A[A_NET_WM_CM_S0], XCB_CURRENT_TIME);
    xcb_atom_t supported[] = { A[A_NET_SUPPORTED], A[A_NET_SUPPORTING_WM_CHECK], A[A_NET_ACTIVE_WINDOW], A[A_NET_WM_NAME],
                               A[A_NET_WM_STATE], A[A_NET_WM_STATE_FULLSCREEN], A[A_NET_WM_STATE_MAXIMIZED_VERT],
                               A[A_NET_WM_STATE_MAXIMIZED_HORZ], A[A_NET_WM_STATE_HIDDEN], A[A_NET_WM_STATE_FOCUSED],
                               A[A_NET_WM_MOVERESIZE], A[A_NET_CLIENT_LIST], A[A_NET_CLOSE_WINDOW], A[A_NET_WM_WINDOW_TYPE] };
    xcb_change_property(g_xc, XCB_PROP_MODE_REPLACE, root, A[A_NET_SUPPORTED], XCB_ATOM_ATOM, 32,
                        sizeof supported / sizeof *supported, supported);
    const xcb_query_extension_reply_t *xf = xcb_get_extension_data(g_xc, &xcb_xfixes_id);
    if (xf && xf->present) {                             /* who owns CLIPBOARD, as it changes */
        free(xcb_xfixes_query_version_reply(g_xc, xcb_xfixes_query_version(g_xc, 5, 0), NULL));
        g_xfixes_ev = xf->first_event;
        xcb_xfixes_select_selection_input(g_xc, g_xwm_win, A[A_CLIPBOARD],
            XCB_XFIXES_SELECTION_EVENT_MASK_SET_SELECTION_OWNER | XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_WINDOW_DESTROY |
            XCB_XFIXES_SELECTION_EVENT_MASK_SELECTION_CLIENT_CLOSE);
    }
    struct stat cst;                                     /* text already on the clipboard */
    if (stat("/dev/clipboard", &cst) == 0 && cst.st_size > 0) xwm_take_clipboard();
    xcb_flush(g_xc);
    g_xc_src = wl_event_loop_add_fd(wl_display_get_event_loop(g_display), xcb_get_file_descriptor(g_xc),
                                    WL_EVENT_READABLE, xwm_dispatch, NULL);
    fprintf(stderr, "hyena-wl: X11 on :0 (Xwayland, rootless)\n");
}
static int xwm_ready(int fd, uint32_t mask, void *data) {
    (void)mask; (void)data;
    char buf[16]; ssize_t n = read(fd, buf, sizeof buf - 1);
    wl_event_source_remove(g_xready_src); g_xready_src = 0;
    close(fd);
    if (n <= 0) { fprintf(stderr, "hyena-wl: Xwayland did not start\n"); return 0; }
    xwm_init(g_xwm_fd);
    return 0;
}
static int xwm_sigchld(int sig, void *data) {
    (void)sig; (void)data;
    int st; pid_t p;
    while ((p = waitpid(-1, &st, WNOHANG)) > 0)
        if (p == g_xwl_pid) { fprintf(stderr, "hyena-wl: Xwayland exited (%d)\n", st); g_xwl_pid = 0; g_xwl_client = 0; }
    return 0;
}
/* A lock or socket left by an X server that is no longer running. */
static void clear_stale_display(int d) {
    char lock[64], sock[64]; snprintf(lock, sizeof lock, "/tmp/.X%d-lock", d); snprintf(sock, sizeof sock, "/tmp/.X11-unix/X%d", d);
    FILE *f = fopen(lock, "r");
    if (f) {
        int pid = 0; if (fscanf(f, "%d", &pid) != 1) pid = 0;
        fclose(f);
        char comm[64] = "", path[64]; snprintf(path, sizeof path, "/proc/%d/comm", pid);
        FILE *c = pid > 0 ? fopen(path, "r") : 0;
        if (c) { if (!fgets(comm, sizeof comm, c)) comm[0] = 0; fclose(c); }
        if (strncmp(comm, "Xwayland", 8) == 0) return;   /* alive */
        unlink(lock);
    }
    unlink(sock);
}
static void xwayland_start(void) {
    wl_list_init(&g_xwins);
    if (getenv("HYENA_NO_X") || access("/usr/bin/Xwayland", X_OK) != 0) return;
    mkdir("/tmp/.X11-unix", 01777); chmod("/tmp/.X11-unix", 01777);
    clear_stale_display(0);
    int wl[2], wm[2], ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wl) < 0) return;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, wm) < 0) { close(wl[0]); close(wl[1]); return; }
    if (pipe2(ready, O_CLOEXEC) < 0) { close(wl[0]); close(wl[1]); close(wm[0]); close(wm[1]); return; }
    wl_event_loop_add_signal(wl_display_get_event_loop(g_display), SIGCHLD, xwm_sigchld, NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int keep[3] = { wl[1], wm[1], ready[1] };
        for (int i = 0; i < 3; i++) fcntl(keep[i], F_SETFD, 0);   /* inherited by Xwayland */
        char s_wl[16], s_wm[16], s_ready[16];
        snprintf(s_wl, sizeof s_wl, "%d", wl[1]); snprintf(s_wm, sizeof s_wm, "%d", wm[1]); snprintf(s_ready, sizeof s_ready, "%d", ready[1]);
        setenv("WAYLAND_SOCKET", s_wl, 1);
        unsetenv("DISPLAY");
        execl("/usr/bin/Xwayland", "Xwayland", ":0", "-rootless", "-wm", s_wm, "-displayfd", s_ready,
              "-nolisten", "tcp", (char *)NULL);
        _exit(127);
    }
    close(wl[1]); close(wm[1]); close(ready[1]);
    if (pid < 0) { close(wl[0]); close(wm[0]); close(ready[0]); return; }
    g_xwl_pid = pid;
    g_xwl_client = wl_client_create(g_display, wl[0]);
    g_xwm_fd = wm[0];
    g_xready_src = wl_event_loop_add_fd(wl_display_get_event_loop(g_display), ready[0], WL_EVENT_READABLE, xwm_ready, NULL);
    setenv("DISPLAY", ":0", 1);
}
