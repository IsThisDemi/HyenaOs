/* doom_hyena.c — doomgeneric backend for HyenaOS: DOOM as a regular window of
 * the HyenaOS window server (/dev/wm, see hyenawm.h).
 *
 *  • video: the 640×400 doomgeneric frame is copied into the shared window
 *    buffer and committed with hwm_present();
 *  • input: HWM_RAWKEY events (set-1 scancode + press/release) are mapped to
 *    DOOM key codes, so held keys (running, strafing, firing) work;
 *  • time: clock_gettime(CLOCK_MONOTONIC) and nanosleep().
 * Only standard Linux syscalls are used. */
#include "doomgeneric.h"
#include "doomkeys.h"
#include "hyenawm.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

static hwm_win g_win;

#define QLEN 64
static unsigned short g_q[QLEN];            /* (pressed << 8) | doomkey */
static int g_qh, g_qt;

static const char k_ascii[0x3A] = {
    0, 0, '1','2','3','4','5','6','7','8','9','0','-','=', 0, 0,
    'q','w','e','r','t','y','u','i','o','p','[',']', 0, 0, 'a','s',
    'd','f','g','h','j','k','l',';','\'','`', 0, '\\','z','x','c','v',
    'b','n','m',',','.','/', 0, '*', 0, ' ',
};

static int map_key(int code) {
    int sc = code & 0xFF, ext = code & 0x100;
    if (ext) {
        switch (sc) {
        case 0x48: return KEY_UPARROW;    case 0x50: return KEY_DOWNARROW;
        case 0x4B: return KEY_LEFTARROW;  case 0x4D: return KEY_RIGHTARROW;
        case 0x1D: return KEY_FIRE;       case 0x38: return KEY_LALT;
        case 0x1C: return KEY_ENTER;      case 0x47: return KEY_HOME;
        case 0x4F: return KEY_END;        case 0x49: return KEY_PGUP;
        case 0x51: return KEY_PGDN;       case 0x53: return KEY_DEL;
        }
        return 0;
    }
    switch (sc) {
    case 0x01: return KEY_ESCAPE;   case 0x1C: return KEY_ENTER;
    case 0x0F: return KEY_TAB;      case 0x0E: return KEY_BACKSPACE;
    case 0x1D: return KEY_FIRE;     case 0x39: return KEY_USE;
    case 0x2A: case 0x36: return KEY_RSHIFT;
    case 0x38: return KEY_LALT;
    case 0x0C: return KEY_MINUS;    case 0x0D: return KEY_EQUALS;
    case 0x57: return KEY_F11;      case 0x58: return KEY_F12;
    }
    if (sc >= 0x3B && sc <= 0x44) return 0x80 + sc;     /* F1..F10 */
    if (sc < (int)sizeof k_ascii && k_ascii[sc]) return (unsigned char)k_ascii[sc];
    return 0;
}

static void pump_events(void) {
    hwm_event ev;
    while (hwm_poll(&g_win, &ev)) {
        if (ev.type == HWM_CLOSE) { hwm_close(&g_win); exit(0); }
        if (ev.type != HWM_RAWKEY) continue;
        int k = map_key(ev.code);
        if (!k) continue;
        int nh = (g_qh + 1) % QLEN;
        if (nh == g_qt) continue;
        g_q[g_qh] = (unsigned short)(((ev.value ? 1 : 0) << 8) | (k & 0xFF));
        g_qh = nh;
    }
}

void DG_Init(void) {
    if (hwm_open(&g_win, DOOMGENERIC_RESX, DOOMGENERIC_RESY, "Doom") != 0) {
        fprintf(stderr, "doom: cannot open a window\n");
        exit(1);
    }
}

void DG_DrawFrame(void) {
    memcpy(g_win.buf, DG_ScreenBuffer, (size_t)DOOMGENERIC_RESX * DOOMGENERIC_RESY * 4);
    hwm_present(&g_win);
    pump_events();
}

void DG_SleepMs(uint32_t ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, 0);
}

uint32_t DG_GetTicksMs(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

int DG_GetKey(int *pressed, unsigned char *key) {
    if (g_qt == g_qh) return 0;
    unsigned short e = g_q[g_qt]; g_qt = (g_qt + 1) % QLEN;
    *pressed = e >> 8; *key = (unsigned char)(e & 0xFF);
    return 1;
}

void DG_SetWindowTitle(const char *title) { (void)title; }

int main(int argc, char **argv) {
    /* Default to the shareware IWAD on the system disk. */
    static char *def[] = { "doom", "-iwad", "/data/doom1.wad", 0 };
    if (argc < 2) { argc = 3; argv = def; }
    doomgeneric_Create(argc, argv);
    for (;;) doomgeneric_Tick();
}
