/* tools/gen_font_atlas.c — genera un atlante di glifi AA (grayscale) sull'HOST.
 *
 * Rasterizza un font a una data altezza con stb_truetype e produce un file C con
 * le bitmap di copertura (alpha 0..255) per l'ASCII 32..126 + le metriche
 * (incluso l'advance per glifo, per il testo proporzionale).  Il kernel poi fa
 * solo alpha-blend interi → niente float/SSE nel kernel.
 *
 * Uso:  gen_font_atlas <font.ttf> <pixel_height> <prefisso> > out.c
 *   prefisso = font_atlas (monospace) | font_ui (proporzionale) | ...
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "../kernel/stb_truetype.h"

#define GF 32
#define GL 126

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "uso: %s font.ttf altezza_px prefisso\n", argv[0]); return 1; }
    int px = atoi(argv[2]);
    const char *pfx = argv[3];

    FILE *f = fopen(argv[1], "rb");
    if (!f) { fprintf(stderr, "font non apribile\n"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *ttf = malloc(sz);
    if (fread(ttf, 1, sz, f) != (size_t)sz) { fprintf(stderr, "read err\n"); return 1; }
    fclose(f);

    stbtt_fontinfo fnt;
    if (!stbtt_InitFont(&fnt, ttf, stbtt_GetFontOffsetForIndex(ttf, 0))) {
        fprintf(stderr, "InitFont fallita\n"); return 1;
    }
    float scale = stbtt_ScaleForPixelHeight(&fnt, (float)px);
    int ascent, descent, linegap;
    stbtt_GetFontVMetrics(&fnt, &ascent, &descent, &linegap);
    int ascent_px = (int)(ascent * scale + 0.5f);
    int madv, mlsb; stbtt_GetCodepointHMetrics(&fnt, 'M', &madv, &mlsb);
    int advance_px = (int)(madv * scale + 0.5f);

    printf("/* Generato da tools/gen_font_atlas.c — NON modificare a mano.\n");
    printf(" * %s @%dpx, AA grayscale.  Blit interi (no float). */\n", argv[1], px);
    printf("#include \"../include/font_aa.h\"\n\n");
    printf("const int %s_ascent  = %d;\n", pfx, ascent_px);
    printf("const int %s_advance = %d;\n", pfx, advance_px);
    printf("const int %s_height  = %d;\n\n", pfx, px);

    printf("const unsigned char %s_data[] = {\n", pfx);
    int offsets[GL - GF + 1], ws[GL - GF + 1], hs[GL - GF + 1];
    int xos[GL - GF + 1], yos[GL - GF + 1], advs[GL - GF + 1];
    int cur = 0, col = 0;
    for (int c = GF; c <= GL; c++) {
        int w, h, xo, yo;
        unsigned char *bmp = stbtt_GetCodepointBitmap(&fnt, 0, scale, c, &w, &h, &xo, &yo);
        int adv, lsb; stbtt_GetCodepointHMetrics(&fnt, c, &adv, &lsb);
        int i = c - GF;
        offsets[i] = cur; ws[i] = w; hs[i] = h; xos[i] = xo; yos[i] = yo;
        advs[i] = (int)(adv * scale + 0.5f);
        for (int k = 0; k < w * h; k++) {
            printf("%d,", bmp[k]);
            if (++col == 32) { printf("\n"); col = 0; }
            cur++;
        }
        stbtt_FreeBitmap(bmp, 0);
    }
    printf("\n};\n\n");

    printf("const glyph_meta_t %s_meta[%d] = {\n", pfx, GL - GF + 1);
    for (int c = GF; c <= GL; c++) {
        int i = c - GF;
        printf("  {%d,%d,%d,%d,%d,%d},\n", ws[i], hs[i], xos[i], yos[i], offsets[i], advs[i]);
    }
    printf("};\n");
    return 0;
}
