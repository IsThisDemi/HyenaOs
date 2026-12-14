#include <stdio.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
int main(void) {
    int fd = open("/dev/fb0", O_RDWR);
    if (fd < 0) { printf("open /dev/fb0 FAILED\n"); return 1; }
    uint32_t vs[40]; ioctl(fd, 0x4600u, vs);          /* FBIOGET_VSCREENINFO */
    uint32_t xres = vs[0], yres = vs[1], bpp = vs[6];
    uint8_t  fs[80]; ioctl(fd, 0x4602u, fs);          /* FBIOGET_FSCREENINFO */
    uint32_t smem = *(uint32_t*)(fs+24), pitch = *(uint32_t*)(fs+48);
    printf("fb: %ux%u %ubpp pitch=%u len=%u\n", xres, yres, bpp, pitch, smem);
    uint32_t *fb = mmap(0, smem, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0);
    if (fb == MAP_FAILED) { printf("mmap FAILED\n"); return 1; }
    uint32_t stride = pitch / 4;
    for (uint32_t y = 0; y < yres; y++)
        for (uint32_t x = 0; x < xres; x++)
            fb[y*stride + x] = ((x*255/xres)<<16) | ((y*255/yres)<<8) | 0x40;
    printf("fbtest: pattern drawn\n");
    fflush(stdout);                     /* mostra subito (poi tiene lo schermo) */
    for (int i = 0; i < 100; i++) sleep(1);
    return 0;
}
