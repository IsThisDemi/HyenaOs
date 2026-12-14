/* wmdemo — app client del display server HyenaOS (/dev/wm).
 * Crea una finestra, mmappa il buffer RGBA condiviso, disegna, fa commit
 * (present) e reagisce agli eventi input (seat).  Solo syscall Linux standard. */
#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>

#define W 480
#define H 320

#define WM_CREATE  0x5700u
#define WM_PRESENT 0x5701u

int main(void) {
    int fd = open("/dev/wm", O_RDWR);
    if (fd < 0) { printf("wmdemo: open /dev/wm FAILED\n"); return 1; }

    struct { uint32_t w, h; char title[64]; } cr;
    cr.w = W; cr.h = H;
    const char *t = "HyenaOS App Demo";
    int i = 0; for (; t[i] && i < 63; i++) cr.title[i] = t[i]; cr.title[i] = 0;
    if (ioctl(fd, WM_CREATE, &cr) < 0) { printf("wmdemo: WM_CREATE FAILED\n"); return 1; }

    uint32_t *fb = mmap(0, (size_t)W * H * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { printf("wmdemo: mmap FAILED\n"); return 1; }
    printf("wmdemo: finestra creata, in esecuzione\n");

    int bx = W / 2, by = H / 2, running = 1;
    while (running) {
        /* sfondo a gradiente */
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++)
                fb[y * W + x] = ((uint32_t)(x * 255 / W) << 16) |
                                ((uint32_t)(y * 255 / H) << 8) | 0x50u;
        /* box bianco che segue il mouse */
        for (int dy = -22; dy < 22; dy++)
            for (int dx = -22; dx < 22; dx++) {
                int px = bx + dx, py = by + dy;
                if (px >= 0 && px < W && py >= 0 && py < H) fb[py * W + px] = 0x00FFFFFFu;
            }
        ioctl(fd, WM_PRESENT, 0);          /* commit */

        uint8_t ev[256];
        int n = read(fd, ev, sizeof(ev));
        for (int o = 0; o + 16 <= n; o += 16) {
            uint16_t type = *(uint16_t *)(ev + o);
            uint16_t code = *(uint16_t *)(ev + o + 2);
            int32_t  ex   = *(int32_t  *)(ev + o + 4);
            int32_t  ey   = *(int32_t  *)(ev + o + 8);
            if (type == 1) { bx = ex; by = ey; }               /* motion → muovi box */
            else if (type == 4) running = 0;                    /* close */
            else if (type == 3 && (code == 'q' || code == 'Q')) running = 0;  /* key q */
        }
        struct timespec ts = { 0, 16000000L };  /* ~60 fps */
        nanosleep(&ts, 0);
    }
    printf("wmdemo: uscita\n");
    close(fd);
    return 0;
}
