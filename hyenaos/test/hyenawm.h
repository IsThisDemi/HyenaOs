/* hyenawm.h — libreria client per il display server di HyenaOS (/dev/wm).
 * Un'app apre una finestra, ne ottiene il buffer RGBA condiviso, ci disegna
 * (con gli helper qui sotto) e fa commit; riceve eventi mouse/tastiera.
 * Semantica Wayland-like.  Compilare l'app con hyenawm.c. */
#ifndef HYENAWM_H
#define HYENAWM_H
#include <stdint.h>

/* Evento seat (16 byte dal kernel). */
typedef struct { int type, code, x, y, value; } hwm_event;
#define HWM_MOTION 1   /* movimento puntatore: x,y locali            */
#define HWM_BUTTON 2   /* click: code=0 sx/1 dx, value=1 press/0 rel */
#define HWM_KEY    3   /* tasto: code=ascii/keycode, value=1 press   */
#define HWM_CLOSE  4   /* la finestra è stata chiusa dal WM          */
#define HWM_SCROLL 5   /* rotella: value=delta (+su/-giù), code=asse (0=vert) */
#define HWM_FOCUS  6   /* focus tastiera: value=1 acquisito, 0 perso  */
#define HWM_ENTER  8   /* il puntatore è entrato: x,y locali          */
#define HWM_LEAVE  9   /* il puntatore è uscito                       */
#define HWM_RAWKEY 10  /* raw key: code = set-1 scancode | 0x100 if extended (E0),
                          value = 1 press / 0 release (games, held keys)     */
/* riservato: 7=RESIZE (x,y=nuova dimensione) */

typedef struct {
    int       fd;
    uint32_t *buf;     /* pixel 0x00RRGGBB, w*h                       */
    int       w, h;
} hwm_win;

/* Apre una finestra w×h col titolo dato.  Ritorna 0, o -1 su errore. */
int  hwm_open(hwm_win *win, int w, int h, const char *title);
void hwm_present(hwm_win *win);                  /* commit: presenta il buffer  */
int  hwm_poll(hwm_win *win, hwm_event *ev);      /* 1 se c'è un evento, 0 altr. */
void hwm_close(hwm_win *win);

/* ── Disegno nel buffer della finestra ─────────────────────────────────── */
#define HWM_RGB(r,g,b) (((uint32_t)(r)<<16)|((uint32_t)(g)<<8)|(uint32_t)(b))
void hwm_clear (hwm_win *win, uint32_t color);
void hwm_pixel (hwm_win *win, int x, int y, uint32_t color);
void hwm_fill  (hwm_win *win, int x, int y, int w, int h, uint32_t color);
void hwm_frame (hwm_win *win, int x, int y, int w, int h, uint32_t color);
/* Rettangolo arrotondato pieno (angoli raggio r). */
void hwm_round (hwm_win *win, int x, int y, int w, int h, int r, uint32_t color);
/* Testo con font 8×8, scala intera (1,2,3…). */
void hwm_text  (hwm_win *win, int x, int y, const char *s, uint32_t color, int scale);
int  hwm_text_w(const char *s, int scale);       /* larghezza in px             */

#endif
