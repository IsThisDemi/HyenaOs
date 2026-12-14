/* kernel/fb.c — driver framebuffer lineare VESA/VBE
 *
 * Usa il pdt_fb_table (4 KB pre-allocato nel BSS di boot.asm) per mappare
 * il framebuffer fisico con hugepage 2 MB, senza richiedere frame PMM.
 * Il framebuffer viene mappato in identità (virt == phys), come il kernel.
 */

#include "../include/fb.h"
#include "../include/font_aa.h"
#include <stdint.h>
#include <stddef.h>
#ifndef HYENA_ARM64
#include "../include/kmalloc.h"
#include "../include/mm.h"
/* Page-table symbols exported da boot.asm */
extern uint64_t pdpt_table[];
extern uint64_t pdt_fb_table[];
#define IRQ_OFF() __asm__ volatile("cli")
#define IRQ_ON()  __asm__ volatile("sti")
#else
/* ARM: la "VRAM" è il framebuffer virtio-gpu in RAM; il flush lo spinge a schermo. */
extern int virtio_gpu_flush(void);
#define DIRECTMAP_BASE 0xFFFF800000000000ULL   /* non usato su ARM (identity map) */
#define IRQ_OFF() __asm__ volatile("msr daifset, #3" ::: "memory")
#define IRQ_ON()  __asm__ volatile("msr daifclr, #3" ::: "memory")
#endif

