/* arm64_input.c — input subsystem of the ARM64 core.
 *
 * Receives raw evdev events from virtio-input (in IRQ context) and:
 *   • KEYBOARD → translates Linux keycodes into characters plus the WM's
 *     synthetic codes (Cmd/Super+Tab, Cmd+Space, arrows…) and pushes them on
 *     the input queue drained by the window server, which routes them to the
 *     focused window (the kernel shell reads its keys through kb_getchar()).
 *     RAW events for graphical apps are queued too (x86 format: set-1
 *     scancode | pressed<<8 | extended<<9).
 *   • TABLET/MOUSE → absolute coordinates (0..32767) scaled to the screen; on
 *     SYN_REPORT a pointer event is queued (consecutive motions coalesce) and
 *     the cursor moves immediately; wheel → scroll event.
 *   • CURSOR → it is an overlay drawn by the presenter (fb_present): it never
 *     touches the backbuffer, so there is no pixel save/restore and no smearing. */
#include <stdint.h>

extern void wm_service(void);
extern void task_sleep_ticks(uint64_t n);
extern uint32_t fb_width(void);
extern uint32_t fb_height(void);

/* ── Linux input codes ───────────────────────────────────────────────────── */
#define EV_SYN 0
#define EV_KEY 1
#define EV_REL 2
#define EV_ABS 3
#define REL_WHEEL  8
#define ABS_X 0
#define ABS_Y 1
#define BTN_LEFT   0x110
#define BTN_RIGHT  0x111
#define BTN_MIDDLE 0x112

#define K_TAB 15
#define K_LCTRL 29
#define K_LSHIFT 42
#define K_RSHIFT 54
#define K_LALT 56
#define K_SPACE 57
#define K_CAPS 58
#define K_F1 59
#define K_F2 60
#define K_F3 61
#define K_F4 62
#define K_KPENTER 96
#define K_RCTRL 97
#define K_RALT 100
#define K_HOME 102
#define K_UP 103
#define K_PGUP 104
#define K_LEFT 105
#define K_RIGHT 106
#define K_END 107
#define K_DOWN 108
#define K_PGDN 109
#define K_DELETE 111
#define K_LMETA 125
#define K_RMETA 126

/* Synthetic codes (must match wm.c / shell.c) */
#define KEY_UP    '\x11'
#define KEY_DOWN  '\x12'
#define KEY_LEFT  '\x1C'
#define KEY_RIGHT '\x1D'
#define KEY_HOME  '\x01'
#define KEY_END   '\x05'
#define KEY_SWITCHER    '\x14'
#define KEY_SW_COMMIT   '\x15'
#define KEY_CLOSE       '\x1E'
#define KEY_SUPER       '\x1F'
#define KEY_MINIMIZE    '\x87'
#define KEY_SETTINGS    '\x88'
#define KEY_NEW_TERM    '\x0E'
#define KEY_CTRL_L      '\x0C'
#define KEY_SNAP_LEFT   '\x89'
#define KEY_SNAP_RIGHT  '\x8A'
#define KEY_SNAP_MAX    '\x8B'
#define KEY_SNAP_REST   '\x8C'
#define KEY_FULLSCREEN  '\x92'                         /* Ctrl+Cmd+F */
#define KEY_MISSION     '\x8D'
#define KEY_SPOTLIGHT   '\x8E'
#define KEY_LAUNCHPAD   '\x8F'
#define KEY_F2CODE      '\x1A'

/* ── Character ring (consumed by kb_getchar) ─────────────────────────────── */
#define KB_BUF 256
static volatile char     kb_buf[KB_BUF];
static volatile uint32_t kb_head = 0, kb_tail = 0;
void kb_putchar(char c) {
    uint32_t n = (kb_head + 1) % KB_BUF;
    if (n != kb_tail) { kb_buf[kb_head] = c; kb_head = n; }
}
void kb_flush(void) { kb_tail = kb_head; }
int  kb_has_char(void) { return kb_head != kb_tail; }

/* ── Window-server input queue (IRQ → compositor task) ─────────────────── *
 * type 1 = key (a = code, b = Linux keycode, c = 1 for system shortcuts),
 * 2 = pointer (a = x, b = y, c = buttons), 3 = scroll (a = delta),
 * 4 = key for terminals (a = Linux keycode, b = modifiers, c = character).  Producer: IRQ context.  Consumer: compositor task,
 * which pops with IRQs masked for the few instructions of the dequeue. */
