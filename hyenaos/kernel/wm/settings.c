/* settings.c — the desktop's user settings, kept in ~/.config/hyenaos/settings
 * ("key=value" lines).  The System Settings app (userland/hyena-settings)
 * edits the file; the desktop re-reads it when it changes (checked every
 * second) and writes it back when the user changes something here (dark mode
 * in Control Center, a wallpaper).
 *
 *   appearance = dark | light
 *   accent     = blue | purple | pink | red | orange | yellow | green | graphite
 *   wallpaper  = a file name in /System/Library/Desktop Pictures
 *   dock_size  = 40 … 80 (icon size in pixels)
 *   dock_magnification = on | off
 *   clock_24h  = on | off
 *   clock_date = on | off                                                  */
#include "wm_internal.h"

extern int  vfs2_read(const char *, uint8_t *, uint32_t *, uint32_t, uint32_t);
extern int  vfs2_write(const char *, const uint8_t *, uint32_t, uint32_t, uint32_t);
extern int  vfs2_mkdir(const char *, uint32_t, uint32_t);
extern int  vfs2_times(const char *, int, uint32_t *, uint32_t *, uint32_t *);
extern int  assets_load_wallpaper(const char *name);

#define SETTINGS "/home/hyena/.config/hyenaos/settings"

int g_dock_icon = 58, g_dock_mag = 100;
int g_clock_24h = 1, g_clock_date = 1;
char g_wallpaper[64] = "savanna-dusk.png";
static char g_accent_name[16] = "blue";
static int g_dark = 1;
static uint32_t g_mtime;

static const struct { const char *name; uint32_t rgb; } k_accents[] = {
    { "blue", 0x0A84FF }, { "purple", 0xBF5AF2 }, { "pink", 0xFF375F }, { "red", 0xFF453A },
    { "orange", 0xFF9F0A }, { "yellow", 0xFFD60A }, { "green", 0x30D158 }, { "graphite", 0x8E8E93 }, { 0, 0 } };
uint32_t settings_accent(void) {
    for (int i = 0; k_accents[i].name; i++) if (str_eq(k_accents[i].name, g_accent_name)) return k_accents[i].rgb;
    return 0x0A84FF;
}

static int on(const char *v) { return str_eq(v, "on") || str_eq(v, "1") || str_eq(v, "true") || str_eq(v, "yes"); }

void settings_save(void) {
    char buf[512]; buf[0] = 0;
    #define ADD(s) do { int n_ = str_len(buf); str_copy(buf + n_, (s), (int)sizeof buf - n_); } while (0)
    ADD("# HyenaOS desktop settings (System Settings writes this file)\n");
    ADD("appearance="); ADD(g_dark ? "dark" : "light"); ADD("\n");
    ADD("accent="); ADD(g_accent_name); ADD("\n");
    ADD("wallpaper="); ADD(g_wallpaper); ADD("\n");
    char num[8]; int v = g_dock_icon, k = 0; char t[8]; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    int n = 0; while (k) num[n++] = t[--k]; num[n] = 0;
    ADD("dock_size="); ADD(num); ADD("\n");
    ADD("dock_magnification="); ADD(g_dock_mag > g_dock_icon ? "on" : "off"); ADD("\n");
    ADD("clock_24h="); ADD(g_clock_24h ? "on" : "off"); ADD("\n");
    ADD("clock_date="); ADD(g_clock_date ? "on" : "off"); ADD("\n");
    #undef ADD
    vfs2_mkdir("/home/hyena/.config", 1000, 1000);
    vfs2_mkdir("/home/hyena/.config/hyenaos", 1000, 1000);
    vfs2_write(SETTINGS, (const uint8_t *)buf, (uint32_t)str_len(buf), 1000, 1000);
    { extern volatile int g_inotify_active; extern void fsnotify(const char *, uint32_t, uint32_t, uint32_t, int, int);
      if (g_inotify_active) { fsnotify(SETTINGS, 0, 0x2, 0, 0, 0); fsnotify(SETTINGS, 0, 0x8, 0, 0, 0); } }   /* IN_MODIFY, IN_CLOSE_WRITE */
    uint32_t a, c; vfs2_times(SETTINGS, 0, &a, &g_mtime, &c);   /* our own write: no reload */
}

/* Applies the file; returns 1 if it was there. */
static int load(void) {
    uint32_t len = 2048; char *buf = kmalloc(len + 1);
    if (!buf) return 0;
    if (vfs2_read(SETTINGS, (uint8_t *)buf, &len, 0, 0) != 1) { kfree(buf); return 0; }
    buf[len] = 0;
    int dark = g_dark, mag = g_dock_mag > g_dock_icon; char wall[64]; str_copy(wall, g_wallpaper, sizeof wall);
    char accent[16]; str_copy(accent, g_accent_name, sizeof accent);
    int dock = g_dock_icon;
    for (char *l = buf; *l; ) {
        char *e = l; while (*e && *e != '\n') e++;
        char save = *e; *e = 0;
        char *eq = l; while (*eq && *eq != '=') eq++;
        if (*l != '#' && *eq) {
            *eq = 0; const char *key = l, *val = eq + 1;
            if (str_eq(key, "appearance")) dark = !str_eq(val, "light");
            else if (str_eq(key, "accent")) str_copy(accent, val, sizeof accent);
            else if (str_eq(key, "wallpaper") && val[0] && val[0] != '/' && val[0] != '.') str_copy(wall, val, sizeof wall);
            else if (str_eq(key, "dock_size")) { int v = 0; for (const char *p = val; *p >= '0' && *p <= '9'; p++) v = v * 10 + (*p - '0'); if (v >= 32 && v <= 96) dock = v; }
            else if (str_eq(key, "dock_magnification")) mag = on(val);
            else if (str_eq(key, "clock_24h")) g_clock_24h = on(val);
            else if (str_eq(key, "clock_date")) g_clock_date = on(val);
            *eq = '=';
        }
        *e = save; l = *e ? e + 1 : e;
    }
    kfree(buf);
    g_dock_icon = dock;
    g_dock_mag = mag ? dock * 100 / 58 + 4 : dock;
    str_copy(g_accent_name, accent, sizeof g_accent_name);
    if (dark != g_dark) g_dark = dark;
    theme_set(g_dark);                                   /* also picks up the accent */
    if (!str_eq(wall, g_wallpaper)) { str_copy(g_wallpaper, wall, sizeof g_wallpaper); assets_load_wallpaper(g_wallpaper); }
    dmg_all();
    return 1;
}
void settings_init(void) {
    uint32_t a, c;
    if (vfs2_times(SETTINGS, 0, &a, &g_mtime, &c) == 1) load();
}
void settings_tick(void) {
    static uint64_t last;
    if (g_ticks - last < 100) return;                     /* once a second */
    last = g_ticks;
    uint32_t a = 0, m = 0, c = 0;
    if (vfs2_times(SETTINGS, 0, &a, &m, &c) != 1 || m == g_mtime) return;
    g_mtime = m;
    load();
}
/* Changes made in the desktop itself (Control Center). */
void settings_set_dark(int dark) { g_dark = dark; theme_set(dark); settings_save(); }
void settings_set_wallpaper(const char *name) {
    str_copy(g_wallpaper, name, sizeof g_wallpaper);
    assets_load_wallpaper(g_wallpaper);
    settings_save();
    dmg_all();
}