/* ── Font 8×8 (ASCII 0x20–0x7E) ────────────────────────────────────────── */
/* Ogni carattere = 8 byte (una byte per riga, bit MSB = pixel sinistro).   */
static const uint8_t font8x8[128][8] = {
    /* 0x00-0x1F: controllo — blank */
    [0 ... 31] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},

    /* 0x20 ' '  */ [0x20]={0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x21 '!'  */ [0x21]={0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00},
    /* 0x22 '"'  */ [0x22]={0x36,0x36,0x24,0x00,0x00,0x00,0x00,0x00},
    /* 0x23 '#'  */ [0x23]={0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00},
    /* 0x24 '$'  */ [0x24]={0x0C,0x1F,0x30,0x1E,0x03,0x3E,0x0C,0x00},
    /* 0x25 '%'  */ [0x25]={0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00},
    /* 0x26 '&'  */ [0x26]={0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00},
    /* 0x27 '\'' */ [0x27]={0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00},
    /* 0x28 '('  */ [0x28]={0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00},
    /* 0x29 ')'  */ [0x29]={0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00},
    /* 0x2A '*'  */ [0x2A]={0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00},
    /* 0x2B '+'  */ [0x2B]={0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00},
    /* 0x2C ','  */ [0x2C]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06},
    /* 0x2D '-'  */ [0x2D]={0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00},
    /* 0x2E '.'  */ [0x2E]={0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00},
    /* 0x2F '/'  */ [0x2F]={0x60,0x30,0x18,0x0C,0x06,0x03,0x00,0x00},

    /* 0x30 '0'  */ [0x30]={0x1E,0x33,0x3B,0x37,0x33,0x33,0x1E,0x00},
    /* 0x31 '1'  */ [0x31]={0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00},
    /* 0x32 '2'  */ [0x32]={0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00},
    /* 0x33 '3'  */ [0x33]={0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00},
    /* 0x34 '4'  */ [0x34]={0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00},
    /* 0x35 '5'  */ [0x35]={0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00},
    /* 0x36 '6'  */ [0x36]={0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00},
    /* 0x37 '7'  */ [0x37]={0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00},
    /* 0x38 '8'  */ [0x38]={0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00},
    /* 0x39 '9'  */ [0x39]={0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00},
    /* 0x3A ':'  */ [0x3A]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00,0x00},
    /* 0x3B ';'  */ [0x3B]={0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x06,0x00},
    /* 0x3C '<'  */ [0x3C]={0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00},
    /* 0x3D '='  */ [0x3D]={0x00,0x00,0x3F,0x00,0x3F,0x00,0x00,0x00},
    /* 0x3E '>'  */ [0x3E]={0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00},
    /* 0x3F '?'  */ [0x3F]={0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00},

    /* 0x40 '@'  */ [0x40]={0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00},
    /* 0x41 'A'  */ [0x41]={0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00},
    /* 0x42 'B'  */ [0x42]={0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00},
    /* 0x43 'C'  */ [0x43]={0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00},
    /* 0x44 'D'  */ [0x44]={0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00},
    /* 0x45 'E'  */ [0x45]={0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00},
    /* 0x46 'F'  */ [0x46]={0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00},
    /* 0x47 'G'  */ [0x47]={0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00},
    /* 0x48 'H'  */ [0x48]={0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00},
    /* 0x49 'I'  */ [0x49]={0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    /* 0x4A 'J'  */ [0x4A]={0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00},
    /* 0x4B 'K'  */ [0x4B]={0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00},
    /* 0x4C 'L'  */ [0x4C]={0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00},
    /* 0x4D 'M'  */ [0x4D]={0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00},
    /* 0x4E 'N'  */ [0x4E]={0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00},
    /* 0x4F 'O'  */ [0x4F]={0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00},

    /* 0x50 'P'  */ [0x50]={0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00},
    /* 0x51 'Q'  */ [0x51]={0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00},
    /* 0x52 'R'  */ [0x52]={0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00},
    /* 0x53 'S'  */ [0x53]={0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00},
    /* 0x54 'T'  */ [0x54]={0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    /* 0x55 'U'  */ [0x55]={0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00},
    /* 0x56 'V'  */ [0x56]={0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00},
    /* 0x57 'W'  */ [0x57]={0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00},
    /* 0x58 'X'  */ [0x58]={0x63,0x63,0x36,0x1C,0x36,0x63,0x63,0x00},
    /* 0x59 'Y'  */ [0x59]={0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00},
    /* 0x5A 'Z'  */ [0x5A]={0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00},
    /* 0x5B '['  */ [0x5B]={0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00},
    /* 0x5C '\\' */ [0x5C]={0x03,0x06,0x0C,0x18,0x30,0x60,0x00,0x00},
    /* 0x5D ']'  */ [0x5D]={0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00},
    /* 0x5E '^'  */ [0x5E]={0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00},
    /* 0x5F '_'  */ [0x5F]={0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF},

    /* 0x60 '`'  */ [0x60]={0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00},
    /* 0x61 'a'  */ [0x61]={0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00},
    /* 0x62 'b'  */ [0x62]={0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00},
    /* 0x63 'c'  */ [0x63]={0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00},
    /* 0x64 'd'  */ [0x64]={0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00},
    /* 0x65 'e'  */ [0x65]={0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00},
    /* 0x66 'f'  */ [0x66]={0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00},
    /* 0x67 'g'  */ [0x67]={0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F},
    /* 0x68 'h'  */ [0x68]={0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00},
    /* 0x69 'i'  */ [0x69]={0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00},
    /* 0x6A 'j'  */ [0x6A]={0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E},
    /* 0x6B 'k'  */ [0x6B]={0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00},
    /* 0x6C 'l'  */ [0x6C]={0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    /* 0x6D 'm'  */ [0x6D]={0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00},
    /* 0x6E 'n'  */ [0x6E]={0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00},
    /* 0x6F 'o'  */ [0x6F]={0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00},

    /* 0x70 'p'  */ [0x70]={0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F},
    /* 0x71 'q'  */ [0x71]={0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78},
    /* 0x72 'r'  */ [0x72]={0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00},
    /* 0x73 's'  */ [0x73]={0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00},
    /* 0x74 't'  */ [0x74]={0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00},
    /* 0x75 'u'  */ [0x75]={0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00},
    /* 0x76 'v'  */ [0x76]={0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00},
    /* 0x77 'w'  */ [0x77]={0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00},
    /* 0x78 'x'  */ [0x78]={0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00},
    /* 0x79 'y'  */ [0x79]={0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F},
    /* 0x7A 'z'  */ [0x7A]={0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00},
    /* 0x7B '{'  */ [0x7B]={0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00},
    /* 0x7C '|'  */ [0x7C]={0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00},
    /* 0x7D '}'  */ [0x7D]={0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00},
    /* 0x7E '~'  */ [0x7E]={0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00},
    /* 0x7F DEL  */ [0x7F]={0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF,0xFF},
};

/* ── Font 16×16 (generato a runtime da font8x8 con 2× scaling in X e Y) ─── *
 * Ogni bit della riga sorgente viene espanso a 2 pixel in orizzontale,       *
 * e ogni riga viene scritta due volte consecutive (raddoppio verticale).     *
 * Risultato: glyph quadrati 16×16 px, leggibili su display HD.              *
 * Encoding: bit N del uint16_t → pixel alla colonna N (bit 0 = sinistra).   */
static uint16_t g_font16[128][16];

static void build_font16(void) {
    for (int ch = 0; ch < 128; ch++) {
        for (int row = 0; row < 8; row++) {
            uint8_t  src  = font8x8[ch][row];
            uint16_t wide = 0;
            for (int b = 0; b < 8; b++)
                if (src & (1u << b)) wide |= (3u << (2 * b)); /* ogni bit → 2 pixel */
            g_font16[ch][row * 2]     = wide;
            g_font16[ch][row * 2 + 1] = wide;
        }
    }
}

/* ── Stato del framebuffer ──────────────────────────────────────────────── */
static uint8_t  *g_fb       = NULL;   /* framebuffer fisico (VRAM) */
static uint64_t  g_fb_phys  = 0;      /* indirizzo FISICO del fb (per mmap /dev/fb0) */
static int       g_fb_umap  = 0;      /* 1 = un programma ha mappato /dev/fb0        */
static int       g_fb_apres = 0;      /* 1 = l'app presenta i frame da sé (ioctl)    */
static uint32_t  g_width    = 0;
static uint32_t  g_height   = 0;
static uint32_t  g_pitch    = 0;   /* byte per riga */
static uint8_t   g_bpp      = 0;
static uint32_t  g_bytes_pp = 0;   /* byte per pixel (2, 3 o 4) */
static int       g_ready    = 0;

/* ── Double buffering ───────────────────────────────────────────────────── *
 * Tutte le scritture avvengono su g_backbuf (RAM normale).                 *
 * fb_flush_rect() copia la regione sporca da backbuf → VRAM in un colpo,  *
 * eliminando lo screen tearing.                                             *
 * 9 MB coprono fino a 1920×1080 @32bpp (8.3 MB) con margine.              */
#define FB_BACKBUF_MAX (9u * 1024u * 1024u)
static uint8_t  g_backbuf[FB_BACKBUF_MAX] __attribute__((aligned(64)));
static uint8_t *g_draw = (void *)0;   /* render target (backbuf o g_fb) */
static int      g_dbl  = 0;           /* 1 = double buffering attivo     */

/* Posizione e ampiezza dei canali colore (da Multiboot2 tag type=1) */
static uint8_t   g_r_pos = 16, g_r_sz = 8;   /* default 32bpp BGRX */
static uint8_t   g_g_pos =  8, g_g_sz = 8;
static uint8_t   g_b_pos =  0, g_b_sz = 8;

/* Converte 0x00RRGGBB → formato nativo del framebuffer */
static inline uint32_t color_pack(uint32_t xrgb) {
    uint32_t r = (xrgb >> 16) & 0xFF;
    uint32_t g = (xrgb >>  8) & 0xFF;
    uint32_t b =  xrgb        & 0xFF;
    return ((r >> (8 - g_r_sz)) << g_r_pos) |
           ((g >> (8 - g_g_sz)) << g_g_pos) |
           ((b >> (8 - g_b_sz)) << g_b_pos);
}

/* Converte formato nativo → 0x00RRGGBB */
static inline uint32_t color_unpack(uint32_t native) {
    uint32_t r = ((native >> g_r_pos) & ((1u << g_r_sz)-1)) << (8 - g_r_sz);
    uint32_t g = ((native >> g_g_pos) & ((1u << g_g_sz)-1)) << (8 - g_g_sz);
    uint32_t b = ((native >> g_b_pos) & ((1u << g_b_sz)-1)) << (8 - g_b_sz);
    return (r << 16) | (g << 8) | b;
}

/* ── Mapping del framebuffer tramite pdt_fb_table ────────────────────────
 *
 * Usiamo hugepages 2 MB (PS bit) nel PDT dedicato al framebuffer.
 * pdpt_table e pdt_fb_table sono nel BSS (0–2 MB, sempre accessibili).
 *
 * Virtualizzazione: identità (virt == phys).
 * Flags PTE hugepage: P | RW | PS | PWT | PCD = 0x9B
 *   bit0  P    present
 *   bit1  RW   read/write
 *   bit3  PWT  write-through
 *   bit4  PCD  cache disable (MMIO)
 *   bit7  PS   page size (2 MB hugepage)
 */
#ifndef HYENA_ARM64
static void fb_map_region(uint64_t phys, uint32_t size_bytes) {
    /* Quanti slot PDPT? Ogni slot copre 1 GB (2^30 byte).
     * Per il framebuffer useremo un solo PDPT entry.               */
    uint64_t pdptx = (phys >> 30) & 0x1FF;

    /* Zero il pdt_fb_table */
    for (int i = 0; i < 512; i++) pdt_fb_table[i] = 0ULL;

    /* Collega PDPT[pdptx] → pdt_fb_table */
    pdpt_table[pdptx] = (uint64_t)(uintptr_t)pdt_fb_table | 0x7ULL; /* P|RW|U */

    /* Mappa 2 MB hugepages fino a coprire size_bytes */
    uint32_t n2mb = (size_bytes + 0x1FFFFF) >> 21;  /* arrotonda su */
    for (uint32_t i = 0; i < n2mb; i++) {
        uint64_t page_phys = (phys & ~((uint64_t)0x1FFFFF)) + ((uint64_t)i << 21);
        uint64_t pdtx = ((page_phys >> 21) & 0x1FF);
        pdt_fb_table[pdtx] = page_phys | 0x9BULL; /* P|RW|PS|PWT|PCD */
    }

    /* Flush TLB completo (ricarica CR3) */
    {
        uint64_t cr3;
        __asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
        __asm__ volatile("mov %0, %%cr3" :: "r"(cr3) : "memory");
    }
}

/* Public wrapper: map an MMIO region (called by virtgpu before BAR access). */
void fb_map_mmio(uint64_t phys, uint32_t size) {
    fb_map_region(phys, size);
}
#else
void fb_map_mmio(uint64_t phys, uint32_t size) { (void)phys; (void)size; }
#endif

/* ── API pubblica ───────────────────────────────────────────────────────── */

void fb_init(uint64_t addr, uint32_t width, uint32_t height,
             uint32_t pitch, uint8_t bpp,
             uint8_t r_pos, uint8_t r_sz,
             uint8_t g_pos, uint8_t g_sz,
             uint8_t b_pos, uint8_t b_sz) {
    /* Genera il font 8×16 bitmap (fallback pre-AA) */
    build_font16();
    /* Font TrueType anti-aliased: altezza glifo 26 px in cella FONT_H=28. */
    font_aa_init(26);

    /* Supporta 16, 24 e 32 bpp */
    if ((bpp != 16 && bpp != 24 && bpp != 32) || addr == 0) return;

    uint32_t fb_bytes = pitch * height;
#ifdef HYENA_ARM64
    /* ARM: `addr` è il framebuffer virtio-gpu in RAM (identity map, niente paging). */
    (void)fb_bytes;
    g_fb = (uint8_t *)(uintptr_t)addr;
    g_fb_phys = addr;
#else
    if (addr >= DIRECTMAP_BASE) {
        /* virtio-gpu: framebuffer in RAM, già un puntatore del direct map
         * (accessibile sotto ogni CR3 via PML4[256] condiviso).              */
        g_fb = (uint8_t *)(uintptr_t)addr;
        g_fb_phys = addr - DIRECTMAP_BASE;      /* fisico (per mmap di /dev/fb0) */
    } else {
        /* VBE: `addr` è un fisico MMIO alto — mappalo (fb_map_region, low
         * identity) e usalo via il direct map se coperto.                    */
        if (addr >= 0x8000000ULL)
            fb_map_region(addr, fb_bytes);
        g_fb = (uint8_t *)(uintptr_t)addr;
        g_fb_phys = addr;                       /* identità                     */
    }
#endif
    g_width    = width;
    g_height   = height;
    g_pitch    = pitch;
    g_bpp      = bpp;
    g_bytes_pp = bpp / 8;

    /* Campi colore — fallback per 32 bpp BGRX se info assente */
    if (r_sz == 0) { r_pos=16; r_sz=8; g_pos=8; g_sz=8; b_pos=0; b_sz=8; }
    g_r_pos = r_pos; g_r_sz = r_sz;
    g_g_pos = g_pos; g_g_sz = g_sz;
    g_b_pos = b_pos; g_b_sz = b_sz;

    /* Abilita double buffering se il framebuffer entra nel back buffer */
    g_dbl  = (pitch * height <= FB_BACKBUF_MAX);
    g_draw = g_dbl ? g_backbuf : g_fb;

    g_ready = 1;

    fb_fill_rect(0, 0, width, height, FB_BLACK);
    /* Copia lo schermo nero iniziale su VRAM */
    if (g_dbl) {
        uint32_t nbytes = pitch * height;
        uint64_t *dst = (uint64_t *)g_fb;
        uint64_t *src = (uint64_t *)g_backbuf;
        for (uint32_t i = 0; i < nbytes / 8; i++) dst[i] = src[i];
    }
}

int      fb_ready(void)  { return g_ready; }
uint32_t fb_width(void)  { return g_width; }
uint32_t fb_height(void) { return g_height; }
uint32_t fb_bpp(void)    { return g_bpp; }

/* ── Esposizione per /dev/fb0 (mmap + ioctl fbdev) ───────────────────────── */
uint64_t fb_phys(void)   { return g_fb_phys; }
uint32_t fb_pitch(void)  { return g_pitch; }
uint32_t fb_size(void)   { return g_pitch * g_height; }
uint8_t  fb_rpos(void)   { return g_r_pos; }  uint8_t fb_rsz(void) { return g_r_sz; }
uint8_t  fb_gpos(void)   { return g_g_pos; }  uint8_t fb_gsz(void) { return g_g_sz; }
uint8_t  fb_bpos(void)   { return g_b_pos; }  uint8_t fb_bsz(void) { return g_b_sz; }
/* Un programma ha mappato /dev/fb0: l'idle loop presenta g_fb→host ogni giro e
 * NON copia il back buffer (che sovrascriverebbe le scritture dirette). */
void     fb_set_user_mapped(int on) { g_fb_umap = on ? 1 : 0; if (!on) g_fb_apres = 0; }
int      fb_user_mapped(void)       { return g_fb_umap; }
/* L'app presenta esplicitamente i suoi frame (ioctl FBIO_PRESENT) → l'idle loop
 * non fa il full-screen flush (che sarebbe ridondante e costoso). */
void     fb_set_app_present(int on) { g_fb_apres = on ? 1 : 0; }
int      fb_app_present(void)       { return g_fb_apres; }

/* ── Pixel e rettangoli ─────────────────────────────────────────────────── */

uint32_t fb_get_pixel(uint32_t x, uint32_t y) {
    if (!g_ready || x >= g_width || y >= g_height) return 0;
    uint8_t *p = g_draw + y * g_pitch + x * g_bytes_pp;
    uint32_t native;
    if      (g_bpp == 32) native = *(uint32_t *)p;
    else if (g_bpp == 16) native = *(uint16_t *)p;
    else /* 24 */         native = p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16);
    return color_unpack(native);
}

void fb_put_pixel(uint32_t x, uint32_t y, uint32_t color) {
    if (!g_ready || x >= g_width || y >= g_height) return;
    uint8_t *p = g_draw + y * g_pitch + x * g_bytes_pp;
    uint32_t n = color_pack(color);
    if      (g_bpp == 32) *(uint32_t *)p = n;
    else if (g_bpp == 16) *(uint16_t *)p = (uint16_t)n;
    else { p[0]=(uint8_t)n; p[1]=(uint8_t)(n>>8); p[2]=(uint8_t)(n>>16); }
}

void fb_put_pixel_alpha(uint32_t x, uint32_t y, uint32_t color, uint8_t alpha) {
    if (!g_ready || x >= g_width || y >= g_height) return;
    if (alpha == 255) { fb_put_pixel(x, y, color); return; }
    if (alpha == 0)   return;
    uint32_t bg  = fb_get_pixel(x, y);
    uint32_t inv = 255u - (uint32_t)alpha;
    uint32_t r = ((color >> 16 & 0xFFu) * (uint32_t)alpha + (bg >> 16 & 0xFFu) * inv) >> 8;
    uint32_t g = ((color >>  8 & 0xFFu) * (uint32_t)alpha + (bg >>  8 & 0xFFu) * inv) >> 8;
    uint32_t b = ((color       & 0xFFu) * (uint32_t)alpha + (bg       & 0xFFu) * inv) >> 8;
    fb_put_pixel(x, y, FB_RGB(r, g, b));
}

void fb_fill_rect_alpha(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                        uint32_t color, uint8_t alpha) {
    if (!g_ready) return;
    for (uint32_t cy = y; cy < y + h && cy < g_height; cy++)
        for (uint32_t cx = x; cx < x + w && cx < g_width; cx++)
            fb_put_pixel_alpha(cx, cy, color, alpha);
}

/* Cattura/ripristina una regione del backbuffer (copia per riga, veloce) —
 * usato per cachare uno sfondo e ridisegnarci sopra (es. magnificazione dock).
 * `buf` deve essere grande w*h*bytes_pp.  */
uint32_t fb_bytes_pp(void) { return g_bytes_pp; }

void fb_capture_region(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint8_t *buf) {
    if (!g_ready) return;
    uint32_t bpp = g_bytes_pp;
    for (uint32_t r = 0; r < h && (y + r) < g_height; r++) {
        const uint8_t *src = g_draw + (uint64_t)(y + r) * g_pitch + (uint64_t)x * bpp;
        uint8_t *dst = buf + (uint64_t)r * w * bpp;
        uint32_t rw = (x + w <= g_width) ? w : (g_width - x);
        for (uint32_t k = 0; k < rw * bpp; k++) dst[k] = src[k];
    }
}
void fb_restore_region(uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *buf) {
    if (!g_ready) return;
    uint32_t bpp = g_bytes_pp;
    for (uint32_t r = 0; r < h && (y + r) < g_height; r++) {
        uint8_t *dst = g_draw + (uint64_t)(y + r) * g_pitch + (uint64_t)x * bpp;
        const uint8_t *src = buf + (uint64_t)r * w * bpp;
        uint32_t rw = (x + w <= g_width) ? w : (g_width - x);
        for (uint32_t k = 0; k < rw * bpp; k++) dst[k] = src[k];
    }
}

/* Rettangolo arrotondato translucido (pill del dock/menu glass). */
void fb_fill_rounded_rect_alpha(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                uint32_t r, uint32_t color, uint8_t alpha) {
    if (!g_ready || w == 0 || h == 0) return;
    if (r * 2u > w) r = w / 2u;
    if (r * 2u > h) r = h / 2u;
    for (uint32_t cy = y; cy < y + h && cy < g_height; cy++) {
        for (uint32_t cx = x; cx < x + w && cx < g_width; cx++) {
            uint32_t ddx = 0, ddy = 0; int corner = 0;
            if      (cx < x + r     && cy < y + r)     { ddx = x + r - cx;         ddy = y + r - cy;         corner = 1; }
            else if (cx >= x + w - r && cy < y + r)     { ddx = cx - (x + w - r - 1); ddy = y + r - cy;         corner = 1; }
            else if (cx < x + r     && cy >= y + h - r) { ddx = x + r - cx;         ddy = cy - (y + h - r - 1); corner = 1; }
            else if (cx >= x + w - r && cy >= y + h - r) { ddx = cx - (x + w - r - 1); ddy = cy - (y + h - r - 1); corner = 1; }
            if (corner && ddx * ddx + ddy * ddy > r * r) continue;
            fb_put_pixel_alpha(cx, cy, color, alpha);
        }
    }
}

void fb_draw_shadow(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    /* 3 strati di nero semitrasparente sfumati per simulare ombra morbida */
    if (!g_ready) return;
    fb_fill_rect_alpha(x + 3, y + 4, w,     h,     0x000000u, 50);
    fb_fill_rect_alpha(x + 2, y + 2, w + 1, h + 2, 0x000000u, 28);
    fb_fill_rect_alpha(x + 1, y + 1, w + 3, h + 3, 0x000000u, 12);
}

void fb_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    if (!g_ready) return;
    if (x >= g_width || y >= g_height) return;
    if (x + w > g_width)  w = g_width  - x;
    if (y + h > g_height) h = g_height - y;
    uint32_t n = color_pack(color);
    for (uint32_t row = y; row < y + h; row++) {
        if (g_bpp == 32) {
            uint32_t *p = (uint32_t *)(g_draw + row * g_pitch + x * 4);
            for (uint32_t c = 0; c < w; c++) p[c] = n;
        } else if (g_bpp == 16) {
            uint16_t *p = (uint16_t *)(g_draw + row * g_pitch + x * 2);
            uint16_t n16 = (uint16_t)n;
            for (uint32_t c = 0; c < w; c++) p[c] = n16;
        } else {   /* 24 bpp */
            uint8_t *p = g_draw + row * g_pitch + x * 3;
            uint8_t b0=(uint8_t)n, b1=(uint8_t)(n>>8), b2=(uint8_t)(n>>16);
            for (uint32_t c = 0; c < w; c++) { *p++=b0; *p++=b1; *p++=b2; }
        }
    }
}

