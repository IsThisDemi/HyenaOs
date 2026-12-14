/* assets.c — loads the system artwork (wallpapers, app icons, symbols) from the
 * system disk and keeps the app registry.
 *
 * Files live under /System/Library on the root disk (built by
 * tools/mkrootfs.sh).  Until the unified VFS lands (docs/PLAN.md 1.6) the disk is
 * mounted at /data, hence SYSROOT below.  PNGs are decoded with stb_image into
 * straight-alpha ARGB. */
#include "wm_internal.h"

#define SYSROOT "/data/System/Library"

extern int vfs2_stat(const char *p, uint32_t *size, int *is_dir, uint32_t uid, uint32_t gid);
extern int vfs2_read(const char *p, uint8_t *buf, uint32_t *len, uint32_t uid, uint32_t gid);
extern uint8_t *stbi_load_from_memory(const uint8_t *buf, int len, int *x, int *y, int *comp, int req);
extern void stbi_image_free(void *p);

symbols_t SYM;

void mem_zero(void *p, uint64_t n) { uint8_t *b = p; while (n--) *b++ = 0; }
void mem_copy(void *d, const void *s, uint64_t n) {
    uint64_t *d8 = d; const uint64_t *s8 = s;
    while (n >= 8) { *d8++ = *s8++; n -= 8; }
    uint8_t *db = (uint8_t *)d8; const uint8_t *sb = (const uint8_t *)s8;
    while (n--) *db++ = *sb++;
}
int  str_len(const char *s) { int n = 0; while (s && s[n]) n++; return n; }
void str_copy(char *d, const char *s, int max) {
    int i = 0; if (s) for (; s[i] && i < max - 1; i++) d[i] = s[i];
    d[i] = 0;
}
int  str_eq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int img_load(const char *path, image_t *out) {
    mem_zero(out, sizeof *out);
    uint32_t size = 0; int dir = 0;
    if (!vfs2_stat(path, &size, &dir, 0, 0) || dir || !size) return 0;
    uint8_t *file = kmalloc(size);
    if (!file) return 0;
    uint32_t len = size;
    if (vfs2_read(path, file, &len, 0, 0) != 1 || !len) { kfree(file); return 0; }
    int w = 0, h = 0, comp = 0;
    uint8_t *rgba = stbi_load_from_memory(file, (int)len, &w, &h, &comp, 4);
    kfree(file);
    if (!rgba || w <= 0 || h <= 0) return 0;
    uint32_t *px = kmalloc((uint64_t)w * h * 4);
    if (!px) { stbi_image_free(rgba); return 0; }
    for (int i = 0; i < w * h; i++) {
        const uint8_t *p = rgba + i * 4;
        px[i] = ((uint32_t)p[3] << 24) | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    }
    stbi_image_free(rgba);
    out->px = px; out->w = w; out->h = h;
    return 1;
}
void img_free(image_t *im) { if (im->px) kfree(im->px); mem_zero(im, sizeof *im); }

static void load_sym(image_t *im, const char *name, int size) {
    char path[128]; char num[8]; int n = 0;
    int v = size; char tmp[8]; int k = 0; do { tmp[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) num[n++] = tmp[--k]; num[n] = 0;
    str_copy(path, SYSROOT "/Symbols/", sizeof path);
    int p = str_len(path);
    for (int i = 0; name[i] && p < 100; i++) path[p++] = name[i];
    path[p++] = '-';
    for (int i = 0; num[i]; i++) path[p++] = num[i];
    for (const char *e = ".png"; *e; e++) path[p++] = *e;
    path[p] = 0;
    img_load(path, im);
}

void assets_load_icons(void) {
    apps_init();                                   /* built-in artwork + installed applications */
    load_sym(&SYM.logo16, "logo", 16);
    load_sym(&SYM.logo18, "logo", 18);
    load_sym(&SYM.wifi18, "wifi", 18);
    load_sym(&SYM.search16, "search", 16);
    load_sym(&SYM.control16, "control", 16);
    load_sym(&SYM.volume18, "volume", 18);
    img_load(SYSROOT "/Users/hyena.png", &SYM.avatar);
}

/* Generated fallback wallpaper (no disk): a soft dusk gradient. */
static void wall_fallback(void) {
    for (int y = 0; y < SH; y++) {
        uint32_t c = gfx_mix(RGB(0x16, 0x14, 0x34), RGB(0xd8, 0x76, 0x7c), (uint32_t)(y * 255 / SH));
        for (int x = 0; x < SW; x++) g_wall[y * SW + x] = c;
    }
}

/* Loads wallpaper `name` (file in Desktop Pictures) scaled to the screen, and
 * rebuilds the blurred copy used by the menu bar, Launchpad and lock screen. */
int assets_load_wallpaper(const char *name) {
    char path[160]; str_copy(path, SYSROOT "/Desktop Pictures/", sizeof path);
    int p = str_len(path);
    for (int i = 0; name[i] && p < 150; i++) path[p++] = name[i];
    path[p] = 0;
    image_t im;
    int ok = img_load(path, &im);
    gfx_surface_t ws; gfx_surface(&ws, g_wall, SW, SH, SW);
    if (ok) {
        /* the PNG is opaque: draw it scaled (cover) */
        gfx_blit_scaled(&ws, 0, 0, SW, SH, im.px, im.w, im.h, im.w, 0, 255);
        for (int i = 0; i < SW * SH; i++) g_wall[i] &= 0x00FFFFFF;
        img_free(&im);
    } else {
        wall_fallback();
    }
    mem_copy(g_wall_blur, g_wall, (uint64_t)SW * SH * 4);
    gfx_surface_t bs; gfx_surface(&bs, g_wall_blur, SW, SH, SW);
    gfx_blur(&bs, 0, 0, SW, SH, 48);
    return ok;
}
