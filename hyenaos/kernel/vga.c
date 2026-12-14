#include "../include/vga.h"
#include "../include/serial.h"
#include <stdint.h>
#include <stddef.h>

#define VGA_WIDTH  80
#define VGA_HEIGHT 25
#ifdef HYENA_ARM64
/* ARM: nessuna VGA text memory né porte I/O — la console va solo su serial
 * (PL011) e sulla GUI (g_gui_cb → terminale del WM).  Buffer fittizio. */
static uint16_t g_vga_dummy[VGA_WIDTH * VGA_HEIGHT];
#define VGA_ADDR g_vga_dummy
#else
#include "../include/io.h"
#include "../include/mm.h"
/* VGA text buffer via direct map (0xB8000 fisico) — accessibile sotto ogni CR3. */
#define VGA_ADDR   ((volatile uint16_t *)(0xB8000ULL + DIRECTMAP_BASE))
#endif

static size_t col = 0;
static size_t row = 0;
static uint8_t color = 0x0F;   /* white on black */

/* ── GUI callback ──────────────────────────────────────────────────────── */
static vga_gui_cb_t g_gui_cb = (void *)0;

void vga_set_gui_cb(vga_gui_cb_t cb) { g_gui_cb = cb; }

/* Move the VGA hardware cursor to the current (col, row) position.
 * CRT controller: index 0x0E = cursor high byte, 0x0F = cursor low byte. */
static void vga_update_cursor(void) {
#ifndef HYENA_ARM64
    uint16_t pos = (uint16_t)(row * VGA_WIDTH + col);
    outb(0x3D4, 0x0F);
    outb(0x3D5, (uint8_t)(pos & 0xFF));
    outb(0x3D4, 0x0E);
    outb(0x3D5, (uint8_t)((pos >> 8) & 0xFF));
#endif
}

static inline uint16_t vga_entry(char c, uint8_t clr) {
    return (uint16_t)(unsigned char)c | ((uint16_t)clr << 8);
}

void vga_clear(void) {
    for (size_t i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++)
        VGA_ADDR[i] = vga_entry(' ', color);
    col = 0;
    row = 0;
    vga_update_cursor();
}

static void scroll(void) {
    /* Shift every line up by one */
    for (size_t r = 1; r < VGA_HEIGHT; r++)
        for (size_t c2 = 0; c2 < VGA_WIDTH; c2++)
            VGA_ADDR[(r - 1) * VGA_WIDTH + c2] = VGA_ADDR[r * VGA_WIDTH + c2];
    /* Clear last line */
    for (size_t c2 = 0; c2 < VGA_WIDTH; c2++)
        VGA_ADDR[(VGA_HEIGHT - 1) * VGA_WIDTH + c2] = vga_entry(' ', color);
    row = VGA_HEIGHT - 1;
}

void vga_putchar(char c) {
    serial_putchar(c);            /* mirror to COM1 serial port */
    if (g_gui_cb) g_gui_cb(c);   /* mirror to GUI terminal (se inizializzato) */
    if (c == '\n') {
        col = 0;
        if (++row >= VGA_HEIGHT)
            scroll();
        vga_update_cursor();
        return;
    }
    if (c == '\r') {
        col = 0;
        vga_update_cursor();
        return;
    }
    if (c == '\b') {
        if (col > 0) {
            col--;
        } else if (row > 0) {
            row--;
            col = VGA_WIDTH - 1;
        }
        VGA_ADDR[row * VGA_WIDTH + col] = vga_entry(' ', color);
        vga_update_cursor();
        return;
    }
    VGA_ADDR[row * VGA_WIDTH + col] = vga_entry(c, color);
    if (++col >= VGA_WIDTH) {
        col = 0;
        if (++row >= VGA_HEIGHT)
            scroll();
    }
    vga_update_cursor();
}

void vga_set_color(uint8_t c) { color = c; }
uint8_t vga_get_color(void)   { return color; }

void vga_print(const char *s) {
    for (; *s; s++)
        vga_putchar(*s);
}

void vga_print_hex64(uint64_t val) {
    static const char hex[] = "0123456789abcdef";
    char buf[19];   /* "0x" + 16 hex digits + '\0' */
    buf[0]  = '0';
    buf[1]  = 'x';
    buf[18] = '\0';
    for (int i = 17; i >= 2; i--) {
        buf[i] = hex[val & 0xF];
        val >>= 4;
    }
    vga_print(buf);
}

void vga_print_dec64(uint64_t val) {
    char buf[21];
    int  i = 20;
    buf[20] = '\0';
    if (val == 0) { vga_putchar('0'); return; }
    while (val && i > 0) {
        buf[--i] = (char)('0' + (val % 10));
        val /= 10;
    }
    vga_print(buf + i);
}
