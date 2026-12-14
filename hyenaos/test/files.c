/* files.c — File Manager come APP CLIENT (/dev/wm).
 * Dimostra un'app che usa il FILESYSTEM via syscall Linux standard
 * (opendir/readdir → getdents64) e naviga con i click del mouse. */
#include "hyenawm.h"
#include <dirent.h>
#include <string.h>
#include <time.h>

#define W 380
#define H 420
#define HDR_H 26
#define ROW_H 22
#define MAXN 200

static char names[MAXN][64];
static char isdir[MAXN];
static int  count = 0;
static char cwd[256] = "/mnt";
static int  scroll = 0;

static void load(void) {
    count = 0; scroll = 0;
    if (strcmp(cwd, "/") != 0) { strcpy(names[count], ".."); isdir[count] = 1; count++; }
    DIR *d = opendir(cwd);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && count < MAXN) {
        if (e->d_name[0] == '.' && (e->d_name[1] == 0 ||
            (e->d_name[1] == '.' && e->d_name[2] == 0))) continue;   /* "." e ".." nostri */
        int i = count++;
        int k = 0; for (; e->d_name[k] && k < 63; k++) names[i][k] = e->d_name[k];
        names[i][k] = 0;
        isdir[i] = (e->d_type == DT_DIR);
    }
    closedir(d);
}

static void navigate(int idx) {
    if (idx < 0 || idx >= count || !isdir[idx]) return;
    if (strcmp(names[idx], "..") == 0) {
        int n = (int)strlen(cwd);
        while (n > 1 && cwd[n-1] != '/') n--;
        if (n > 1) n--;
        cwd[n] = 0;
        if (cwd[0] == 0) { cwd[0] = '/'; cwd[1] = 0; }
    } else {
        int n = (int)strlen(cwd);
        if (n > 0 && cwd[n-1] != '/') cwd[n++] = '/';
        for (int k = 0; names[idx][k] && n < 255; k++) cwd[n++] = names[idx][k];
        cwd[n] = 0;
    }
    load();
}

static void redraw(hwm_win *win) {
    hwm_clear(win, HWM_RGB(0x0e, 0x0e, 0x1a));
    hwm_fill(win, 0, 0, W, HDR_H, HWM_RGB(0x1c, 0x1c, 0x2e));
    hwm_text(win, 6, 9, cwd, HWM_RGB(0xff, 0xff, 0xff), 1);
    int y = HDR_H + 2;
    for (int i = scroll; i < count && y + ROW_H <= H; i++, y += ROW_H) {
        uint32_t col = isdir[i] ? HWM_RGB(0x82, 0xB4, 0xFF) : HWM_RGB(0xcc, 0xcc, 0xd4);
        char line[70]; int k = 0;
        if (isdir[i]) line[k++] = '[';
        for (int j = 0; names[i][j] && k < 66; j++) line[k++] = names[i][j];
        if (isdir[i]) line[k++] = ']';
        line[k] = 0;
        hwm_text(win, 10, y + 3, line, col, 2);
    }
    hwm_present(win);
}

int main(int argc, char **argv) {
    if (argc > 1 && argv[1][0]) { int i = 0; for (; argv[1][i] && i < 255; i++) cwd[i] = argv[1][i]; cwd[i] = 0; }
    hwm_win win;
    if (hwm_open(&win, W, H, "File Manager") != 0) return 1;
    load(); redraw(&win);
    int running = 1;
    while (running) {
        hwm_event ev; int dirty = 0;
        while (hwm_poll(&win, &ev)) {
            if (ev.type == HWM_CLOSE) { running = 0; break; }
            if (ev.type == HWM_KEY && (ev.code == 'q' || ev.code == 'Q')) { running = 0; break; }
            if (ev.type == HWM_BUTTON && ev.code == 0 && ev.value == 1 && ev.y >= HDR_H + 2) {
                navigate(scroll + (ev.y - HDR_H - 2) / ROW_H);
                dirty = 1;
            }
        }
        if (dirty) redraw(&win);
        struct timespec ts = { 0, 30000000L };
        nanosleep(&ts, 0);
    }
    hwm_close(&win);
    return 0;
}
