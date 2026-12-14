/* kernel/mouse.c — Driver PS/2 mouse per HyenaOS
 *
 * Supporta:
 *   • Standard PS/2 3-button, 3-byte packets
 *   • IntelliMouse (scroll wheel): rilevato automaticamente alla init;
 *     usa il protocollo a 4 byte con canale Z firmato a 4 bit
 *
 * Flusso init 8042:
 *   1. Enable auxiliary device (0xA8)
 *   2. Abilita IRQ12 nel command byte
 *   3. Reset (0xFF)
 *   4. Detect IntelliMouse via sequenza "magic": rate 200→100→80, poi leggi ID
 *   5. Set defaults (0xF6), enable streaming (0xF4)
 *   6. Unmask IRQ12 su PIC2 + IRQ2 cascade su PIC1
 */

#include "../include/mouse.h"
#include "../include/fb.h"
#include "../include/wm.h"
#include "../include/io.h"
#include <stdint.h>

/* ── Cursore (8×12 px, MSB = pixel sinistro) ─────────────────────────────── */
#define CW  8
#define CH 12
static const uint8_t cursor_shape[CH] = {
    0x80, 0xC0, 0xE0, 0xF0, 0xF8, 0xFC,
    0xFE, 0xF0, 0xD8, 0x18, 0x0C, 0x04,
};
static uint32_t cursor_bg[CH * CW];

/* ── Stato cursore ───────────────────────────────────────────────────────── */
static int32_t  cx     = 512;
static int32_t  cy     = 384;
static int32_t  old_cx = -1;
static int32_t  old_cy = -1;
static uint8_t  buttons = 0;

/* ── Stato packet ────────────────────────────────────────────────────────── */
static uint8_t pkt[4];           /* max 4 byte per IntelliMouse */
static uint8_t pkt_i    = 0;
static uint8_t pkt_size = 3;     /* 3 = standard, 4 = IntelliMouse */

/* ── Helpers 8042 ────────────────────────────────────────────────────────── */
static void ps2_wait_in(void) {
    int t = 200000; while (t-- && (inb(0x64) & 0x02)) ;
}
static void ps2_wait_out(void) {
    int t = 200000; while (t-- && !(inb(0x64) & 0x01)) ;
}
static uint8_t ps2_read(void) { ps2_wait_out(); return inb(0x60); }
static void ps2_cmd(uint8_t cmd) { ps2_wait_in(); outb(0x64, cmd); }
static void ps2_data(uint8_t dat) { ps2_wait_in(); outb(0x60, dat); }

/* Invia un comando al mouse (via 0xD4) e scarta l'ACK */
static void mouse_cmd(uint8_t cmd) {
    ps2_cmd(0xD4); ps2_data(cmd); ps2_read();
}
/* Invia un parametro al mouse (dopo un mouse_cmd) e scarta l'ACK */
static void mouse_param(uint8_t param) {
    ps2_cmd(0xD4); ps2_data(param); ps2_read();
}

/* ── Cursore grafico ─────────────────────────────────────────────────────── */
static void cursor_erase(void) {
    if (old_cx < 0) return;
    for (int r = 0; r < CH; r++)
        for (int c = 0; c < CW; c++)
            fb_put_pixel((uint32_t)(old_cx+c), (uint32_t)(old_cy+r),
                         cursor_bg[r*CW+c]);
}
static void cursor_draw(void) {
    uint32_t sw = fb_width(), sh = fb_height();
    for (int r = 0; r < CH; r++) {
        for (int c = 0; c < CW; c++) {
            int32_t px = cx+c, py = cy+r;
            if (px<0||py<0||(uint32_t)px>=sw||(uint32_t)py>=sh) {
                cursor_bg[r*CW+c] = 0; continue;
            }
            cursor_bg[r*CW+c] = fb_get_pixel((uint32_t)px,(uint32_t)py);
            if (cursor_shape[r] & (0x80u >> c))
                fb_put_pixel((uint32_t)px,(uint32_t)py, 0x00FFFFFF);
        }
    }
    old_cx = cx; old_cy = cy;
}

