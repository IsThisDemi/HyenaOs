/* calc.c — Calcolatrice come APP CLIENT del display server HyenaOS.
 * Un processo Linux separato che disegna nella sua finestra via /dev/wm
 * (libreria hyenawm) — non più codice dentro il WM. */
#include "hyenawm.h"
#include <time.h>

#define W 240
#define H 320
#define DISP_H 64
#define COLS 4
#define ROWS 4

static const char *labels[ROWS][COLS] = {
    {"7","8","9","/"},
    {"4","5","6","*"},
    {"1","2","3","-"},
    {"0","C","=","+"},
};

static char  display[24] = "0";
static long  acc = 0;
static char  pending = 0;
static int   fresh = 1;

static int  slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void set_disp(long v) {
    char tmp[24]; int i = 0, neg = 0, j = 0;
    if (v < 0) { neg = 1; v = -v; }
    if (v == 0) tmp[i++] = '0';
    while (v) { tmp[i++] = (char)('0' + v % 10); v /= 10; }
    if (neg) display[j++] = '-';
    while (i) display[j++] = tmp[--i];
    display[j] = 0;
}
static long disp_val(void) {
    long v = 0; const char *p = display; int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    for (; *p; p++) v = v * 10 + (*p - '0');
    return neg ? -v : v;
}
static void input_digit(char d) {
    if (fresh) { display[0] = d; display[1] = 0; fresh = 0; }
    else { int n = slen(display); if (n < 12) { display[n] = d; display[n+1] = 0; } }
}
static void apply_op(char op) {
    long cur = disp_val();
    if (!pending) acc = cur;
    else switch (pending) {
        case '+': acc += cur; break;
        case '-': acc -= cur; break;
        case '*': acc *= cur; break;
        case '/': acc = cur ? acc / cur : 0; break;
    }
    set_disp(acc);
    pending = op;
    fresh = 1;
}
static void press(const char *label) {
    char c = label[0];
    if (c >= '0' && c <= '9') input_digit(c);
    else if (c == 'C') { display[0] = '0'; display[1] = 0; acc = 0; pending = 0; fresh = 1; }
    else if (c == '=') { apply_op(0); pending = 0; }
    else apply_op(c);
}

static void redraw(hwm_win *win) {
    hwm_clear(win, HWM_RGB(0x1e, 0x1e, 0x2e));          /* sfondo */
    /* display */
    hwm_fill(win, 0, 0, W, DISP_H, HWM_RGB(0x11, 0x11, 0x1a));
    int tw = hwm_text_w(display, 3);
    hwm_text(win, W - tw - 12, (DISP_H - 24) / 2, display, HWM_RGB(0xff, 0xff, 0xff), 3);
    /* pulsanti */
    int bw = W / COLS, bh = (H - DISP_H) / ROWS;
    for (int r = 0; r < ROWS; r++)
        for (int cc = 0; cc < COLS; cc++) {
            int bx = cc * bw, by = DISP_H + r * bh;
            const char *lb = labels[r][cc];
            char op = lb[0];
            uint32_t col = (op == '=') ? HWM_RGB(0x2e, 0x7d, 0xd1)
                         : (op < '0' || op > '9') ? HWM_RGB(0x3a, 0x3a, 0x52)
                         : HWM_RGB(0x2a, 0x2a, 0x3e);
            hwm_round(win, bx + 3, by + 3, bw - 6, bh - 6, 8, col);
            int lw = hwm_text_w(lb, 3);
            hwm_text(win, bx + (bw - lw) / 2, by + (bh - 24) / 2, lb, HWM_RGB(0xff, 0xff, 0xff), 3);
        }
    hwm_present(win);
}

int main(void) {
    hwm_win win;
    if (hwm_open(&win, W, H, "Calcolatrice") != 0) return 1;
    redraw(&win);

    int running = 1;
    while (running) {
        hwm_event ev;
        int dirty = 0;
        while (hwm_poll(&win, &ev)) {
            if (ev.type == HWM_CLOSE) { running = 0; break; }
            if (ev.type == HWM_KEY && (ev.code == 'q' || ev.code == 'Q')) { running = 0; break; }
            if (ev.type == HWM_BUTTON && ev.code == 0 && ev.value == 1) {   /* click sx */
                int bw = W / COLS, bh = (H - DISP_H) / ROWS;
                if (ev.y >= DISP_H) {
                    int cc = ev.x / bw, r = (ev.y - DISP_H) / bh;
                    if (cc >= 0 && cc < COLS && r >= 0 && r < ROWS) { press(labels[r][cc]); dirty = 1; }
                }
            }
        }
        if (dirty) redraw(&win);
        struct timespec ts = { 0, 20000000L };   /* 50 Hz */
        nanosleep(&ts, 0);
    }
    hwm_close(&win);
    return 0;
}