#define INQ 256
typedef struct { int type, a, b, c; } inev_t;
static volatile inev_t inq[INQ];
static volatile uint32_t inq_head, inq_tail;
static void input_push(int type, int a, int b, int c) {
    uint32_t last = (inq_head + INQ - 1) % INQ;
    if (type == 2 && inq_head != inq_tail && inq[last].type == 2 && inq[last].c == c) {
        inq[last].a = a; inq[last].b = b;            /* coalesce pure motion */
        return;
    }
    uint32_t n = (inq_head + 1) % INQ;
    if (n == inq_tail) return;                       /* full: drop */
    inq[inq_head].type = type; inq[inq_head].a = a; inq[inq_head].b = b; inq[inq_head].c = c;
    inq_head = n;
}
int input_pop(int *type, int *a, int *b, int *c) {
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    int ok = 0;
    if (inq_tail != inq_head) {
        *type = inq[inq_tail].type; *a = inq[inq_tail].a; *b = inq[inq_tail].b; *c = inq[inq_tail].c;
        inq_tail = (inq_tail + 1) % INQ; ok = 1;
    }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    return ok;
}
static uint16_t g_cur_code;                       /* key being translated   */
static void emit(char c) { input_push(1, (uint8_t)c, g_cur_code, 0); }
/* System shortcut: handled by the window server even over a terminal. */
static void emit_sys(char c) { input_push(1, (uint8_t)c, g_cur_code, 1); }

/* ── RAW event queue (for graphical apps: games, etc.) ───────────────────── */
static volatile uint16_t kb_raw[64];
static volatile int kb_raw_head = 0, kb_raw_tail = 0;
static void kb_raw_push(uint16_t ev) {
    int nh = (kb_raw_head + 1) & 63;
    if (nh != kb_raw_tail) { kb_raw[kb_raw_head] = ev; kb_raw_head = nh; }
}
int kb_get_rawevent(void) {
    if (kb_raw_tail == kb_raw_head) return -1;
    uint16_t ev = kb_raw[kb_raw_tail];
    kb_raw_tail = (kb_raw_tail + 1) & 63;
    return (int)ev;
}

/* ── Foreground task (Ctrl+C) / layout ───────────────────────────────────── */
static volatile int32_t fg_tid = -1;
void    kb_set_foreground(int32_t tid) { fg_tid = tid; }
int32_t kb_get_foreground(void)        { return fg_tid; }
static int g_layout = 0;
void        kb_set_layout(int layout) { g_layout = layout; }
const char *kb_get_layout_name(void)  { return g_layout ? "it" : "us"; }
__attribute__((weak)) void arm_kill_foreground(int32_t tid) { (void)tid; }

/* ── Linux keycode → ASCII maps (main block == PS/2 set-1) ───────────────── */
static const char kmap[58] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n', 0, 'a','s',
    'd','f','g','h','j','k','l',';','\'','`', 0, '\\','z','x','c','v',
    'b','n','m',',','.','/', 0, '*', 0, ' ',
};
static const char kmap_sh[58] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0, 'A','S',
    'D','F','G','H','J','K','L',':','"','~', 0, '|','Z','X','C','V',
    'B','N','M','<','>','?', 0, '*', 0, ' ',
};

static int shift_held, ctrl_held, alt_held, super_held, caps_on;
static int super_combo, super_tab, alt_tab;

/* Set-1 scancode for RAW events (Linux keycodes < 89 are identical). */
static uint16_t raw_code(uint16_t code, int *ext) {
    *ext = 0;
    if (code < 89) return code;
    *ext = 1;
    switch (code) {
    case K_UP: return 0x48; case K_DOWN: return 0x50;
    case K_LEFT: return 0x4B; case K_RIGHT: return 0x4D;
    case K_HOME: return 0x47; case K_END: return 0x4F;
    case K_PGUP: return 0x49; case K_PGDN: return 0x51;
    case K_DELETE: return 0x53; case K_RCTRL: return 0x1D;
    case K_RALT: return 0x38; case K_KPENTER: return 0x1C;
    case K_LMETA: return 0x5B; case K_RMETA: return 0x5C;
    }
    return 0;
}

