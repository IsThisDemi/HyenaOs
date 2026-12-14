/* doomgeneric backend per HyenaOS: /dev/fb0 (grafica) + /dev/input/event0
 * (tastiera) + clock_gettime/nanosleep.  Solo interfacce Linux standard. */
#include "doomgeneric.h"
#include "doomkeys.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>

static uint32_t *g_fb;
static uint32_t  g_xres, g_yres, g_stride;
static int       g_ev = -1, g_fbfd = -1;
static uint32_t  g_scale = 1, g_dw, g_dh, g_ox, g_oy;

void DG_Init(void) {
    int fd = open("/dev/fb0", O_RDWR);
    uint32_t vs[40]; ioctl(fd, 0x4600u, vs);
    g_xres = vs[0]; g_yres = vs[1];
    uint8_t fs[80]; ioctl(fd, 0x4602u, fs);
    uint32_t smem = *(uint32_t*)(fs+24);
    g_stride = (*(uint32_t*)(fs+48)) / 4u;
    g_fb = (uint32_t*)mmap(0, smem, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    g_fbfd = fd;
    uint32_t sx = g_xres / DOOMGENERIC_RESX, sy = g_yres / DOOMGENERIC_RESY;
    g_scale = sx < sy ? sx : sy;
    if (g_scale < 1) g_scale = 1;
    if (g_scale > 3) g_scale = 3;                 /* cap: meno pixel = piu' fps */
    g_dw = DOOMGENERIC_RESX * g_scale; g_dh = DOOMGENERIC_RESY * g_scale;
    g_ox = (g_xres - g_dw) / 2; g_oy = (g_yres - g_dh) / 2;
    g_ev = open("/dev/input/event0", O_RDONLY);
}

void DG_DrawFrame(void) {
    if (!g_fb) return;
    uint32_t s = g_scale;
    for (uint32_t y = 0; y < g_dh; y++) {
        uint32_t *src = DG_ScreenBuffer + (y / s) * DOOMGENERIC_RESX;
        uint32_t *dst = g_fb + (g_oy + y) * g_stride + g_ox;
        uint32_t dx = 0;
        for (uint32_t sxi = 0; sxi < DOOMGENERIC_RESX; sxi++) {
            uint32_t p = src[sxi];
            for (uint32_t k = 0; k < s; k++) dst[dx++] = p;
        }
    }
    uint32_t rect[4] = { g_ox, g_oy, g_dw, g_dh };
    ioctl(g_fbfd, 0x4680u, rect);                 /* presenta solo la regione */

    static uint32_t frames = 0, t0 = 0;
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t now = (uint32_t)ts.tv_sec;
    if (t0 == 0) t0 = now;
    frames++;
    if (now - t0 >= 2) { printf("HYENA-FPS: %u\n", frames / (now - t0)); frames = 0; t0 = now; }
}

uint32_t DG_GetTicksMs(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)(ts.tv_sec*1000u + ts.tv_nsec/1000000u);
}
void DG_SleepMs(uint32_t ms) {
    struct timespec ts = { ms/1000u, (long)(ms%1000u)*1000000L };
    nanosleep(&ts, 0);
}
void DG_SetWindowTitle(const char *t) { (void)t; }

static unsigned char kc_to_doom(uint16_t kc) {
    switch (kc) {
        case 28:  return KEY_ENTER;
        case 1:   return KEY_ESCAPE;
        case 105: return KEY_LEFTARROW;   case 106: return KEY_RIGHTARROW;
        case 103: return KEY_UPARROW;     case 108: return KEY_DOWNARROW;
        case 29: case 97: return KEY_FIRE;
        case 57:  return KEY_USE;
        case 42: case 54: return KEY_RSHIFT;
        case 56: case 100: return KEY_LALT;
    }
    static const char row1[] = "1234567890";
    static const char qrow[] = "qwertyuiop";
    static const char arow[] = "asdfghjkl";
    static const char zrow[] = "zxcvbnm";
    if (kc >= 2  && kc <= 11) return row1[kc-2];
    if (kc >= 16 && kc <= 25) return qrow[kc-16];
    if (kc >= 30 && kc <= 38) return arow[kc-30];
    if (kc >= 44 && kc <= 50) return zrow[kc-44];
    return 0;
}

int DG_GetKey(int *pressed, unsigned char *key) {
    if (g_ev < 0) return 0;
    uint8_t e[24];
    if (read(g_ev, e, 24) != 24) return 0;
    uint16_t type = *(uint16_t*)(e+16);
    uint16_t code = *(uint16_t*)(e+18);
    int32_t  val  = *(int32_t*) (e+20);
    if (type != 1) return 0;
    unsigned char dk = kc_to_doom(code);
    if (!dk) return 0;
    *pressed = val ? 1 : 0;
    *key = dk;
    return 1;
}

int main(int argc, char **argv) {
    static char *nargv[12]; int nargc = 0;
    nargv[nargc++] = argv[0];
    nargv[nargc++] = "-iwad";
    nargv[nargc++] = "/data/doom1.wad";
    nargv[nargc++] = "-nosound";
    nargv[nargc++] = "-nomusic";
    nargv[nargc++] = "-nosfx";
    for (int i = 1; i < argc && nargc < 11; i++) nargv[nargc++] = argv[i];
    doomgeneric_Create(nargc, nargv);
    for (;;) doomgeneric_Tick();
    return 0;
}