void cursor_refresh(void) {
    if (old_cx < 0) return;   /* cursore non ancora posizionato */
    old_cx = -1;              /* impedisce cursor_erase da ripristinare pixel stantii */
    cursor_draw();            /* ri-salva pixel e ridisegna cursore */
}

/* ── IRQ12 ───────────────────────────────────────────────────────────────── */
void irq12_c_handler(void) {
    uint8_t data = inb(0x60);

    /* Sincronizzazione: byte 0 ha sempre bit3=1 */
    if (pkt_i == 0 && !(data & 0x08)) goto eoi;

    pkt[pkt_i++] = data;
    if (pkt_i < pkt_size) goto eoi;
    pkt_i = 0;

    uint8_t prev_buttons = buttons;
    buttons = pkt[0] & 0x07;

    int32_t dx = (pkt[0] & 0x40) ? 0 : (int32_t)(int8_t)pkt[1];
    int32_t dy = (pkt[0] & 0x80) ? 0 : -(int32_t)(int8_t)pkt[2];

    int32_t sw = (int32_t)fb_width(), sh = (int32_t)fb_height();
    int32_t nx = cx + dx, ny = cy + dy;
    if (nx < 0) nx = 0; if (ny < 0) ny = 0;
    if (nx >= sw) nx = sw-1; if (ny >= sh) ny = sh-1;

    /* Scroll wheel (IntelliMouse: byte3 bits [3:0] signed 4-bit) */
    if (pkt_size == 4 && pkt[3] & 0x0F) {
        int8_t z = (int8_t)(pkt[3] & 0x08 ? (pkt[3] & 0x0F) - 16
                                           :  pkt[3] & 0x0F);
        if (z) wm_scroll_event(z);
    }

    int full = wm_mouse_event(nx, ny, buttons, prev_buttons);
    if (full) old_cx = -1;

    /* Salva posizione cursore precedente per il calcolo del dirty rect */
    int32_t prev_cx = old_cx, prev_cy = old_cy;

    cursor_erase();
    cx = nx; cy = ny;
    cursor_draw();

    /* Calcola il rettangolo unione cursore (vecchia + nuova posizione) */
    uint32_t cur_ux, cur_uy, cur_uw, cur_uh;
    if (prev_cx < 0) {
        cur_ux = (uint32_t)cx; cur_uy = (uint32_t)cy;
        cur_uw = CW;           cur_uh = CH;
    } else {
        int32_t ux = cx < prev_cx ? cx : prev_cx;
        int32_t uy = cy < prev_cy ? cy : prev_cy;
        int32_t ur = (cx + CW > prev_cx + CW) ? cx + CW : prev_cx + CW;
        int32_t ub = (cy + CH > prev_cy + CH) ? cy + CH : prev_cy + CH;
        cur_ux = (uint32_t)ux; cur_uy = (uint32_t)uy;
        cur_uw = (uint32_t)(ur - ux); cur_uh = (uint32_t)(ub - uy);
    }

    if (full) {
        /* Full redraw: tutto il backbuf è aggiornato.
         * Accoda l'intera schermata come dirty; il loop idle farà UN flush. */
        fb_mark_dirty(0, 0, (uint32_t)fb_width(), (uint32_t)fb_height());
    } else {
        /* Solo il cursore è cambiato: copia subito in VRAM e marca dirty
         * così il loop idle chiama virtgpu_flush_pending() al prossimo hlt. */
        fb_flush_rect(cur_ux, cur_uy, cur_uw, cur_uh);
        fb_mark_dirty(cur_ux, cur_uy, cur_uw, cur_uh);
    }

eoi:
    outb(0xA0, 0x20);
    outb(0x20, 0x20);
}

