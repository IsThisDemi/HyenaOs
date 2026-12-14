/* apps.c — the desktop shell's application registry.
 *
 * Applications come from freedesktop.org desktop entries, as on every Linux
 * desktop: /usr/share/applications, /usr/local/share/applications and the
 * user's ~/.local/share/applications (a user entry overrides a system one
 * with the same id).  Whatever installs software — apk, hyena-deb (deepin's
 * packages), a user dropping a file — makes it appear in Launchpad, Spotlight
 * and the Dock: the directories are re-read when their modification time
 * changes.  A few entries are built in (Launchpad, the native Terminal, the
 * Trash, the kernel Console).
 *
 * Icons follow the icon-theme specification in a reduced form: the icon name
 * is looked up in the "bloom" theme (deepin's), then "hicolor", "Adwaita" and
 * /usr/share/pixmaps, preferring scalable SVG (rendered with nanosvg) over
 * the largest PNG; images are loaded on first use and kept as 256/128/64/32
 * mipmaps.
 *
 * Windows are matched to their application by the Wayland app_id or X11
 * WM_CLASS that hyena-wl reports (WM_SET_APP_ID), else by the executable of
 * the process that owns them.  A program without a desktop entry still gets
 * an entry while it runs, so it shows up in the Dock and the menu bar.
 *
 * The Dock's pinned applications are kept in ~/.config/hyenaos/dock (one
 * desktop id per line). */
#include "wm_internal.h"

extern int  vfs2_readdir(const char *, void (*)(const char *, int, uint32_t, uint16_t, uint16_t, uint16_t), uint32_t, uint32_t);
extern int  vfs2_read(const char *, uint8_t *, uint32_t *, uint32_t, uint32_t);
extern int  vfs2_stat(const char *, uint32_t *, int *, uint32_t, uint32_t);
extern int  vfs2_write(const char *, const uint8_t *, uint32_t, uint32_t, uint32_t);
extern int  vfs2_mkdir(const char *, uint32_t, uint32_t);
extern int  vfs2_times(const char *, int, uint32_t *, uint32_t *, uint32_t *);
extern uint32_t *svg_render(const char *text, int len, int size);
extern void krealloc_free(void *);

app_t g_apps[MAX_APPS];
int   g_napps;

#define SYSROOT "/data/System/Library"
#define HOME    "/home/hyena"
#define USER_UID 1000

/* ── small string helpers ──────────────────────────────────────────────── */
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int eq_ci_n(const char *a, const char *b, int n) { for (int i = 0; i < n; i++) if (lc(a[i]) != lc(b[i])) return 0; return 1; }
static int eq_ci(const char *a, const char *b) { while (*a && lc(*a) == lc(*b)) { a++; b++; } return !*a && !*b; }
static int starts(const char *s, const char *p) { while (*p && *s == *p) { s++; p++; } return !*p; }
static int ends(const char *s, const char *x) { int a = str_len(s), b = str_len(x); return a >= b && str_eq(s + a - b, x); }
static void cat(char *d, const char *s, int max) { int n = str_len(d); for (int i = 0; s[i] && n < max - 1; i++) d[n++] = s[i]; d[n] = 0; }
static const char *base_of(const char *p) { const char *b = p; for (; *p; p++) if (*p == '/') b = p + 1; return b; }
static const char *strchr_k(const char *s, int c) { for (; *s; s++) if (*s == c) return s; return 0; }
static int exists(const char *p, int *is_dir) { uint32_t sz; int d = 0; int r = vfs2_stat(p, &sz, &d, 0, 0) == 1; if (is_dir) *is_dir = d; return r; }

/* ── built-in entries ──────────────────────────────────────────────────── */
static void builtin(int idx, const char *id, const char *name, const char *icon_id) {
    app_t *a = &g_apps[idx];
    mem_zero(a, sizeof *a);
    a->used = 1; a->kind = AK_BUILTIN;
    str_copy(a->id, id, sizeof a->id); str_copy(a->name, name, sizeof a->name);
    if (icon_id) {                                   /* artwork from the system image */
        static const int mips[4] = { 256, 128, 64, 32 };
        for (int m = 0; m < 4; m++) {
            char path[128]; str_copy(path, SYSROOT "/Icons/", sizeof path); cat(path, icon_id, sizeof path);
            char num[8]; int v = mips[m], k = 0; char t[8]; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            int n = 0; while (k) num[n++] = t[--k]; num[n] = 0;
            cat(path, "-", sizeof path); cat(path, num, sizeof path); cat(path, ".png", sizeof path);
            img_load(path, &a->icon[m]);
        }
        a->icon_state = 1;
    } else a->icon_state = -1;
}

/* ── desktop entries ───────────────────────────────────────────────────── */
static int  g_scan_gen;
typedef struct { char name[96]; } dname_t;
static dname_t *g_dn; static int g_dn_n, g_dn_cap;
static void collect(const char *name, int is_dir, uint32_t sz, uint16_t m, uint16_t u, uint16_t g) {
    (void)sz; (void)m; (void)u; (void)g;
    if (is_dir || !ends(name, ".desktop") || g_dn_n >= g_dn_cap || str_len(name) >= 96) return;
    str_copy(g_dn[g_dn_n++].name, name, 96);
}