/* ── fb_flush_rect / fb_flush ───────────────────────────────────────────── *
 * Copia la regione (x,y,w,h) dal back buffer → VRAM fisica.                *
 * No-op se il double buffering non è attivo.                                */
#ifdef HYENA_ARM64
/* ARM: flushing does NOT touch the scanout immediately.  Every backbuf→scanout
 * copy, the cursor overlay and the GPU transfer happen in one place
 * (fb_present(), called by the compositor task): no races on the virtio-gpu
 * control queue, and only the damaged rectangle is transferred. */
static void fb_copy_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void fb_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) { fb_mark_dirty(x, y, w, h); }
static void fb_copy_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
#else
void fb_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
#endif
    if (!g_dbl || !g_ready) return;
    if (x >= g_width  || y >= g_height) return;
    if (x + w > g_width)  w = g_width  - x;
    if (y + h > g_height) h = g_height - y;
    uint32_t row_bytes = w * g_bytes_pp;
    for (uint32_t row = 0; row < h; row++) {
        uint32_t  off = (y + row) * g_pitch + x * g_bytes_pp;
        uint64_t *dst = (uint64_t *)(g_fb     + off);
        uint64_t *src = (uint64_t *)(g_backbuf + off);
        uint32_t  n64 = row_bytes / 8;
        uint32_t  rem = row_bytes % 8;
        for (uint32_t i = 0; i < n64; i++) dst[i] = src[i];
        uint8_t *db = (uint8_t *)(dst + n64);
        uint8_t *sb = (uint8_t *)(src + n64);
        for (uint32_t i = 0; i < rem; i++) db[i] = sb[i];
    }
}

