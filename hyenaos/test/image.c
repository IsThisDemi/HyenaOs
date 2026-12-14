/* image.c — Visualizzatore immagini come APP CLIENT (/dev/wm).
 * Decodifica un PNG/JPEG/BMP con stb_image (libc reale) e lo mostra scalato.
 * Path da argv[1], default un'icona di /data.  Compilare con -Ikernel. */
#define STBI_NO_SIMD
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "hyenawm.h"
#include <time.h>

int main(int argc, char **argv) {
    const char *path = (argc > 1) ? argv[1] : "/data/icons/doom.png";
    int iw = 0, ih = 0, n = 0;
    unsigned char *img = stbi_load(path, &iw, &ih, &n, 4);   /* forza RGBA */

    int ww, wh;
    if (!img || iw <= 0 || ih <= 0) { ww = 360; wh = 120; }
    else {
        ww = 400; wh = ih * 400 / iw;                        /* scala a larghezza 400 */
        if (wh > 400) { wh = 400; ww = iw * 400 / ih; }
        if (ww < 32) ww = 32; if (wh < 32) wh = 32;
    }

    hwm_win win;
    if (hwm_open(&win, ww, wh, "Immagini") != 0) { if (img) stbi_image_free(img); return 1; }
    hwm_clear(&win, HWM_RGB(0x08, 0x08, 0x10));
    if (img) {
        for (int y = 0; y < wh; y++)
            for (int x = 0; x < ww; x++) {
                int sx = x * iw / ww, sy = y * ih / wh;
                unsigned char *p = img + ((size_t)sy * iw + sx) * 4;
                hwm_pixel(&win, x, y, HWM_RGB(p[0], p[1], p[2]));
            }
        stbi_image_free(img);
    } else {
        hwm_text(&win, 16, 40, "Impossibile aprire l'immagine:", HWM_RGB(0xff, 0x88, 0x88), 2);
        hwm_text(&win, 16, 70, path, HWM_RGB(0xcc, 0xcc, 0xcc), 1);
    }
    hwm_present(&win);

    int running = 1;
    while (running) {
        hwm_event ev;
        while (hwm_poll(&win, &ev)) {
            if (ev.type == HWM_CLOSE) running = 0;
            if (ev.type == HWM_KEY && (ev.code == 'q' || ev.code == 'Q')) running = 0;
        }
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, 0);
    }
    hwm_close(&win);
    return 0;
}
