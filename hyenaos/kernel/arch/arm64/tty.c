/* tty.c — terminal devices with a POSIX line discipline.
 *
 * A tty connects a terminal window (input: keys routed by the window server;
 * output: the terminal emulator) to processes:
 *   • canonical mode (ICANON): line editing with echo, erase (DEL/^H), kill
 *     (^U), word erase (^W), EOF (^D); readers get whole lines;
 *   • raw mode: bytes are delivered as typed (used by busybox' line editor);
 *   • ISIG: ^C/^\ signal the foreground process group;
 *   • output post-processing: ONLCR (\n → \r\n).
 * The termios layout is the Linux/aarch64 one (struct termios, 36+ bytes). */
#include <stdint.h>
#include "arm64.h"
extern int  signal_pending(void);
extern void task_wait_event(uint64_t);
extern void task_wake_events(void);

extern void task_sleep_ticks(uint64_t);
extern void proc_signal_group(int pgid, int sig);

/* termios flags (Linux) */
#define ICRNL   0000400
#define IXON    0002000
#define OPOST   0000001
#define ONLCR   0000004
#define ISIG    0000001
#define ICANON  0000002
#define ECHO    0000010
#define ECHOE   0000020
#define ECHOK   0000040
#define ECHOCTL 0001000
#define ECHOKE  0004000
#define IEXTEN  0100000
#define VINTR 0
#define VQUIT 1
#define VERASE 2
#define VKILL 3
#define VEOF 4
#define VMIN 6
#define VWERASE 14

typedef struct {
    uint32_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t  c_line, c_cc[32];
    uint32_t c_ispeed, c_ospeed;
} termios_t;

#define IBUF 8192
typedef struct tty {
    termios_t t;
    char     ibuf[IBUF]; int ihead, itail;   /* bytes ready for readers */
    char     line[1024]; int llen;           /* canonical edit buffer   */
    int      eof_pending;
    int      fg_pgid;
    uint16_t rows, cols;
    void   (*out)(void *ctx, const char *s, int n);
    void    *ctx;
    int      refs;
    int      pts;                            /* /dev/pts/<pts>              */
    int      hangup;                         /* the terminal side went away */
    uint32_t gen;                            /* input events (epoll ET)     */
    void    *pty;                            /* pty.c state when this is a pty */
} tty_t;
void *tty_get_pty(tty_t *t) { return t ? t->pty : 0; }
void  tty_set_pty(tty_t *t, void *p) { if (t) t->pty = p; }

/* Every tty has a number: /dev/pts/N (terminal windows and pseudo-terminals). */
#define NTTY 64
static tty_t *g_ttys[NTTY];
tty_t *tty_lookup(int n) { return (n >= 0 && n < NTTY) ? g_ttys[n] : 0; }
int    tty_pts(tty_t *t) { return t ? t->pts : -1; }
static void sigwinch(tty_t *t) { if (t->fg_pgid > 0) proc_signal_group(t->fg_pgid, 28); }

extern void *kmalloc(uint64_t);

tty_t *tty_create(void (*out)(void *, const char *, int), void *ctx, int cols, int rows) {
    tty_t *t = kmalloc(sizeof(tty_t));
    if (!t) return 0;
    for (uint64_t i = 0; i < sizeof *t; i++) ((uint8_t *)t)[i] = 0;
    t->t.c_iflag = ICRNL | IXON;
    t->t.c_oflag = OPOST | ONLCR;
    t->t.c_cflag = 0x000000BF;                      /* B38400 | CS8 | CREAD */
    t->t.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | ECHOCTL | ECHOKE | IEXTEN;
    t->t.c_cc[VINTR] = 3; t->t.c_cc[VQUIT] = 28; t->t.c_cc[VERASE] = 127;
    t->t.c_cc[VKILL] = 21; t->t.c_cc[VEOF] = 4; t->t.c_cc[VMIN] = 1; t->t.c_cc[VWERASE] = 23;
    t->t.c_ispeed = t->t.c_ospeed = 38400;
    t->out = out; t->ctx = ctx; t->cols = (uint16_t)cols; t->rows = (uint16_t)rows;
    t->pts = -1;
    for (int i = 0; i < NTTY; i++) if (!g_ttys[i]) { g_ttys[i] = t; t->pts = i; break; }
    return t;
}
void tty_free(tty_t *t) {
    if (!t) return;
    if (t->pts >= 0 && t->pts < NTTY && g_ttys[t->pts] == t) g_ttys[t->pts] = 0;
    extern void kfree(void *);
    kfree(t);
}
void tty_set_size(tty_t *t, int cols, int rows) {
    if (!t || (t->cols == cols && t->rows == rows)) return;
    t->cols = (uint16_t)cols; t->rows = (uint16_t)rows;
    sigwinch(t);
}
/* The terminal (window or pty master) is gone: readers get EOF, writers EIO,
 * the foreground group gets SIGHUP (and SIGCONT), as with a modem hangup. */