void fb_flush(void) {
    fb_flush_rect(0, 0, g_width, g_height);
}

/* ── Dirty-rectangle accumulator ────────────────────────────────────────── *
 * IRQ handler e task accodano regioni sporche con fb_mark_dirty().          *
 * Il loop idle chiama fb_flush_pending() una sola volta per iterazione:     *
 * un'unica scrittura VRAM per frame — niente race tra flush concorrenti.    */
static volatile int      g_dirty    = 0;
static volatile uint32_t g_dirty_x1 = 0, g_dirty_y1 = 0;
static volatile uint32_t g_dirty_x2 = 0, g_dirty_y2 = 0;

void fb_mark_dirty(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!g_dbl || !g_ready || w == 0 || h == 0) return;
    if (x >= g_width || y >= g_height) return;
    if (x + w > g_width)  w = g_width  - x;
    if (y + h > g_height) h = g_height - y;
    uint32_t x2 = x + w, y2 = y + h;
    if (!g_dirty) {
        g_dirty_x1 = x;  g_dirty_y1 = y;
        g_dirty_x2 = x2; g_dirty_y2 = y2;
    } else {
        if (x  < g_dirty_x1) g_dirty_x1 = x;
        if (y  < g_dirty_y1) g_dirty_y1 = y;
        if (x2 > g_dirty_x2) g_dirty_x2 = x2;
        if (y2 > g_dirty_y2) g_dirty_y2 = y2;
    }
    g_dirty = 1;
}