/* Value unescaping (\s \n \t \r \\) into out. */
static void unesc(const char *v, int n, char *out, int max) {
    int k = 0;
    for (int i = 0; i < n && k < max - 1; i++) {
        if (v[i] == '\\' && i + 1 < n) {
            char c = v[++i];
            out[k++] = c == 's' ? ' ' : c == 'n' ? ' ' : c == 't' ? ' ' : c == 'r' ? ' ' : c;
        } else out[k++] = v[i];
    }
    out[k] = 0;
}
/* Is `desk` listed in a ';'-separated list? */
static int in_list(const char *list, const char *desk) {
    const char *p = list;
    while (*p) {
        const char *e = p; while (*e && *e != ';') e++;
        int n = (int)(e - p), m = str_len(desk), same = n == m;
        for (int i = 0; same && i < n; i++) same = lc(p[i]) == lc(desk[i]);
        if (same) return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}
/* The program an Exec line runs (first word, "env VAR=x" skipped), basename. */
static void exec_bin(const char *exec, char *out, int max) {
    const char *p = exec;
    for (;;) {
        while (*p == ' ') p++;
        char w[160]; int k = 0; char q = 0;
        while (*p && (q || *p != ' ') && k < 159) {
            if ((*p == '"' || *p == '\'') && !q) { q = *p++; continue; }
            if (*p == q) { q = 0; p++; continue; }
            w[k++] = *p++;
        }
        w[k] = 0;
        if (!k) { out[0] = 0; return; }
        if (str_eq(w, "env") || (strchr_k(w, '=') && !strchr_k(w, '/'))) continue;
        str_copy(out, base_of(w), max);
        return;
    }
}
static int on_path(const char *prog) {
    if (prog[0] == '/') return exists(prog, 0);
    static const char *dirs[] = { "/usr/local/bin/", "/usr/bin/", "/bin/", "/usr/sbin/", "/sbin/", 0 };
    for (int i = 0; dirs[i]; i++) { char p[192]; str_copy(p, dirs[i], sizeof p); cat(p, prog, sizeof p); if (exists(p, 0)) return 1; }
    return 0;
}

static int find_slot(const char *id) {
    for (int i = 0; i < g_napps; i++) if (g_apps[i].used && str_eq(g_apps[i].id, id)) return i;
    return -1;
}
static int new_slot(void) {
    for (int i = APP_BUILTINS; i < g_napps; i++) if (!g_apps[i].used) return i;
    if (g_napps < MAX_APPS) return g_napps++;
    return -1;
}
static void drop_icons(app_t *a) { for (int m = 0; m < 4; m++) img_free(&a->icon[m]); a->icon_state = 0; }

/* Parses one desktop file into the registry (id = file name without .desktop). */
static void load_entry(const char *dir, const char *fname) {
    char path[224]; str_copy(path, dir, sizeof path); cat(path, "/", sizeof path); cat(path, fname, sizeof path);
    uint32_t len = 32768; char *buf = kmalloc(len + 1);
    if (!buf) return;
    if (vfs2_read(path, (uint8_t *)buf, &len, 0, 0) != 1) { kfree(buf); return; }
    buf[len] = 0;
    app_t e; mem_zero(&e, sizeof e);
    char type[32] = "", only[128] = "", notin[128] = "", tryexec[128] = "", cats[96] = "", kw[128] = "", comment[96] = "";
    int nodisplay = 0, hidden = 0, in_group = 0;
    for (char *l = buf; *l; ) {
        char *eol = l; while (*eol && *eol != '\n') eol++;
        char save = *eol; *eol = 0;
        char *s = l; while (*s == ' ' || *s == '\t') s++;
        if (*s == '[') in_group = starts(s, "[Desktop Entry]");
        else if (in_group && *s && *s != '#') {
            char *eqp = s; while (*eqp && *eqp != '=') eqp++;
            if (*eqp) {
                char *ke = eqp; while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
                char key[48]; int kn = (int)(ke - s); if (kn > 47) kn = 47;
                for (int i = 0; i < kn; i++) key[i] = s[i]; key[kn] = 0;
                char *v = eqp + 1; while (*v == ' ' || *v == '\t') v++;
                int vn = (int)(eol - v); while (vn > 0 && (v[vn - 1] == '\r' || v[vn - 1] == ' ')) vn--;
                if (str_eq(key, "Type")) unesc(v, vn, type, sizeof type);
                else if (str_eq(key, "Name")) unesc(v, vn, e.name, sizeof e.name);
                else if (str_eq(key, "GenericName")) unesc(v, vn, e.generic, sizeof e.generic);
                else if (str_eq(key, "Comment")) unesc(v, vn, comment, sizeof comment);
                else if (str_eq(key, "Exec")) unesc(v, vn, e.exec, sizeof e.exec);
                else if (str_eq(key, "TryExec")) unesc(v, vn, tryexec, sizeof tryexec);
                else if (str_eq(key, "Icon")) unesc(v, vn, e.icon_name, sizeof e.icon_name);
                else if (str_eq(key, "StartupWMClass")) unesc(v, vn, e.wmclass, sizeof e.wmclass);
                else if (str_eq(key, "Categories")) unesc(v, vn, cats, sizeof cats);
                else if (str_eq(key, "Keywords")) unesc(v, vn, kw, sizeof kw);
                else if (str_eq(key, "OnlyShowIn")) unesc(v, vn, only, sizeof only);
                else if (str_eq(key, "NotShowIn")) unesc(v, vn, notin, sizeof notin);
                else if (str_eq(key, "NoDisplay")) nodisplay = vn >= 4 && starts(v, "true");
                else if (str_eq(key, "Hidden")) hidden = vn >= 4 && starts(v, "true");
                else if (str_eq(key, "Terminal")) e.terminal = vn >= 4 && starts(v, "true");
            }
        }
        *eol = save;
        l = *eol ? eol + 1 : eol;
    }
    kfree(buf);
    if (!str_eq(type, "Application") || !e.name[0] || !e.exec[0]) return;
    if (hidden) return;                                     /* "deleted" by the user or the system */
    if (tryexec[0] && !on_path(tryexec)) return;            /* not actually installed */
    char id[64]; str_copy(id, fname, sizeof id); id[str_len(id) - 8 < 0 ? 0 : str_len(id) - 8] = 0;
    e.hidden = nodisplay || (only[0] && !in_list(only, "HyenaOS")) || in_list(notin, "HyenaOS");
    str_copy(e.id, id, sizeof e.id);
    exec_bin(e.exec, e.bin, sizeof e.bin);
    str_copy(e.keywords, e.generic, sizeof e.keywords);
    cat(e.keywords, ";", sizeof e.keywords); cat(e.keywords, kw, sizeof e.keywords);
    cat(e.keywords, ";", sizeof e.keywords); cat(e.keywords, comment, sizeof e.keywords);
    cat(e.keywords, ";", sizeof e.keywords); cat(e.keywords, cats, sizeof e.keywords);
    int i = find_slot(id);
    if (i < 0) i = new_slot();
    if (i < 0) return;
    app_t *a = &g_apps[i];
    if (a->used && str_eq(a->icon_name, e.icon_name) && a->icon_state) {   /* keep loaded artwork */
        for (int m = 0; m < 4; m++) e.icon[m] = a->icon[m];
        e.icon_state = a->icon_state; str_copy(e.icon_path, a->icon_path, sizeof e.icon_path);
    } else if (a->used) drop_icons(a);
    e.used = 1; e.kind = AK_DESKTOP; e.seen = g_scan_gen;
    *a = e;
}

/* ── icon lookup ───────────────────────────────────────────────────────── */
/* For every app still without an icon file, one pass over each candidate
 * directory (readdir), best score wins: theme order first, then SVG, then
 * the largest PNG. */
static const char *const k_themes[] = { "bloom", "hicolor", "Adwaita", "AdwaitaLegacy", 0 };
static int  g_want[MAX_APPS], g_nwant, g_best[MAX_APPS];
static char g_cur_dir[160]; static int g_cur_score, g_cur_theme;
static void icon_seen(const char *name, int is_dir, uint32_t sz, uint16_t m, uint16_t u, uint16_t g) {
    (void)sz; (void)m; (void)u; (void)g;
    if (is_dir) return;
    int svg = ends(name, ".svg"), png = ends(name, ".png"), xpm = ends(name, ".xpm");
    if (!svg && !png && !xpm) return;
    int n = str_len(name) - 4;
    for (int k = 0; k < g_nwant; k++) {
        app_t *a = &g_apps[g_want[k]];
        if (str_len(a->icon_name) != n || g_cur_theme < a->theme_skip) continue;
        int same = 1; for (int i = 0; same && i < n; i++) same = a->icon_name[i] == name[i];
        if (!same) continue;
        int score = g_cur_score + (svg ? 2000 : xpm ? -1 : 0);
        if (score <= g_best[k]) continue;
        g_best[k] = score;
        str_copy(a->icon_path, g_cur_dir, sizeof a->icon_path); cat(a->icon_path, "/", sizeof a->icon_path);
        cat(a->icon_path, name, sizeof a->icon_path);
    }
}
static void scan_icon_dir(const char *dir, int score) {
    int d = 0; if (!exists(dir, &d) || !d) return;
    str_copy(g_cur_dir, dir, sizeof g_cur_dir); g_cur_score = score;
    vfs2_readdir(dir, icon_seen, 0, 0);
}
static void resolve_icons(void) {
    g_nwant = 0;
    for (int i = APP_BUILTINS; i < g_napps; i++) {
        app_t *a = &g_apps[i];
        if (!a->used || a->icon_path[0] || !a->icon_name[0]) continue;
        if (a->icon_name[0] == '/') { str_copy(a->icon_path, a->icon_name, sizeof a->icon_path); continue; }
        if (ends(a->icon_name, ".png") || ends(a->icon_name, ".svg") || ends(a->icon_name, ".xpm")) a->icon_name[str_len(a->icon_name) - 4] = 0;
        g_best[g_nwant] = 0; g_want[g_nwant++] = i;
    }
    if (!g_nwant) return;
    static const int sizes[] = { 512, 256, 192, 128, 96, 72, 64, 48, 32, 0 };
    for (int t = 0; k_themes[t]; t++) {
        int tscore = (10 - t) * 10000;
        g_cur_theme = t;
        char base[96]; str_copy(base, "/usr/share/icons/", sizeof base); cat(base, k_themes[t], sizeof base);
        int d = 0; if (!exists(base, &d) || !d) continue;
        char p[160];
        str_copy(p, base, sizeof p); cat(p, "/scalable/apps", sizeof p); scan_icon_dir(p, tscore + 1000);
        str_copy(p, base, sizeof p); cat(p, "/apps/scalable", sizeof p); scan_icon_dir(p, tscore + 1000);
        for (int s = 0; sizes[s]; s++) {
            char num[8]; int v = sizes[s], k = 0; char tt[8]; do { tt[k++] = (char)('0' + v % 10); v /= 10; } while (v);
            int n = 0; while (k) num[n++] = tt[--k]; num[n] = 0;
            str_copy(p, base, sizeof p); cat(p, "/", sizeof p); cat(p, num, sizeof p); cat(p, "x", sizeof p); cat(p, num, sizeof p);
            cat(p, "/apps", sizeof p); scan_icon_dir(p, tscore + sizes[s]);
            str_copy(p, base, sizeof p); cat(p, "/apps/", sizeof p); cat(p, num, sizeof p); scan_icon_dir(p, tscore + sizes[s]);
        }
    }
    g_cur_theme = 99;
    scan_icon_dir("/usr/share/pixmaps", 1);
}
/* Index of the icon theme a path belongs to (k_themes), or 99. */
static int theme_of(const char *path) {
    for (int t = 0; k_themes[t]; t++) {
        char p[64]; str_copy(p, "/usr/share/icons/", sizeof p); cat(p, k_themes[t], sizeof p); cat(p, "/", sizeof p);
        if (starts(path, p)) return t;
    }
    return 99;
}

/* Box-filter halving: src (w×w) → dst (w/2 × w/2), straight alpha weighted. */
static void halve(const image_t *src, image_t *dst) {
    int w = src->w / 2; if (w < 1) return;
    dst->px = kmalloc((uint64_t)w * w * 4); if (!dst->px) return;
    dst->w = dst->h = w;
    for (int y = 0; y < w; y++) for (int x = 0; x < w; x++) {
        uint32_t c[4] = { src->px[(2 * y) * src->w + 2 * x], src->px[(2 * y) * src->w + 2 * x + 1],
                          src->px[(2 * y + 1) * src->w + 2 * x], src->px[(2 * y + 1) * src->w + 2 * x + 1] };
        uint32_t a = 0, r = 0, g = 0, b = 0;
        for (int i = 0; i < 4; i++) { uint32_t al = c[i] >> 24; a += al; r += ((c[i] >> 16) & 255) * al; g += ((c[i] >> 8) & 255) * al; b += (c[i] & 255) * al; }
        dst->px[y * w + x] = a ? ((a / 4) << 24) | ((r / a) << 16) | ((g / a) << 8) | (b / a) : 0;
    }
}
/* Square 256-px copy of an image of any size: area average (alpha
 * weighted) when shrinking, nearest sample when enlarging; aspect kept. */
static int to_256(const image_t *in, image_t *out) {
    out->px = kmalloc(256u * 256u * 4); if (!out->px) return 0;
    out->w = out->h = 256;
    mem_zero(out->px, 256u * 256u * 4);
    int w = in->w >= in->h ? 256 : 256 * in->w / in->h, h = in->h >= in->w ? 256 : 256 * in->h / in->w;
    int ox = (256 - w) / 2, oy = (256 - h) / 2;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int x0 = x * in->w / w, x1 = (x + 1) * in->w / w, y0 = y * in->h / h, y1 = (y + 1) * in->h / h;
        if (x1 <= x0) x1 = x0 + 1; if (y1 <= y0) y1 = y0 + 1;
        uint32_t a = 0, r = 0, g = 0, b = 0, n = 0;
        for (int sy = y0; sy < y1; sy++) for (int sx = x0; sx < x1; sx++) {
            uint32_t c = in->px[sy * in->w + sx], al = c >> 24;
            a += al; r += ((c >> 16) & 255) * al; g += ((c >> 8) & 255) * al; b += (c & 255) * al; n++;
        }
        out->px[(oy + y) * 256 + ox + x] = a ? ((a / n) << 24) | ((r / a) << 16) | ((g / a) << 8) | (b / a) : 0;
    }
    return 1;
}
/* ── XPM (X PixMap, the C-array text format of old X11 icons) ─────────── */
static int hexd(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
static int xpm_color(const char *v, int n, uint32_t *out) {
    if (n >= 4 && (eq_ci_n(v, "none", 4) || eq_ci_n(v, "#transparent", 4))) { *out = 0; return 1; }
    if (v[0] == '#') {
        int digits = n - 1, per = digits / 3; if (per < 1 || per > 4) return 0;
        uint32_t c[3];
        for (int k = 0; k < 3; k++) {
            uint32_t x = 0;
            for (int i = 0; i < per; i++) { int d = hexd(v[1 + k * per + i]); if (d < 0) return 0; x = x * 16 + (uint32_t)d; }
            c[k] = per == 1 ? x * 17 : per == 2 ? x : per == 3 ? x >> 4 : x >> 8;
        }
        *out = 0xFF000000u | c[0] << 16 | c[1] << 8 | c[2]; return 1;
    }
    static const struct { const char *n; uint32_t c; } names[] = {
        { "black", 0x000000 }, { "white", 0xFFFFFF }, { "red", 0xFF0000 }, { "green", 0x00FF00 }, { "blue", 0x0000FF },
        { "yellow", 0xFFFF00 }, { "cyan", 0x00FFFF }, { "magenta", 0xFF00FF }, { "gray", 0xBEBEBE }, { "grey", 0xBEBEBE },
        { "orange", 0xFFA500 }, { "brown", 0xA52A2A }, { "darkgray", 0xA9A9A9 }, { "lightgray", 0xD3D3D3 }, { 0, 0 } };
    for (int i = 0; names[i].n; i++)
        if (str_len(names[i].n) == n && eq_ci_n(v, names[i].n, n)) { *out = 0xFF000000u | names[i].c; return 1; }
    *out = 0xFF808080u; return 1;                              /* an unknown name: grey */
}
typedef struct { const char *str[1100]; int sl[1100]; uint32_t pal[1024]; uint16_t key[1024]; } xpm_tmp_t;
static int xpm_parse(const char *text, int len, image_t *out, xpm_tmp_t *t);
static int xpm_load(const char *text, int len, image_t *out) {     /* tables on the heap: kernel stacks are small */
    xpm_tmp_t *t = kmalloc(sizeof *t);
    if (!t) return 0;
    int r = xpm_parse(text, len, out, t);
    kfree(t);
    return r;
}
static int xpm_parse(const char *text, int len, image_t *out, xpm_tmp_t *t) {
    /* the quoted strings, in order */
    const char **str = t->str; int *sl = t->sl, ns = 0;
    for (int i = 0; i < len && ns < 1100; i++) {
        if (text[i] == '/' && i + 1 < len && text[i + 1] == '*') { i += 2; while (i + 1 < len && !(text[i] == '*' && text[i + 1] == '/')) i++; i++; continue; }
        if (text[i] != '"') continue;
        int j = i + 1; while (j < len && text[j] != '"') j++;
        str[ns] = text + i + 1; sl[ns++] = j - i - 1; i = j;
    }
    if (ns < 1) return 0;
    int v[4] = { 0 }, k = 0;
    for (int i = 0; i < sl[0] && k < 4; ) {
        while (i < sl[0] && str[0][i] == ' ') i++;
        int x = 0, any = 0; while (i < sl[0] && str[0][i] >= '0' && str[0][i] <= '9') { x = x * 10 + str[0][i++] - '0'; any = 1; }
        if (!any) break; v[k++] = x;
    }
    int w = v[0], h = v[1], nc = v[2], cpp = v[3];
    if (k < 4 || w <= 0 || h <= 0 || w > 1024 || h > 1024 || nc <= 0 || nc > 1024 || cpp < 1 || cpp > 2 || ns < 1 + nc + h) return 0;
    uint32_t *pal = t->pal; uint16_t *key = t->key;
    for (int c = 0; c < nc; c++) {
        const char *e = str[1 + c]; int n = sl[1 + c];
        if (n < cpp) return 0;
        key[c] = (uint16_t)((uint8_t)e[0] | (cpp == 2 ? (uint8_t)e[1] << 8 : 0));
        pal[c] = 0xFF808080u;
        /* "<chars> c <colour> [s name] …": the colour after the "c" key */
        for (int i = cpp; i < n; i++) {
            if (e[i] == 'c' && (e[i - 1] == ' ' || e[i - 1] == '\t') && i + 1 < n && (e[i + 1] == ' ' || e[i + 1] == '\t')) {
                int s0 = i + 2; while (s0 < n && (e[s0] == ' ' || e[s0] == '\t')) s0++;
                int s1 = s0; while (s1 < n && e[s1] != ' ' && e[s1] != '\t') s1++;
                xpm_color(e + s0, s1 - s0, &pal[c]);
                break;
            }
        }
    }
    out->px = kmalloc((uint64_t)w * h * 4); if (!out->px) return 0;
    out->w = w; out->h = h;
    for (int y = 0; y < h; y++) {
        const char *row = str[1 + nc + y]; int n = sl[1 + nc + y];
        for (int x = 0; x < w; x++) {
            uint32_t c = 0;
            if ((x + 1) * cpp <= n) {
                uint16_t kk = (uint16_t)((uint8_t)row[x * cpp] | (cpp == 2 ? (uint8_t)row[x * cpp + 1] << 8 : 0));
                for (int i = 0; i < nc; i++) if (key[i] == kk) { c = pal[i]; break; }
            }
            out->px[y * w + x] = c;
        }
    }
    return 1;
}

static void load_icon(app_t *a) {
    a->icon_state = -1;
    if (!a->icon_path[0]) return;
    image_t big; mem_zero(&big, sizeof big);
    if (ends(a->icon_path, ".svg")) {
        uint32_t size = 0; int d = 0;
        if (vfs2_stat(a->icon_path, &size, &d, 0, 0) != 1 || d || !size || size > 4u << 20) return;
        char *txt = kmalloc(size); if (!txt) return;
        uint32_t len = size;
        if (vfs2_read(a->icon_path, (uint8_t *)txt, &len, 0, 0) == 1) {
            uint32_t *px = svg_render(txt, (int)len, 256);
            if (px) {
                big.px = kmalloc(256u * 256u * 4);
                if (big.px) { mem_copy(big.px, px, 256u * 256u * 4); big.w = big.h = 256; }
                krealloc_free(px);
            }
        }
        kfree(txt);
    } else if (ends(a->icon_path, ".xpm")) {
        uint32_t size = 0; int d = 0;
        if (vfs2_stat(a->icon_path, &size, &d, 0, 0) != 1 || d || !size || size > 2u << 20) return;
        char *txt = kmalloc(size); if (!txt) return;
        uint32_t len = size; image_t raw;
        if (vfs2_read(a->icon_path, (uint8_t *)txt, &len, 0, 0) == 1 && xpm_load(txt, (int)len, &raw)) {
            to_256(&raw, &big); img_free(&raw);
        }
        kfree(txt);
    } else {
        image_t raw;
        if (!img_load(a->icon_path, &raw)) return;
        if (raw.w == 256 && raw.h == 256) big = raw;
        else { to_256(&raw, &big); img_free(&raw); }
    }
    if (big.px) {                                         /* an empty render: a feature nanosvg lacks (<use>, filters) */
        uint32_t cover = 0;
        for (int i = 0; i < 256 * 256; i += 7) cover += big.px[i] >> 24 > 16;
        if (cover < 256 * 256 / 7 / 50) img_free(&big);
    }
    if (!big.px) {                                        /* try the same name in the next theme */
        int t = theme_of(a->icon_path);
        if (t < 99 && a->theme_skip <= t) {
            a->theme_skip = t + 1; a->icon_path[0] = 0;
            resolve_icons();
            if (a->icon_path[0]) load_icon(a);
        }
        return;
    }
    a->icon[0] = big;
    for (int m = 1; m < 4; m++) halve(&a->icon[m - 1], &a->icon[m]);
    a->icon_state = 1;
}

/* ── scanning ──────────────────────────────────────────────────────────── */
static const char *const k_app_dirs[] = { "/usr/share/applications", "/usr/local/share/applications",
                                          HOME "/.local/share/applications", 0 };
static uint32_t g_dir_mtime[4];

static int app_has_window(int idx) {
    for (int i = 0; i < WM_MAX_WINDOWS; i++) if (wins[i].used && wins[i].app == idx) return 1;
    return 0;
}
static void scan(void) {
    g_scan_gen++;
    if (!g_dn) { g_dn_cap = 1024; g_dn = kmalloc(sizeof(dname_t) * (uint64_t)g_dn_cap); if (!g_dn) return; }
    for (int d = 0; k_app_dirs[d]; d++) {                  /* later directories override earlier ones */
        g_dn_n = 0;
        vfs2_readdir(k_app_dirs[d], collect, 0, 0);
        for (int i = 0; i < g_dn_n; i++) load_entry(k_app_dirs[d], g_dn[i].name);
    }
    for (int i = APP_BUILTINS; i < g_napps; i++) {         /* entries that went away */
        app_t *a = &g_apps[i];
        if (!a->used || a->kind != AK_DESKTOP || a->seen == g_scan_gen) continue;
        if (app_has_window(i)) a->kind = AK_RUNNING;          /* keep it while its windows live */
        else { drop_icons(a); a->used = 0; }
    }
    resolve_icons();
}
static int dirs_changed(void) {
    int ch = 0;
    for (int d = 0; k_app_dirs[d]; d++) {
        uint32_t at = 0, mt = 0, ct = 0;
        vfs2_times(k_app_dirs[d], 0, &at, &mt, &ct);
        if (mt != g_dir_mtime[d]) { g_dir_mtime[d] = mt; ch = 1; }
    }
    return ch;
}

/* ── Dock pins ─────────────────────────────────────────────────────────── */
#define MAX_PINS 32
static char g_pin_ids[MAX_PINS][64]; static int g_npins;
static const char *const k_default_pins[] = {
    "launchpad", "terminal", "dde-file-manager", "firefox", "deepin-editor", "deepin-image-viewer",
    "deepin-music", "deepin-movie", "deepin-calculator", "deepin-system-monitor", "hyenaos-store",
    "hyenaos-settings", "hyenaos-doom", 0 };
#define DOCK_CONF HOME "/.config/hyenaos/dock"

static void pins_load(void) {
    g_npins = 0;
    uint32_t len = 4096; char *buf = kmalloc(len + 1);
    if (buf && vfs2_read(DOCK_CONF, (uint8_t *)buf, &len, 0, 0) == 1) {
        buf[len] = 0;
        for (char *l = buf; *l && g_npins < MAX_PINS; ) {
            char *e = l; while (*e && *e != '\n') e++;
            int n = (int)(e - l); if (n > 63) n = 63;
            if (n > 0 && *l != '#') { for (int i = 0; i < n; i++) g_pin_ids[g_npins][i] = l[i]; g_pin_ids[g_npins++][n] = 0; }
            l = *e ? e + 1 : e;
        }
    } else
        for (int i = 0; k_default_pins[i] && g_npins < MAX_PINS; i++) str_copy(g_pin_ids[g_npins++], k_default_pins[i], 64);
    if (buf) kfree(buf);
}
static void pins_save(void) {
    char buf[MAX_PINS * 65 + 64]; buf[0] = 0;
    cat(buf, "# Applications kept in the Dock (desktop-file ids), in order\n", sizeof buf);
    for (int i = 0; i < g_npins; i++) { cat(buf, g_pin_ids[i], sizeof buf); cat(buf, "\n", sizeof buf); }
    vfs2_mkdir(HOME "/.config", USER_UID, USER_UID);
    vfs2_mkdir(HOME "/.config/hyenaos", USER_UID, USER_UID);
    vfs2_write(DOCK_CONF, (const uint8_t *)buf, (uint32_t)str_len(buf), USER_UID, USER_UID);
    { extern volatile int g_inotify_active; extern void fsnotify(const char *, uint32_t, uint32_t, uint32_t, int, int);
      if (g_inotify_active) { fsnotify(DOCK_CONF, 0, 0x2, 0, 0, 0); fsnotify(DOCK_CONF, 0, 0x8, 0, 0, 0); } }   /* IN_MODIFY, IN_CLOSE_WRITE */
}
int app_pinned(int idx) {
    if (idx < 0 || idx >= g_napps || !g_apps[idx].used) return 0;
    for (int i = 0; i < g_npins; i++) if (str_eq(g_pin_ids[i], g_apps[idx].id)) return 1;
    return 0;
}
void app_pin(int idx, int on) {
    if (idx < 0 || idx >= g_napps || !g_apps[idx].used || idx == APP_LAUNCHPAD) return;
    if (on && !app_pinned(idx) && g_npins < MAX_PINS) str_copy(g_pin_ids[g_npins++], g_apps[idx].id, 64);
    if (!on) for (int i = 0; i < g_npins; i++)
        if (str_eq(g_pin_ids[i], g_apps[idx].id)) { for (int k = i; k < g_npins - 1; k++) str_copy(g_pin_ids[k], g_pin_ids[k + 1], 64); g_npins--; break; }
    pins_save();
}
/* Pins `idx` (or moves its pin) just before the pinned app `before`
 * (-1: after the last one). */
void app_pin_at(int idx, int before) {
    if (idx < 0 || idx >= g_napps || !g_apps[idx].used || g_apps[idx].kind == AK_RUNNING) return;
    char id[64]; str_copy(id, g_apps[idx].id, sizeof id);
    for (int i = 0; i < g_npins; i++)                       /* take it out */
        if (str_eq(g_pin_ids[i], id)) { for (int k = i; k < g_npins - 1; k++) str_copy(g_pin_ids[k], g_pin_ids[k + 1], 64); g_npins--; break; }
    if (g_npins >= MAX_PINS) return;
    int at = g_npins;
    if (before >= 0 && before < g_napps && g_apps[before].used)
        for (int i = 0; i < g_npins; i++) if (str_eq(g_pin_ids[i], g_apps[before].id)) { at = i; break; }
    for (int k = g_npins; k > at; k--) str_copy(g_pin_ids[k], g_pin_ids[k - 1], 64);
    str_copy(g_pin_ids[at], id, 64); g_npins++;
    pins_save();
}
/* Dock content: pinned apps that exist, then running apps that are not
 * pinned (in window order).  Returns the count; the Trash is added by the Dock. */
int apps_dock_list(int *out, int max) {
    int n = 0;
    for (int i = 0; i < g_npins && n < max; i++) { int a = app_find(g_pin_ids[i]); if (a >= 0 && a != APP_TRASH) out[n++] = a; }
    for (int z = 0; z < nz && n < max; z++) {
        win_t *w = &wins[zorder[z]];
        if (!w->used || w->popup || w->state == WS_HIDDEN || w->app < 0 || w->app == APP_ABOUT || w->app == APP_TRASH) continue;
        int dup = 0; for (int k = 0; k < n; k++) if (out[k] == w->app) dup = 1;
        if (!dup) out[n++] = w->app;
    }
    return n;
}

/* ── public interface ──────────────────────────────────────────────────── */
int app_find(const char *id) {
    for (int i = 0; i < g_napps; i++) if (g_apps[i].used && str_eq(g_apps[i].id, id)) return i;
    return -1;
}
void apps_init(void) {
    g_napps = APP_BUILTINS;
    builtin(APP_LAUNCHPAD, "launchpad", "Launchpad", "launchpad");
    builtin(APP_TERMINAL, "terminal", "Terminal", "terminal");
    builtin(APP_TRASH, "trash", "Trash", "trash");
    builtin(APP_ABOUT, "hyenaos-about", "HyenaOS", 0);
    builtin(APP_CONSOLE, "console", "Console", 0);
    g_apps[APP_ABOUT].hidden = 1;
    for (int m = 0; m < 4; m++) g_apps[APP_CONSOLE].icon[m] = g_apps[APP_TERMINAL].icon[m];   /* shared artwork */
    g_apps[APP_CONSOLE].icon_state = 2;                                                     /* not its own */
    str_copy(g_apps[APP_TERMINAL].keywords, "shell;command line;console;prompt", sizeof g_apps[0].keywords);
    dirs_changed();
    scan();
    pins_load();
}
/* Called every tick by the shell: re-reads the directories when they change. */
void apps_tick(void) {
    static uint64_t last;
    if (g_ticks - last < 200) return;                      /* every 2 s */
    last = g_ticks;
    int changed = dirs_changed();
    for (int i = APP_BUILTINS; i < g_napps; i++)           /* running-only entries whose windows are gone */
        if (g_apps[i].used && g_apps[i].kind == AK_RUNNING && !app_has_window(i)) { drop_icons(&g_apps[i]); g_apps[i].used = 0; changed = 1; }
    if (changed) { scan(); dmg_all(); }
}
const image_t *app_icon(int idx, int size) {
    if (idx < 0 || idx >= g_napps || !g_apps[idx].used) return 0;
    app_t *a = &g_apps[idx];
    if (!a->icon_state) load_icon(a);
    const image_t *best = 0;
    for (int i = 0; i < 4; i++) {
        const image_t *im = &a->icon[i];
        if (!im->px) continue;
        if (im->w >= size || !best) best = im;              /* smallest mip that is still ≥ size */
    }
    return best;
}
/* Draws an app icon; without artwork, a neutral tile with the initial. */
void draw_icon(gfx_surface_t *s, int idx, int x, int y, int size, int alpha) {
    const image_t *im = app_icon(idx, size);
    if (im) { gfx_blit_argb(s, x, y, size, size, im->px, im->w, im->h, alpha); return; }
    gfx_rrect_grad(s, x + size / 14, y + size / 14, size - size / 7, size - size / 7, size / 4,
                   RGB(0x8a, 0x8f, 0x9c), RGB(0x4b, 0x50, 0x5c), alpha);
    const char *n = (idx >= 0 && idx < g_napps && g_apps[idx].used) ? g_apps[idx].name : "?";
    char l[2] = { (char)(n[0] >= 'a' && n[0] <= 'z' ? n[0] - 32 : n[0]), 0 };
    int f = size >= 64 ? FONT_UI28B : FONT_UI14B;
    gfx_text(s, f, x + (size - gfx_text_w(f, l)) / 2, y + (size - gfx_font_h(f)) / 2, l, 0xFFFFFF, alpha);
}

/* Applications shown in Launchpad / found by Spotlight, sorted by name. */
int apps_visible(int *out, int max) {
    int n = 0;
    for (int i = 0; i < g_napps && n < max; i++) {
        app_t *a = &g_apps[i];
        if (!a->used || a->hidden || a->kind == AK_RUNNING || i == APP_TRASH || i == APP_LAUNCHPAD) continue;
        int k = n++;
        while (k > 0) {                                    /* insertion by case-insensitive name */
            const char *p = g_apps[out[k - 1]].name, *q = a->name;
            while (*p && lc(*p) == lc(*q)) { p++; q++; }
            if (lc(*p) <= lc(*q)) break;
            out[k] = out[k - 1]; k--;
        }
        out[k] = i;
    }
    return n;
}
/* Spotlight relevance of an app for a query: 0 = no match. */
static int ci_find(const char *h, const char *n) {
    for (int pos = 0; h[pos]; pos++) {
        int i = 0; while (n[i] && lc(h[pos + i]) == lc(n[i])) i++;
        if (!n[i]) return pos;
    }
    return -1;
}
int app_match(int idx, const char *q) {
    if (!q[0]) return 0;
    app_t *a = &g_apps[idx];
    int p = ci_find(a->name, q);
    if (p == 0) return 100;                                /* name starts with it */
    if (p > 0) return a->name[p - 1] == ' ' ? 80 : 60;     /* a word of the name starts with it */
    if (ci_find(a->id, q) >= 0) return 40;
    if (ci_find(a->keywords, q) >= 0) return 20;
    return 0;
}

/* The application a window belongs to: by Wayland app_id / WM_CLASS, else by
 * the executable of process `pid`; otherwise a running-only entry named after
 * `fallback` (the window title). */
static int match_id(const char *appid) {
    if (!appid || !appid[0]) return -1;
    for (int i = 0; i < g_napps; i++) {
        app_t *a = &g_apps[i];
        if (!a->used) continue;
        if (eq_ci(a->id, appid) || (a->wmclass[0] && eq_ci(a->wmclass, appid))) return i;
        const char *last = a->id; for (const char *p = a->id; *p; p++) if (*p == '.') last = p + 1;   /* org.x.App */
        if (last != a->id && eq_ci(last, appid)) return i;
    }
    return -1;
}
int app_for_client(int pid, const char *appid, const char *fallback) {
    int i = match_id(appid);
    if (i >= 0) return i;
    char exe[64] = "";
    if (pid > 0) {
        extern int proc_exe_of(int pid, char *out, int max);
        char path[256]; if (proc_exe_of(pid, path, sizeof path)) str_copy(exe, base_of(path), sizeof exe);
        if (exe[0])
            for (int k = APP_BUILTINS; k < g_napps; k++)
                if (g_apps[k].used && g_apps[k].bin[0] && str_eq(g_apps[k].bin, exe)) return k;
    }
    /* a running-only entry, one per app_id / program */
    const char *key = appid && appid[0] ? appid : exe[0] && !str_eq(exe, "hyena-wl") ? exe : fallback;
    if (!key || !key[0]) return APP_ABOUT;
    char id[64]; str_copy(id, "running:", sizeof id); cat(id, key, sizeof id);
    int k = app_find(id);
    if (k >= 0) return k;
    k = new_slot();
    if (k < 0) return APP_ABOUT;
    app_t *a = &g_apps[k]; mem_zero(a, sizeof *a);
    a->used = 1; a->kind = AK_RUNNING; a->hidden = 1;
    str_copy(a->id, id, sizeof a->id);
    str_copy(a->name, fallback && fallback[0] ? fallback : key, sizeof a->name);
    str_copy(a->icon_name, appid && appid[0] ? appid : key, sizeof a->icon_name);   /* themes often name icons after it */
    /* a Windows program (Wine: WM_CLASS "notepad.exe"): its name, and Wine's icon */
    int n = appid ? str_len(appid) : 0;
    if (n > 4 && appid[n - 4] == '.' && (appid[n - 3] | 32) == 'e' && (appid[n - 2] | 32) == 'x' && (appid[n - 1] | 32) == 'e') {
        str_copy(a->name, appid, sizeof a->name);
        if (n - 4 < (int)sizeof a->name) a->name[n - 4] = 0;
        if (a->name[0] >= 'a' && a->name[0] <= 'z') a->name[0] = (char)(a->name[0] - 32);
        int w = app_find("wine");
        if (w >= 0 && g_apps[w].icon_path[0]) {
            str_copy(a->icon_name, g_apps[w].icon_name, sizeof a->icon_name);
            str_copy(a->icon_path, g_apps[w].icon_path, sizeof a->icon_path);
            load_icon(a);
        }
    }
    if (!a->icon_path[0]) resolve_icons();
    if (!a->icon_path[0]) { str_copy(a->icon_name, "application-x-executable", sizeof a->icon_name); resolve_icons(); }
    return k;
}

/* Starts an application from its desktop entry (field codes dropped). */
void app_exec(int idx) {
    if (idx < 0 || idx >= g_napps || !g_apps[idx].used || !g_apps[idx].exec[0]) return;
    app_t *a = &g_apps[idx];
    char cmd[320]; int k = 0;
    for (const char *p = a->exec; *p && k < (int)sizeof cmd - 1; p++) {
        if (*p == '%') { p++; if (*p == '%') cmd[k++] = '%'; else if (!*p) break; continue; }   /* %f %U %i %c %k ... */
        cmd[k++] = *p;
    }
    cmd[k] = 0;
    extern void wm_request_exec(const char *cmd, int in_terminal);
    wm_request_exec(cmd, a->terminal);
}
