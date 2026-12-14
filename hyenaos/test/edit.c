/* edit.c — Editor di testo come APP CLIENT (/dev/wm).
 * Dimostra input da tastiera + I/O file (open/read/write) da un processo client. */
#include "hyenawm.h"
#include <fcntl.h>
#include <unistd.h>
#include <time.h>

#define W 520
#define H 400
#define MAXTEXT 8192

static char path[256] = "/mnt/note.txt";   /* sovrascritto da argv[1] */
static char text[MAXTEXT];
static int  len = 0, cursor = 0, saved = 1;

static void load_file(void) {
    int fd = open(path, O_RDONLY);
    if (fd >= 0) { int n = (int)read(fd, text, MAXTEXT - 1); if (n > 0) len = n; close(fd); }
    cursor = len;
}
static void save_file(void) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { write(fd, text, (size_t)len); close(fd); saved = 1; }
}

static const char *basename_of(const char *p) {
    const char *b = p;
    for (const char *s = p; *s; s++) if (*s == '/') b = s + 1;
    return b;
}
static void insert(char c) {
    if (len >= MAXTEXT - 1) return;
    for (int i = len; i > cursor; i--) text[i] = text[i-1];
    text[cursor++] = c; len++; saved = 0;
}
static void backspace(void) {
    if (cursor == 0) return;
    for (int i = cursor - 1; i < len - 1; i++) text[i] = text[i+1];
    cursor--; len--; saved = 0;
}

static void redraw(hwm_win *win) {
    hwm_clear(win, HWM_RGB(0x1e, 0x1e, 0x2e));
    hwm_fill(win, 0, 0, W, 20, HWM_RGB(0x2a, 0x2a, 0x3e));
    char sb[320]; const char *bn = basename_of(path); int k = 0;
    for (int i = 0; bn[i] && k < 200; i++) sb[k++] = bn[i];
    const char *st = saved ? "  [salvato]   Ctrl+S = salva" : "  *modificato*  Ctrl+S = salva";
    for (int i = 0; st[i] && k < 318; i++) sb[k++] = st[i];
    sb[k] = 0;
    hwm_text(win, 6, 6, sb, HWM_RGB(0xcc, 0xcc, 0xd4), 1);
    int x = 6, y = 26, scale = 2, ch = 8 * scale, cw = 8 * scale;
    for (int i = 0; i <= len; i++) {
        if (i == cursor) hwm_fill(win, x, y, 2, ch, HWM_RGB(0x82, 0xB4, 0xFF));
        if (i == len) break;
        char c = text[i];
        if (c == '\n') { x = 6; y += ch + 2; continue; }
        if (x + cw > W - 6) { x = 6; y += ch + 2; }
        char s[2] = { c, 0 };
        hwm_text(win, x, y, s, HWM_RGB(0xff, 0xff, 0xff), scale);
        x += cw;
    }
    hwm_present(win);
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0]) { int i = 0; for (; argv[1][i] && i < 255; i++) path[i] = argv[1][i]; path[i] = 0; }
    char title[300]; const char *bn = basename_of(path);
    { int i = 0; const char *pre = "Editor - "; for (; pre[i]; i++) title[i] = pre[i];
      int j = 0; for (; bn[j] && i < 299; j++) title[i++] = bn[j]; title[i] = 0; }
    hwm_win win;
    if (hwm_open(&win, W, H, title) != 0) return 1;
    load_file(); redraw(&win);
    int running = 1;
    while (running) {
        hwm_event ev; int dirty = 0;
        while (hwm_poll(&win, &ev)) {
            if (ev.type == HWM_CLOSE) { running = 0; break; }
            if (ev.type == HWM_KEY) {
                int c = ev.code;
                if      (c == 19) { save_file(); dirty = 1; }            /* Ctrl+S */
                else if (c == 8 || c == 127) { backspace(); dirty = 1; }
                else if (c == '\r' || c == '\n') { insert('\n'); dirty = 1; }
                else if (c >= 32 && c < 127) { insert((char)c); dirty = 1; }
            }
        }
        if (dirty) redraw(&win);
        struct timespec ts = { 0, 20000000L };
        nanosleep(&ts, 0);
    }
    hwm_close(&win);
    return 0;
}
