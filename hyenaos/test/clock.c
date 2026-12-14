/* clock.c — Orologio digitale come APP CLIENT (/dev/wm).
 * Dimostra un'app che si aggiorna nel tempo e legge l'ora reale (clock_gettime). */
#include "hyenawm.h"
#include <time.h>

#define W 300
#define H 120

static void fmt2(char *b, int v) { b[0] = (char)('0' + (v / 10) % 10); b[1] = (char)('0' + v % 10); }

int main(void) {
    hwm_win win;
    if (hwm_open(&win, W, H, "Orologio") != 0) return 1;
    int running = 1, last = -1;
    while (running) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        long ds = ((ts.tv_sec % 86400) + 86400) % 86400;   /* secondi nel giorno (UTC) */
        int h = (int)(ds / 3600), m = (int)((ds % 3600) / 60), s = (int)(ds % 60);
        if (s != last) {
            last = s;
            char t[9]; fmt2(t, h); t[2] = ':'; fmt2(t + 3, m); t[5] = ':'; fmt2(t + 6, s); t[8] = 0;
            hwm_clear(&win, HWM_RGB(0x14, 0x16, 0x22));
            int scale = 5, tw = hwm_text_w(t, scale);
            hwm_text(&win, (W - tw) / 2, (H - 8 * scale) / 2, t, HWM_RGB(0x82, 0xB4, 0xFF), scale);
            hwm_present(&win);
        }
        hwm_event ev;
        while (hwm_poll(&win, &ev)) {
            if (ev.type == HWM_CLOSE) running = 0;
            if (ev.type == HWM_KEY && (ev.code == 'q' || ev.code == 'Q')) running = 0;
        }
        struct timespec sl = { 0, 100000000L };   /* 100 ms */
        nanosleep(&sl, 0);
    }
    hwm_close(&win);
    return 0;
}