int fb_has_dirty(void) { return g_dirty; }

/* Flush del back buffer → VRAM per la regione sporca; se rect != NULL vi scrive
 * [x,y,w,h] flushati.  Ritorna 1 se c'era qualcosa da flushare, 0 altrimenti.
 * Così l'idle loop può presentare al host SOLO quella regione (virtio) invece
 * dell'intero schermo → desktop molto più reattivo sotto emulazione.          */
int fb_flush_pending_rect(uint32_t rect[4]) {
    if (!g_dirty) return 0;
    IRQ_OFF();
    uint32_t x1 = g_dirty_x1, y1 = g_dirty_y1;
    uint32_t x2 = g_dirty_x2, y2 = g_dirty_y2;
    g_dirty = 0;
    IRQ_ON();
    fb_flush_rect(x1, y1, x2 - x1, y2 - y1);
    if (rect) { rect[0] = x1; rect[1] = y1; rect[2] = x2 - x1; rect[3] = y2 - y1; }
    return 1;
}

void fb_flush_pending(void) { fb_flush_pending_rect((void *)0); }

#ifdef HYENA_ARM64
uint32_t *fb_backbuffer(void) { return (uint32_t *)(void *)g_draw; }

/* ── fb_present (ARM) — final presentation step ───────────────────────── *
 * 1. atomically takes the backbuffer damage rectangle;
 * 2. unions it with the cursor rectangle (old + new position);
 * 3. copies backbuf → scanout and draws the cursor as an overlay on the
 *    scanout (the cursor never dirties the backbuffer: no pixel save/restore);
 * 4. transfers only that rectangle to the GPU.  Returns 1 if it presented. */