/* ── mouse_init ──────────────────────────────────────────────────────────── */
void mouse_init(void) {
    /* 1. Enable auxiliary device */
    ps2_cmd(0xA8);

    /* 2. Abilita IRQ12 nel command byte */
    ps2_cmd(0x20);
    uint8_t cb = ps2_read();
    cb |=  0x02;   /* abilita IRQ ausiliario */
    cb &= ~0x20;   /* disabilita disabilitazione clock mouse */
    ps2_cmd(0x60); ps2_data(cb);

    /* 3. Reset */
    ps2_cmd(0xD4); ps2_data(0xFF);
    ps2_read();    /* ACK */
    ps2_read();    /* 0xAA self-test */
    ps2_read();    /* 0x00 device ID */

    /* 4. Detect IntelliMouse: sequenza magica rate 200→100→80 poi get ID */
    mouse_cmd(0xF3); mouse_param(200);
    mouse_cmd(0xF3); mouse_param(100);
    mouse_cmd(0xF3); mouse_param(80);
    /* Get device ID */
    ps2_cmd(0xD4); ps2_data(0xF2);
    ps2_read();                       /* ACK */
    uint8_t mouse_id = ps2_read();    /* 0x03 = IntelliMouse, 0x00 = standard */
    pkt_size = (mouse_id == 0x03 || mouse_id == 0x04) ? 4 : 3;

    /* 5. Set defaults e abilita streaming */
    mouse_cmd(0xF6);
    mouse_cmd(0xF4);

    /* 6. Unmask IRQ12 (PIC2 bit4) e IRQ2 cascade (PIC1 bit2) */
    outb(0xA1, inb(0xA1) & ~(uint8_t)0x10);
    outb(0x21, inb(0x21) & ~(uint8_t)0x04);

    cx = (int32_t)(fb_width()  / 2);
    cy = (int32_t)(fb_height() / 2);
    cursor_draw();
}

int32_t mouse_get_x(void)       { return cx; }
int32_t mouse_get_y(void)       { return cy; }
uint8_t mouse_get_buttons(void) { return buttons; }
int     mouse_intellimouse(void) { return pkt_size == 4; }

/* ── mouse_feed — injection da driver USB HID mouse ─────────────────────── */
void mouse_feed(int32_t dx, int32_t dy, uint8_t btns) {
    int32_t sw = (int32_t)fb_width(), sh = (int32_t)fb_height();
    int32_t nx = cx + dx, ny = cy + dy;
    if (nx < 0) nx = 0; if (ny < 0) ny = 0;
    if (nx >= sw) nx = sw - 1; if (ny >= sh) ny = sh - 1;

    uint8_t prev_buttons = buttons;
    buttons = btns & 0x07u;

    int full = wm_mouse_event(nx, ny, buttons, prev_buttons);
    if (full) old_cx = -1;

    int32_t prev_cx = old_cx, prev_cy = old_cy;
    cursor_erase();
    cx = nx; cy = ny;
    cursor_draw();

    uint32_t ux, uy, uw, uh;
    if (prev_cx < 0) {
        ux = (uint32_t)cx; uy = (uint32_t)cy; uw = CW; uh = CH;
    } else {
        int32_t rx = cx < prev_cx ? cx : prev_cx;
        int32_t ry = cy < prev_cy ? cy : prev_cy;
        int32_t re = (cx + CW > prev_cx + CW) ? cx + CW : prev_cx + CW;
        int32_t rb = (cy + CH > prev_cy + CH) ? cy + CH : prev_cy + CH;
        ux = (uint32_t)rx; uy = (uint32_t)ry;
        uw = (uint32_t)(re - rx); uh = (uint32_t)(rb - ry);
    }
    if (full)
        fb_mark_dirty(0, 0, (uint32_t)fb_width(), (uint32_t)fb_height());
    else {
        fb_flush_rect(ux, uy, uw, uh);
        fb_mark_dirty(ux, uy, uw, uh);
    }
}
