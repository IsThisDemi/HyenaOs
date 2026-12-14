#pragma once
#include <stdint.h>

#define VGA_COLOR_WHITE_ON_BLACK   0x0F
#define VGA_COLOR_GREEN_ON_BLACK   0x0A
#define VGA_COLOR_CYAN_ON_BLACK    0x0B
#define VGA_COLOR_YELLOW_ON_BLACK  0x0E

void     vga_clear(void);
void     vga_putchar(char c);
void     vga_print(const char *s);
void     vga_print_hex64(uint64_t val);
void     vga_print_dec64(uint64_t val);
void     vga_set_color(uint8_t c);
uint8_t  vga_get_color(void);

/* Hook opzionale: se impostato, ogni vga_putchar() chiama anche questo
 * callback (usato dal WM per reindirizzare l'output verso il terminale GUI). */
typedef void (*vga_gui_cb_t)(char c);
void vga_set_gui_cb(vga_gui_cb_t cb);