extern int  virtio_gpu_flush_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h);
extern int  cursor_overlay_rect(uint32_t r[4], uint32_t old_r[4]);   /* arm64_input.c */
extern void cursor_overlay_draw(uint8_t *fb, uint32_t pitch, uint32_t w, uint32_t h,
                                uint32_t cx1, uint32_t cy1, uint32_t cx2, uint32_t cy2);
int fb_present(void) {
    if (!g_ready) return 0;
    uint32_t cr[4], cold[4];
    IRQ_OFF();
    int moved = cursor_overlay_rect(cr, cold);
    int dirty = g_dirty;
    uint32_t x1 = g_dirty_x1, y1 = g_dirty_y1, x2 = g_dirty_x2, y2 = g_dirty_y2;
    g_dirty = 0;
    IRQ_ON();
    if (!dirty && !moved) return 0;
    if (!dirty) { x1 = cr[0]; y1 = cr[1]; x2 = cr[0] + cr[2]; y2 = cr[1] + cr[3]; }
#define UNI(r) do { if ((r)[2] && (r)[3]) { \
        if ((r)[0] < x1) x1 = (r)[0]; if ((r)[1] < y1) y1 = (r)[1]; \
        if ((r)[0] + (r)[2] > x2) x2 = (r)[0] + (r)[2]; \
        if ((r)[1] + (r)[3] > y2) y2 = (r)[1] + (r)[3]; } } while (0)
    if (moved) { UNI(cold); UNI(cr); }
    else if (cr[2] && cr[0] < x2 && cr[0] + cr[2] > x1 && cr[1] < y2 && cr[1] + cr[3] > y1) UNI(cr);
#undef UNI
    if (x2 > g_width) x2 = g_width;
    if (y2 > g_height) y2 = g_height;
    if (x1 >= x2 || y1 >= y2) return 0;
    fb_copy_rect(x1, y1, x2 - x1, y2 - y1);
    cursor_overlay_draw(g_fb, g_pitch, g_width, g_height, x1, y1, x2, y2);
    virtio_gpu_flush_rect(x1, y1, x2 - x1, y2 - y1);
    return 1;
}
#endif

void fb_draw_hline(uint32_t x, uint32_t y, uint32_t len, uint32_t color) {
    fb_fill_rect(x, y, len, 1, color);
}

void fb_draw_vline(uint32_t x, uint32_t y, uint32_t len, uint32_t color) {
    if (!g_ready || x >= g_width) return;
    for (uint32_t i = y; i < y + len && i < g_height; i++)
        fb_put_pixel(x, i, color);
}

void fb_fill_circle(int32_t ocx, int32_t ocy, int32_t r, uint32_t color) {
    if (!g_ready || r <= 0) return;
    int32_t x = 0, y = r, d = 1 - r;
    while (x <= y) {
        /* Scanline ocy ± y, ampiezza 2x+1 */
        int32_t x0 = ocx - x, x1 = ocx + x;
        if (x0 < 0) x0 = 0;
        if (x1 >= (int32_t)g_width) x1 = (int32_t)g_width - 1;
        if (x1 >= x0) {
            if (ocy + y >= 0 && ocy + y < (int32_t)g_height)
                fb_draw_hline((uint32_t)x0, (uint32_t)(ocy+y), (uint32_t)(x1-x0+1), color);
            if (y != 0 && ocy - y >= 0 && ocy - y < (int32_t)g_height)
                fb_draw_hline((uint32_t)x0, (uint32_t)(ocy-y), (uint32_t)(x1-x0+1), color);
        }
        /* Scanline ocy ± x, ampiezza 2y+1 */
        int32_t y0 = ocx - y, y1 = ocx + y;
        if (y0 < 0) y0 = 0;
        if (y1 >= (int32_t)g_width) y1 = (int32_t)g_width - 1;
        if (y1 >= y0) {
            if (ocy + x >= 0 && ocy + x < (int32_t)g_height)
                fb_draw_hline((uint32_t)y0, (uint32_t)(ocy+x), (uint32_t)(y1-y0+1), color);
            if (x != 0 && ocy - x >= 0 && ocy - x < (int32_t)g_height)
                fb_draw_hline((uint32_t)y0, (uint32_t)(ocy-x), (uint32_t)(y1-y0+1), color);
        }
        if (d < 0) { d += 2 * x + 3; }
        else       { d += 2 * (x - y) + 5; y--; }
        x++;
    }
}