int input_modifiers(void) {      /* bit0 shift, bit1 ctrl, bit2 alt, bit3 super */
    return (shift_held ? 1 : 0) | (ctrl_held ? 2 : 0) | (alt_held ? 4 : 0) | (super_held ? 8 : 0);
}

static void key_event(uint16_t code, int32_t val) {
    int press = (val != 0);            /* 1 = press, 2 = autorepeat */
    /* Raw transitions for graphical apps — except the presses the system
     * itself handles (⌘Q, ⌘Tab, ⌘Space, Alt+Tab, ⌃↑ …): an app must not act
     * on those as well. */
    int sys_combo = press && (
        (super_held && (code == K_TAB || code == 16 || code == 17 || code == 50 || code == 35 ||
                        code == K_SPACE || code == 51 || code == 49 || code == K_LEFT ||
                        code == K_RIGHT || code == K_UP || code == K_DOWN)) ||
        (alt_held && (code == K_TAB || code == K_F4)) || (ctrl_held && code == K_UP));
    if (val != 2 && !sys_combo) { int ext; uint16_t sc = raw_code(code, &ext);
        if (sc) kb_raw_push((uint16_t)(sc | (press ? 0x100 : 0) | (ext ? 0x200 : 0))); }

    g_cur_code = code;
    switch (code) {
    case K_LSHIFT: case K_RSHIFT: shift_held = press; return;
    case K_LCTRL:  case K_RCTRL:  ctrl_held  = press; return;
    case K_CAPS: if (val == 1) caps_on ^= 1; return;
    case K_LALT: case K_RALT:
        if (!press && alt_tab) { emit_sys(KEY_SW_COMMIT); alt_tab = 0; }
        alt_held = press; return;
    case K_LMETA: case K_RMETA:
        if (press) { if (val == 1) { super_held = 1; super_combo = 0; } }
        else {
            if (super_tab) { emit_sys(KEY_SW_COMMIT); super_tab = 0; }
            else if (!super_combo) emit_sys(KEY_SUPER);   /* lone Cmd → Launchpad */
            super_held = 0; super_combo = 0;
        }
        return;
    }
    if (!press) return;

    /* ── Cmd/Super shortcuts (macOS style) ───────────────────────────────── */
    if (super_held) {
        super_combo = 1;
        switch (code) {
        case K_TAB:   super_tab = 1; emit_sys(KEY_SWITCHER); return;
        case 16: case 17: emit_sys(KEY_CLOSE); return;          /* Cmd+Q / Cmd+W */
        case 33: if (ctrl_held) { emit_sys(KEY_FULLSCREEN); return; } break;   /* Ctrl+Cmd+F */
        case 50: case 35: emit_sys(KEY_MINIMIZE); return;       /* Cmd+M / Cmd+H */
        case K_SPACE: emit_sys(KEY_SPOTLIGHT); return;          /* Cmd+Space     */
        case 51: emit_sys(KEY_SETTINGS); return;                /* Cmd+,         */
        case 46: emit_sys('\x90'); return;                      /* Cmd+C: copy   */
        case 47: emit_sys('\x91'); return;                      /* Cmd+V: paste  */
        case 49: emit_sys(KEY_NEW_TERM); return;                /* Cmd+N         */
        case K_LEFT:  emit_sys(KEY_SNAP_LEFT);  return;
        case K_RIGHT: emit_sys(KEY_SNAP_RIGHT); return;
        case K_UP:    emit_sys(KEY_SNAP_MAX);   return;
        case K_DOWN:  emit_sys(KEY_SNAP_REST);  return;
        }
        return;
    }
    if (alt_held && code == K_TAB) { alt_tab = 1; emit_sys(KEY_SWITCHER); return; }
    if (alt_held && code == K_F4)  { emit_sys(KEY_CLOSE); return; }

    /* terminals get every other key with its modifiers (xterm encoding) */
    {
        char ch = 0;
        if (code < sizeof kmap) {
            int sh = shift_held; char base = kmap[code];
            if (caps_on && base >= 'a' && base <= 'z') sh = !sh;
            ch = sh ? kmap_sh[code] : base;
        }
        if (!(ctrl_held && code == K_UP))
            input_push(4, code, (shift_held ? 1 : 0) | (ctrl_held ? 2 : 0) | (alt_held ? 4 : 0), (uint8_t)ch);
    }
    switch (code) {
    case K_UP:    if (ctrl_held) emit_sys(KEY_MISSION); else emit(KEY_UP); return;
    case K_DOWN:  emit(KEY_DOWN);  return;
    case K_LEFT:  emit(KEY_LEFT);  return;
    case K_RIGHT: emit(KEY_RIGHT); return;
    case K_HOME:  emit(KEY_HOME);  return;
    case K_END:   emit(KEY_END);   return;
    case K_DELETE: emit('\x7F'); return;
    case K_KPENTER: emit('\n'); return;
    case K_F2: emit(KEY_F2CODE); return;
    case K_F3: emit_sys(KEY_MISSION); return;               /* F3 = Mission Control */
    case K_F4: emit_sys(KEY_LAUNCHPAD); return;             /* F4 = Launchpad       */
    }
    if (ctrl_held) {
        switch (code) {
        case 46: /* Ctrl+C */
            if (fg_tid >= 0) { arm_kill_foreground(fg_tid); fg_tid = -1; }
            emit('\x03'); return;
        case 38: emit(KEY_CTRL_L); return;   /* Ctrl+L */
        case 31: emit('\x13'); return;       /* Ctrl+S */
        case 45: emit('\x18'); return;       /* Ctrl+X */
        case 37: emit('\x0B'); return;       /* Ctrl+K */
        case 32: emit('\x04'); return;       /* Ctrl+D */
        case 30: emit(KEY_HOME); return;     /* Ctrl+A */
        case 18: emit(KEY_END); return;      /* Ctrl+E */
        }
        return;
    }
    if (code < sizeof kmap) {
        int sh = shift_held;
        char base = kmap[code];
        if (caps_on && base >= 'a' && base <= 'z') sh = !sh;
        char c = sh ? kmap_sh[code] : base;
        if (c) emit(c);
    }
}