void tty_hangup(tty_t *t) {
    if (!t || t->hangup) return;
    t->hangup = 1; t->out = 0;
    if (t->fg_pgid > 0) { proc_signal_group(t->fg_pgid, 1); proc_signal_group(t->fg_pgid, 18); }
    task_wake_events();
}
void tty_detach(tty_t *t) { tty_hangup(t); }

static void emit(tty_t *t, const char *s, int n) { if (t->out && n > 0) t->out(t->ctx, s, n); }
static void push(tty_t *t, char c) {
    int nh = (t->ihead + 1) % IBUF;
    if (nh != t->itail) { t->ibuf[t->ihead] = c; t->ihead = nh; }
    t->gen++;
}
uint32_t tty_gen(void *tt) { tty_t *t = tt; return t ? t->gen + (uint32_t)t->hangup + (uint32_t)t->eof_pending : 0; }

static void echo_char(tty_t *t, char c) {
    if (!(t->t.c_lflag & ECHO)) return;
    if ((uint8_t)c < 32 && c != '\n' && c != '\t' && (t->t.c_lflag & ECHOCTL)) {
        char b[2] = { '^', (char)(c + 64) }; emit(t, b, 2);
    } else if (c == '\n') emit(t, "\r\n", 2);
    else emit(t, &c, 1);
}

/* One byte from the keyboard (already translated to terminal input). */
static void input_byte(tty_t *t, char c);
/* One byte from the keyboard; readers waiting on the tty re-check after it. */
void tty_input_byte(tty_t *t, char c) {
    if (!t) return;
    input_byte(t, c);
    task_wake_events();
}
static void input_byte(tty_t *t, char c) {
    if ((t->t.c_iflag & ICRNL) && c == '\r') c = '\n';
    if (t->t.c_lflag & ISIG) {
        if ((uint8_t)c == t->t.c_cc[VINTR] || (uint8_t)c == t->t.c_cc[VQUIT]) {
            int sig = (uint8_t)c == t->t.c_cc[VINTR] ? 2 : 3;
            t->llen = 0;
            echo_char(t, c); if (t->t.c_lflag & ECHO) emit(t, "\r\n", 2);
            if (t->fg_pgid > 0) proc_signal_group(t->fg_pgid, sig);
            return;
        }
    }
    if (!(t->t.c_lflag & ICANON)) {                 /* raw */
        push(t, c);
        if (t->t.c_lflag & ECHO) echo_char(t, c);
        return;
    }
    if ((uint8_t)c == t->t.c_cc[VERASE] || c == '\b') {
        if (t->llen > 0) { t->llen--; if (t->t.c_lflag & ECHO) emit(t, "\b \b", 3); }
        return;
    }
    if ((uint8_t)c == t->t.c_cc[VKILL]) {
        while (t->llen > 0) { t->llen--; if (t->t.c_lflag & ECHO) emit(t, "\b \b", 3); }
        return;
    }
    if ((uint8_t)c == t->t.c_cc[VWERASE]) {
        while (t->llen > 0 && t->line[t->llen - 1] == ' ') { t->llen--; if (t->t.c_lflag & ECHO) emit(t, "\b \b", 3); }
        while (t->llen > 0 && t->line[t->llen - 1] != ' ') { t->llen--; if (t->t.c_lflag & ECHO) emit(t, "\b \b", 3); }
        return;
    }
    if ((uint8_t)c == t->t.c_cc[VEOF]) {
        for (int i = 0; i < t->llen; i++) push(t, t->line[i]);
        if (!t->llen) t->eof_pending = 1;
        t->llen = 0;
        return;
    }
    if (c == '\n') {
        echo_char(t, c);
        for (int i = 0; i < t->llen; i++) push(t, t->line[i]);
        push(t, '\n');
        t->llen = 0;
        return;
    }
    if (t->llen < (int)sizeof t->line - 1) { t->line[t->llen++] = c; echo_char(t, c); }
}