void fb_draw_rect_outline(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t color) {
    fb_draw_hline(x,       y,       w,   color);   /* top    */
    fb_draw_hline(x,       y+h-1,   w,   color);   /* bottom */
    fb_draw_vline(x,       y,       h,   color);   /* left   */
    fb_draw_vline(x+w-1,   y,       h,   color);   /* right  */
}

/* ── fb_fill_rect_grad_v ─────────────────────────────────────────────────── */
void fb_fill_rect_grad_v(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                          uint32_t col_top, uint32_t col_bot) {
    if (!g_ready || w == 0 || h == 0) return;
    /* Estrai canali come interi con segno per supportare sia salita che discesa */
    int32_t rt = (int32_t)((col_top >> 16) & 0xFFu);
    int32_t gt = (int32_t)((col_top >>  8) & 0xFFu);
    int32_t bt = (int32_t)( col_top        & 0xFFu);
    int32_t dr = (int32_t)((col_bot >> 16) & 0xFFu) - rt;
    int32_t dg = (int32_t)((col_bot >>  8) & 0xFFu) - gt;
    int32_t db = (int32_t)( col_bot        & 0xFFu) - bt;
    int32_t hi = (int32_t)h;
    for (int32_t i = 0; i < hi; i++) {
        /* t in [0,255] — usa divisione intera, nessun float */
        int32_t t = i * 256 / hi;
        uint32_t r2 = (uint32_t)(rt + dr * t / 256);
        uint32_t g2 = (uint32_t)(gt + dg * t / 256);
        uint32_t b2 = (uint32_t)(bt + db * t / 256);
        fb_draw_hline(x, y + (uint32_t)i, w, FB_RGB(r2, g2, b2));
    }
}

/* ── isqrt32 — radice intera senza float ─────────────────────────────────── */
static uint32_t isqrt32(uint32_t n) {
    uint32_t x = 0, b = 1u << 15;
    while (b) {
        uint32_t t = x | b;
        if (t * t <= n) x = t;
        b >>= 1;
    }
    return x;
}

/* ── fb_fill_rounded_rect ────────────────────────────────────────────────── */
void fb_fill_rounded_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                           uint32_t r, uint32_t color) {
    if (!g_ready || w == 0 || h == 0) return;
    /* Clamp raggio */
    uint32_t rmax = (w < h ? w : h) / 2u;
    if (r > rmax) r = rmax;
    if (r == 0) { fb_fill_rect(x, y, w, h, color); return; }

    /* Striscia centrale verticale */
    fb_fill_rect(x + r, y,     w - 2u * r, h,         color);
    /* Strisce laterali (altezza interna senza gli angoli) */
    fb_fill_rect(x,         y + r, r, h - 2u * r, color);
    fb_fill_rect(x + w - r, y + r, r, h - 2u * r, color);

    /* Quattro quarti di cerchio agli angoli */
    for (uint32_t yd = 0; yd < r; yd++) {
        uint32_t xd = isqrt32(r * r - yd * yd);
        /* Angolo top-left:     centro (x+r, y+r) */
        fb_draw_hline(x + r - xd, y + r - 1u - yd, xd, color);
        /* Angolo top-right:    centro (x+w-1-r, y+r) */
        fb_draw_hline(x + w - r,  y + r - 1u - yd, xd, color);
        /* Angolo bottom-left:  centro (x+r, y+h-1-r) */
        fb_draw_hline(x + r - xd, y + h - r + yd,  xd, color);
        /* Angolo bottom-right: centro (x+w-1-r, y+h-1-r) */
        fb_draw_hline(x + w - r,  y + h - r + yd,  xd, color);
    }
}

/* ── fb_draw_rounded_rect_outline ────────────────────────────────────────── */
void fb_draw_rounded_rect_outline(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                   uint32_t r, uint32_t color) {
    if (!g_ready || w == 0 || h == 0) return;
    uint32_t rmax = (w < h ? w : h) / 2u;
    if (r > rmax) r = rmax;
    if (r == 0) { fb_draw_rect_outline(x, y, w, h, color); return; }

    /* Lati dritti (esclusi gli angoli) */
    fb_draw_hline(x + r, y,         w - 2u * r, color);   /* top    */
    fb_draw_hline(x + r, y + h - 1, w - 2u * r, color);   /* bottom */
    fb_draw_vline(x,         y + r, h - 2u * r, color);   /* left   */
    fb_draw_vline(x + w - 1, y + r, h - 2u * r, color);   /* right  */

    /* Archi agli angoli — pixel del perimetro del quarto cerchio */
    int32_t ri = (int32_t)r;
    int32_t px = ri, py = 0, d = 1 - ri;
    while (px >= py) {
        /* top-left */
        fb_put_pixel(x + r - (uint32_t)px, y + r - (uint32_t)py, color);
        fb_put_pixel(x + r - (uint32_t)py, y + r - (uint32_t)px, color);
        /* top-right */
        fb_put_pixel(x + w - 1 - r + (uint32_t)px, y + r - (uint32_t)py, color);
        fb_put_pixel(x + w - 1 - r + (uint32_t)py, y + r - (uint32_t)px, color);
        /* bottom-left */
        fb_put_pixel(x + r - (uint32_t)px, y + h - 1 - r + (uint32_t)py, color);
        fb_put_pixel(x + r - (uint32_t)py, y + h - 1 - r + (uint32_t)px, color);
        /* bottom-right */
        fb_put_pixel(x + w - 1 - r + (uint32_t)px, y + h - 1 - r + (uint32_t)py, color);
        fb_put_pixel(x + w - 1 - r + (uint32_t)py, y + h - 1 - r + (uint32_t)px, color);
        if (d < 0) { d += 2 * py + 3; }
        else       { d += 2 * (py - px) + 5; px--; }
        py++;
    }
}