/* ── Pointer ─────────────────────────────────────────────────────────────── */
static int32_t  g_mx = 960, g_my = 540;       /* committed cursor position   */
static int32_t  g_px = 960, g_py = 540;       /* pending (before SYN_REPORT) */
static uint8_t  g_btn = 0, g_btn_new = 0;
static int      g_wheel = 0;
static int      g_ptr_dirty = 0;
static volatile int g_cur_moved = 1;          /* presenter must redraw cursor */
static int32_t  g_cur_drawn_x = -1000, g_cur_drawn_y = -1000;
static int      g_cursor_visible = 0;
static int      g_cursor_hidden = 0;          /* e.g. lock screen typing      */

int32_t mouse_get_x(void)       { return g_mx; }
int32_t mouse_get_y(void)       { return g_my; }
uint8_t mouse_get_buttons(void) { return g_btn; }
int     mouse_intellimouse(void){ return 1; }
void    cursor_refresh(void)    { g_cur_moved = 1; }
void    cursor_set_hidden(int h){ g_cursor_hidden = h; g_cur_moved = 1; }

static void pointer_commit(void) {
    if (g_wheel) { input_push(3, g_wheel, 0, 0); g_wheel = 0; }
    if (!g_ptr_dirty) return;
    g_ptr_dirty = 0;
    g_mx = g_px; g_my = g_py; g_btn = g_btn_new;
    g_cursor_visible = 1;
    input_push(2, g_mx, g_my, g_btn);
    g_cur_moved = 1;
}

/* Single entry point: called by virtio_input.c for every event (IRQ context). */
void input_dispatch(uint16_t type, uint16_t code, int32_t value) {
    switch (type) {
    case EV_KEY:
        if (code == BTN_LEFT || code == BTN_RIGHT || code == BTN_MIDDLE) {
            uint8_t bit = code == BTN_LEFT ? 1 : code == BTN_RIGHT ? 2 : 4;
            if (value) g_btn_new |= bit; else g_btn_new &= (uint8_t)~bit;
            g_ptr_dirty = 1;
        } else {
            key_event(code, value);
        }
        break;
    case EV_ABS: {
        int32_t sw = (int32_t)fb_width(), sh = (int32_t)fb_height();
        if (code == ABS_X) g_px = (int32_t)((int64_t)value * sw / 32768);
        if (code == ABS_Y) g_py = (int32_t)((int64_t)value * sh / 32768);
        if (g_px >= sw) g_px = sw - 1;
        if (g_py >= sh) g_py = sh - 1;
        g_ptr_dirty = 1;
        break;
    }
    case EV_REL:
        if (code == REL_WHEEL) g_wheel += value;
        else if (code == 0 || code == 1) {           /* a mouse: relative motion, kept on screen */
            int32_t sw = (int32_t)fb_width(), sh = (int32_t)fb_height();
            if (code == 0) g_px += value; else g_py += value;
            if (g_px < 0) g_px = 0;
            if (g_py < 0) g_py = 0;
            if (g_px >= sw) g_px = sw - 1;
            if (g_py >= sh) g_py = sh - 1;
            g_ptr_dirty = 1;
        }
        break;
    case EV_SYN:
        pointer_commit();
        break;
    }
}

