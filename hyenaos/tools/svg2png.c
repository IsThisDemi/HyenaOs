/* svg2png — rasterizes an SVG with nanosvg (the renderer the window server
 * uses for icons) into raw RGBA on stdout, fitted and centred in SIZE×SIZE.
 * Host tool for tools/gen_assets.py:
 *     cc -O2 -Ivendor/nanosvg -o build/svg2png tools/svg2png.c -lm
 *     build/svg2png file.svg 256 > out.rgba */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#define NANOSVG_IMPLEMENTATION
#include "nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvgrast.h"

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: svg2png FILE.svg SIZE > out.rgba\n"); return 2; }
    int size = atoi(argv[2]);
    NSVGimage *img = nsvgParseFromFile(argv[1], "px", 96.0f);
    if (!img || size <= 0) { fprintf(stderr, "svg2png: cannot read %s\n", argv[1]); return 1; }
    float scale = size / (img->width > img->height ? img->width : img->height);
    float tx = (size - img->width * scale) / 2, ty = (size - img->height * scale) / 2;
    unsigned char *px = calloc((size_t)size * size, 4);
    NSVGrasterizer *r = nsvgCreateRasterizer();
    nsvgRasterize(r, img, tx, ty, scale, px, size, size, size * 4);
    fwrite(px, 4, (size_t)size * size, stdout);
    return 0;
}