/* ── Testo ──────────────────────────────────────────────────────────────── */

void fb_draw_char(uint32_t x, uint32_t y, char c, uint32_t fg, uint32_t bg) {
    if (!g_ready) return;
    /* Percorso moderno: font TrueType anti-aliased (grayscale).  Riempie la
     * cella di sfondo e ci blenda sopra il glifo → testo smooth.            */
    if (font_aa_ready()) {
        fb_fill_rect(x, y, FONT_W, FONT_H, bg);
        font_aa_draw_glyph(x, y, c, fg);
        return;
    }
    /* Fallback bitmap (prima che il font AA sia caricato, o se assente). */
    uint8_t idx = (uint8_t)c & 0x7Fu;
    const uint16_t *glyph = g_font16[idx];   /* font 16×16 scalato 2× */
    for (int row = 0; row < FONT_H; row++) {
        uint16_t bits = glyph[row];
        for (int col = 0; col < FONT_W; col++) {
            uint32_t color = (bits & (1u << col)) ? fg : bg;
            fb_put_pixel(x + (uint32_t)col, y + (uint32_t)row, color);
        }
    }
}

void fb_draw_string(uint32_t x, uint32_t y, const char *s, uint32_t fg, uint32_t bg) {
    if (!g_ready || !s) return;
    uint32_t cx = x;
    for (; *s; s++) {
        if (*s == '\n') { cx = x; y += FONT_H; continue; }
        if (cx + FONT_W > g_width) { cx = x; y += FONT_H; }
        fb_draw_char(cx, y, *s, fg, bg);
        cx += FONT_W;
    }
}

/* Testo a sfondo TRASPARENTE: blenda solo il glifo sul contenuto corrente
 * (per testo sopra wallpaper/dock translucido, senza rettangolo di sfondo). */
void fb_draw_char_t(uint32_t x, uint32_t y, char c, uint32_t fg) {
    if (!g_ready) return;
    if (font_aa_ready()) { font_aa_draw_glyph(x, y, c, fg); return; }
    uint8_t idx = (uint8_t)c & 0x7Fu;
    const uint16_t *glyph = g_font16[idx];
    for (int row = 0; row < FONT_H; row++) {
        uint16_t bits = glyph[row];
        for (int col = 0; col < FONT_W; col++)
            if (bits & (1u << col)) fb_put_pixel(x + (uint32_t)col, y + (uint32_t)row, fg);
    }
}
void fb_draw_string_t(uint32_t x, uint32_t y, const char *s, uint32_t fg) {
    if (!g_ready || !s) return;
    uint32_t cx = x;
    for (; *s; s++) {
        if (*s == '\n') { cx = x; y += FONT_H; continue; }
        if (cx + FONT_W > g_width) { cx = x; y += FONT_H; }
        fb_draw_char_t(cx, y, *s, fg);
        cx += FONT_W;
    }
}

/* ── Image decode (stb_image) ────────────────────────────────────────────── */

/* Forward declarations — implemented in stb_image_impl.c */
extern uint8_t *stbi_load_from_memory(const uint8_t *buf, int len,
                                       int *x, int *y, int *comp, int req_comp);
extern void stbi_image_free(void *retval_from_stbi_load);

uint8_t *fb_decode_image(const uint8_t *data, uint32_t size,
                         uint32_t *out_w, uint32_t *out_h) {
    if (!data || size == 0) return (void *)0;
    int w = 0, h = 0, comp = 0;
    uint8_t *rgba = stbi_load_from_memory(data, (int)size, &w, &h, &comp, 4);
    if (!rgba || w <= 0 || h <= 0) return (void *)0;
    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    return rgba;
}

void fb_decode_image_free(uint8_t *img) {
    stbi_image_free(img);
}

/* Blit RGBA buffer at (dx,dy) — no scaling, ignores alpha channel */
void fb_blit_rgba(uint32_t dx, uint32_t dy,
                  const uint8_t *rgba, uint32_t iw, uint32_t ih) {
    if (!g_ready || !rgba) return;
    for (uint32_t row = 0; row < ih; row++) {
        uint32_t py = dy + row;
        if (py >= g_height) break;
        for (uint32_t col = 0; col < iw; col++) {
            uint32_t px = dx + col;
            if (px >= g_width) break;
            const uint8_t *p = rgba + (row * iw + col) * 4;
            fb_put_pixel(px, py, FB_RGB(p[0], p[1], p[2]));
        }
    }
    fb_mark_dirty(dx, dy, iw, ih);
}

/* Blit RGBA buffer scaled to [dw × dh] using nearest-neighbour */
void fb_blit_rgba_scaled(uint32_t dx, uint32_t dy, uint32_t dw, uint32_t dh,
                          const uint8_t *rgba, uint32_t iw, uint32_t ih) {
    if (!g_ready || !rgba || dw == 0 || dh == 0) return;
    for (uint32_t row = 0; row < dh; row++) {
        uint32_t py = dy + row;
        if (py >= g_height) break;
        uint32_t sy = (row * ih) / dh;
        for (uint32_t col = 0; col < dw; col++) {
            uint32_t px = dx + col;
            if (px >= g_width) break;
            uint32_t sx = (col * iw) / dw;
            const uint8_t *p = rgba + (sy * iw + sx) * 4;
            fb_put_pixel(px, py, FB_RGB(p[0], p[1], p[2]));
        }
    }
    fb_mark_dirty(dx, dy, dw, dh);
}