/* ── Cursor: macOS-style arrow (black outline, white fill, soft shadow) ──── */
#define CUR_W 13
#define CUR_H 21
static const char *const cur_shape[CUR_H] = {
    "B",
    "BB",
    "BWB",
    "BWWB",
    "BWWWB",
    "BWWWWB",
    "BWWWWWB",
    "BWWWWWWB",
    "BWWWWWWWB",
    "BWWWWWWWWB",
    "BWWWWWWWWWB",
    "BWWWWWWWWWWB",
    "BWWWWWWBBBBBB",
    "BWWWBWWB",
    "BWWBBWWB",
    "BWB  BWWB",
    "BB   BWWB",
    "B     BWWB",
    "      BWWB",
    "       BWB",
    "       BB",
};
#define CUR_SHX 1   /* shadow offset */
#define CUR_SHY 2
#define CUR_BW (CUR_W + 3)
#define CUR_BH (CUR_H + 4)

static char cur_px(int x, int y) {
    if (y < 0 || y >= CUR_H || x < 0) return ' ';
    const char *r = cur_shape[y];
    for (int i = 0; i <= x; i++) if (!r[i]) return ' ';
    return r[x];
}

/* Client cursor image (premultiplied ARGB, owned by the window server) and
 * its hotspot; NULL = the arrow above.  g_cimg_hidden hides the pointer. */
static const uint32_t *g_cimg; static int g_cw, g_ch, g_chx, g_chy, g_cimg_hidden;
static int g_cur_drawn_w, g_cur_drawn_h;
void cursor_set_image(const uint32_t *img, int w, int h, int hx, int hy, int hidden) {
    g_cimg = (img && w > 0 && h > 0) ? img : 0;
    g_cw = w; g_ch = h; g_chx = hx; g_chy = hy; g_cimg_hidden = hidden;
    g_cur_moved = 1;
}

static int cursor_shown(void) { return g_cursor_visible && !g_cursor_hidden && !g_cimg_hidden; }

/* Box of the cursor at the current position: x, y, w, h (screen-clipped). */
static void cursor_box(int32_t *x, int32_t *y, int32_t *w, int32_t *h) {
    int32_t sw = (int32_t)fb_width(), sh = (int32_t)fb_height();
    if (g_cimg) { *x = g_mx - g_chx; *y = g_my - g_chy; *w = g_cw; *h = g_ch; }
    else { *x = g_mx; *y = g_my; *w = CUR_BW; *h = CUR_BH; }
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > sw) *w = sw - *x;
    if (*y + *h > sh) *h = sh - *y;
    if (*w < 0) *w = 0;
    if (*h < 0) *h = 0;
}

/* Asked by fb.c: current cursor rectangle and, if it moved, the old one. */
int cursor_overlay_rect(uint32_t r[4], uint32_t old_r[4]) {
    r[0] = r[1] = r[2] = r[3] = 0; old_r[0] = old_r[1] = old_r[2] = old_r[3] = 0;
    int32_t bx = 0, by = 0, bw = 0, bh = 0;
    if (cursor_shown()) { cursor_box(&bx, &by, &bw, &bh); r[0] = (uint32_t)bx; r[1] = (uint32_t)by; r[2] = (uint32_t)bw; r[3] = (uint32_t)bh; }
    int moved = g_cur_moved || (cursor_shown() && (bx != g_cur_drawn_x || by != g_cur_drawn_y || bw != g_cur_drawn_w || bh != g_cur_drawn_h));
    if (moved && g_cur_drawn_x > -1000) {
        old_r[0] = (uint32_t)g_cur_drawn_x; old_r[1] = (uint32_t)g_cur_drawn_y;
        old_r[2] = (uint32_t)g_cur_drawn_w; old_r[3] = (uint32_t)g_cur_drawn_h;
    }
    g_cur_moved = 0;
    if (cursor_shown()) { g_cur_drawn_x = bx; g_cur_drawn_y = by; g_cur_drawn_w = bw; g_cur_drawn_h = bh; }
    else g_cur_drawn_x = g_cur_drawn_y = -1000;
    return moved;
}

