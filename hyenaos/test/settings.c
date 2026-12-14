/* settings.c — Impostazioni/About come APP CLIENT (/dev/wm).
 * Mostra info di sistema lette via syscall standard (uname). */
#include "hyenawm.h"
#include <sys/utsname.h>
#include <time.h>

#define W 420
#define H 300

static void row(hwm_win *w, int y, const char *k, const char *v) {
    hwm_text(w, 18, y, k, HWM_RGB(0x82, 0xB4, 0xFF), 2);
    hwm_text(w, 170, y, (v && v[0]) ? v : "-", HWM_RGB(0xff, 0xff, 0xff), 2);
}

int main(void) {
    hwm_win win;
    if (hwm_open(&win, W, H, "Impostazioni") != 0) return 1;
    struct utsname u;
    if (uname(&u) != 0) { u.sysname[0] = 0; u.nodename[0] = 0; u.release[0] = 0; u.machine[0] = 0; }

    hwm_clear(&win, HWM_RGB(0x1a, 0x1a, 0x2c));
    hwm_fill(&win, 0, 0, W, 56, HWM_RGB(0x2e, 0x4e, 0x88));
    hwm_text(&win, 18, 18, "HyenaOS", HWM_RGB(0xff, 0xff, 0xff), 4);
    int y = 82;
    row(&win, y, "Sistema:",  u.sysname);  y += 34;
    row(&win, y, "Host:",     u.nodename); y += 34;
    row(&win, y, "Versione:", u.release);  y += 34;
    row(&win, y, "Macchina:", u.machine);  y += 44;
    hwm_text(&win, 18, y, "App client via /dev/wm", HWM_RGB(0x9a, 0x9a, 0xb0), 2);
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