/* Window-server key codes → terminal input (xterm sequences). */
void tty_input_key(tty_t *t, int code) {
    const char *seq = 0;
    switch (code) {
    case 0x11: seq = "\x1b[A"; break;   /* up    */
    case 0x12: seq = "\x1b[B"; break;   /* down  */
    case 0x1D: seq = "\x1b[C"; break;   /* right */
    case 0x1C: seq = "\x1b[D"; break;   /* left  */
    case 0x01: seq = (t->t.c_lflag & ICANON) ? 0 : "\x1b[H"; break;   /* home (^A in canon) */
    case 0x05: seq = (t->t.c_lflag & ICANON) ? 0 : "\x1b[F"; break;   /* end  */
    case 0x7F: seq = "\x1b[3~"; break;  /* forward delete */
    case '\b': tty_input_byte(t, 127); return;
    case '\n': tty_input_byte(t, '\r'); return;
    }
    if (seq) { for (const char *p = seq; *p; p++) tty_input_byte(t, *p); return; }
    if (code == 0x01 || code == 0x05) { tty_input_byte(t, (char)code); return; }
    if (code < 0x80) tty_input_byte(t, (char)code);
}

static int canon_ready(tty_t *t) {
    for (int i = t->itail; i != t->ihead; i = (i + 1) % IBUF) if (t->ibuf[i] == '\n') return 1;
    return 0;
}
int tty_readable(tty_t *t) {
    if (t->eof_pending || t->hangup) return 1;
    if (t->t.c_lflag & ICANON) return canon_ready(t) || ((t->ihead + 1) % IBUF == t->itail);
    return t->ihead != t->itail;
}

/* Blocking read (nonblock: return -EAGAIN when empty). */
long tty_read(tty_t *t, uint8_t *buf, long n, int nonblock) {
    for (;;) {
        if (t->eof_pending && t->ihead == t->itail) { t->eof_pending = 0; return 0; }
        if (t->hangup && t->ihead == t->itail) return 0;     /* EOF after hangup */
        if (tty_readable(t)) break;
        if (nonblock) return -11;
        if (signal_pending()) return -4;                 /* -EINTR (e.g. SIGWINCH, SIGINT) */
        task_wait_event(10);
    }
    long k = 0;
    int canon = (t->t.c_lflag & ICANON) != 0;
    while (k < n && t->itail != t->ihead) {
        char c = t->ibuf[t->itail]; t->itail = (t->itail + 1) % IBUF;
        buf[k++] = (uint8_t)c;
        if (canon && c == '\n') break;
    }
    return k;
}

long tty_write(tty_t *t, const uint8_t *buf, long n) {
    if (t->hangup) return -5;                            /* -EIO */
    if (!(t->t.c_oflag & OPOST) || !(t->t.c_oflag & ONLCR)) { emit(t, (const char *)buf, (int)n); return n; }
    long start = 0;
    for (long i = 0; i < n; i++)
        if (buf[i] == '\n') {
            emit(t, (const char *)buf + start, (int)(i - start));
            emit(t, "\r\n", 2);
            start = i + 1;
        }
    emit(t, (const char *)buf + start, (int)(n - start));
    return n;
}

#define TCGETS     0x5401
#define TCSETS     0x5402
#define TCSETSW    0x5403
#define TCSETSF    0x5404
#define TIOCGPGRP  0x540F
#define TIOCSPGRP  0x5410
#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414
#define FIONREAD   0x541B
#define TIOCSCTTY  0x540E
#define TIOCNOTTY  0x5422
long tty_ioctl(tty_t *t, unsigned long req, void *arg) {
    switch (req) {
    case TCGETS: if (!arg) return -14; *(termios_t *)arg = t->t; return 0;
    case TCSETS: case TCSETSW: case TCSETSF:
        if (!arg) return -14;
        t->t = *(const termios_t *)arg;
        if (req == TCSETSF) { t->ihead = t->itail = 0; t->llen = 0; }
        return 0;
    case TIOCGWINSZ: { uint16_t *w = arg; if (!w) return -14; w[0] = t->rows; w[1] = t->cols; w[2] = 0; w[3] = 0; return 0; }
    case TIOCSWINSZ: { const uint16_t *w = arg; if (!w) return -14; tty_set_size(t, w[1], w[0]); return 0; }
    case TIOCGPGRP: if (!arg) return -14; *(int *)arg = t->fg_pgid; return 0;
    case TIOCSPGRP: if (!arg) return -14; t->fg_pgid = *(const int *)arg; return 0;
    case FIONREAD: { int c = 0; for (int i = t->itail; i != t->ihead; i = (i + 1) % IBUF) c++; if (arg) *(int *)arg = c; return 0; }
    case TIOCSCTTY: case TIOCNOTTY: return 0;
    }
    return -25;                                      /* -ENOTTY */
}
void tty_set_fg(tty_t *t, int pgid) { if (t) t->fg_pgid = pgid; }