static inline uint32_t blend(uint32_t bg, uint32_t fg, uint32_t a) {
    uint32_t rb = (((bg & 0xFF00FF) * (255 - a) + (fg & 0xFF00FF) * a) >> 8) & 0xFF00FF;
    uint32_t g  = (((bg & 0x00FF00) * (255 - a) + (fg & 0x00FF00) * a) >> 8) & 0x00FF00;
    return rb | g;
}

/* Draws the cursor onto the SCANOUT (not the backbuffer), clipped to the copied rect. */
void cursor_overlay_draw(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h,
                         uint32_t cx1, uint32_t cy1, uint32_t cx2, uint32_t cy2) {
    if (!cursor_shown()) return;
    if (g_cimg) {                                   /* client image, premultiplied ARGB */
        int32_t ox = g_mx - g_chx, oy = g_my - g_chy;
        for (int y = 0; y < g_ch; y++) {
            int32_t py = oy + y;
            if (py < (int32_t)cy1 || py >= (int32_t)cy2 || py < 0 || py >= (int32_t)h) continue;
            uint32_t *row = (uint32_t *)(fb + (uint64_t)py * pitch);
            for (int x = 0; x < g_cw; x++) {
                int32_t px = ox + x;
                if (px < (int32_t)cx1 || px >= (int32_t)cx2 || px < 0 || px >= (int32_t)w) continue;
                uint32_t sp = g_cimg[y * g_cw + x], a = sp >> 24;
                if (!a) continue;
                if (a == 255) { row[px] = sp & 0xFFFFFF; continue; }
                uint32_t d = row[px], ia = 255 - a;
                uint32_t r = ((sp >> 16) & 255) + (((d >> 16) & 255) * ia) / 255;
                uint32_t g = ((sp >> 8) & 255) + (((d >> 8) & 255) * ia) / 255;
                uint32_t b = (sp & 255) + ((d & 255) * ia) / 255;
                row[px] = ((r > 255 ? 255 : r) << 16) | ((g > 255 ? 255 : g) << 8) | (b > 255 ? 255 : b);
            }
        }
        return;
    }
    int32_t ox = g_cur_drawn_x, oy = g_cur_drawn_y;
    for (int y = 0; y < CUR_BH; y++) {
        int32_t py = oy + y;
        if (py < (int32_t)cy1 || py >= (int32_t)cy2 || py >= (int32_t)h) continue;
        uint32_t *row = (uint32_t *)(fb + (uint64_t)py * pitch);
        for (int x = 0; x < CUR_BW; x++) {
            int32_t px = ox + x;
            if (px < (int32_t)cx1 || px >= (int32_t)cx2 || px >= (int32_t)w) continue;
            char c = cur_px(x, y);
            if (c == 'B') row[px] = 0x00101010;
            else if (c == 'W') row[px] = 0x00FFFFFF;
            else {
                /* soft shadow: the shape shifted down-right plus a 1px lighter halo */
                char s = cur_px(x - CUR_SHX, y - CUR_SHY);
                if (s != ' ') row[px] = blend(row[px], 0, 90);
                else if (cur_px(x - CUR_SHX - 1, y - CUR_SHY) != ' ' ||
                         cur_px(x - CUR_SHX, y - CUR_SHY - 1) != ' ')
                    row[px] = blend(row[px], 0, 40);
            }
        }
    }
}

/* ── kb_getchar: blocks until a character arrives (servicing the WM meanwhile) */
char kb_getchar(void) {
    for (;;) {
        if (kb_head != kb_tail) {
            char c = kb_buf[kb_tail];
            kb_tail = (kb_tail + 1) % KB_BUF;
            return c;
        }
        wm_service();                     /* deferred app spawns from the dock, etc. */
        task_sleep_ticks(1);
    }
}
