/* clip.c — the system clipboard (text).
 *
 * One clipboard for the whole desktop: the native Terminal copies into it
 * (⌘C) and pastes from it (⌘V); the Wayland bridge mirrors it to and from
 * Wayland selections, so text moves between Linux GUI apps and native ones.
 *
 * /dev/clipboard: reading returns the current text (a snapshot taken at
 * open); writing replaces it when the file is closed.  ioctl CLIP_GEN
 * returns a counter bumped on every change, so a mirror can tell whether
 * its copy is stale. */
#include <stdint.h>
#include "arm64.h"
#include "proc.h"

extern void *kmalloc(uint64_t);
extern void  kfree(void *);

#define CLIP_MAX (4u << 20)
#define CLIP_GEN 0x4301u
static char    *g_clip;
static uint32_t g_clip_len, g_clip_gen;

static inline uint64_t irqsave(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irqrest(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }

void clip_set(const char *data, uint32_t len) {
    if (len > CLIP_MAX) len = CLIP_MAX;
    char *n = len ? kmalloc(len) : 0;
    if (len && !n) return;
    for (uint32_t i = 0; i < len; i++) n[i] = data[i];
    uint64_t d = irqsave();
    char *old = g_clip;
    g_clip = n; g_clip_len = len; g_clip_gen++;
    irqrest(d);
    if (old) kfree(old);
    task_wake_events();
}
/* Copies the clipboard into a new kernel buffer (caller frees). */
char *clip_get(uint32_t *len) {
    uint64_t d = irqsave();
    uint32_t n = g_clip_len;
    char *c = kmalloc(n + 1);
    if (c) { for (uint32_t i = 0; i < n; i++) c[i] = g_clip[i]; c[n] = 0; }
    irqrest(d);
    *len = c ? n : 0;
    return c;
}
uint32_t clip_generation(void) { return g_clip_gen; }

/* ── /dev/clipboard ────────────────────────────────────────────────────── */
file_t *clip_open(int flags, long *err) {
    file_t *f = file_new(F_CLIP);
    if (!f) { *err = -12; return 0; }
    f->flags = flags; f->mode = 020666;
    if ((flags & 3) == 0 || ((flags & 3) == 2 && !(flags & 01000))) {   /* readers get a snapshot */
        uint32_t n; char *c = clip_get(&n);
        f->data = (uint8_t *)c; f->size = n; f->cap = n;
    }
    if (flags & 01000) f->dirty = 1;                     /* O_TRUNC: writing an empty clipboard */
    return f;
}
long clip_read(file_t *f, uint8_t *buf, long n) {
    if (f->off >= f->size) return 0;
    long k = 0;
    while (k < n && f->off < f->size) buf[k++] = f->data[f->off++];
    return k;
}
long clip_write(file_t *f, const uint8_t *buf, long n) {
    if ((f->flags & 3) == 0) return -9;
    if (!f->dirty) { f->size = 0; f->off = 0; }          /* first write replaces */
    uint64_t end = f->size + (uint64_t)n;
    if (end > CLIP_MAX) return -27;
    if (end > f->cap) {
        uint64_t nc = f->cap ? f->cap * 2 : 4096; while (nc < end) nc *= 2;
        uint8_t *nd = kmalloc(nc);
        if (!nd) return -12;
        for (uint64_t i = 0; i < f->size; i++) nd[i] = f->data[i];
        if (f->data) kfree(f->data);
        f->data = nd; f->cap = nc;
    }
    for (long i = 0; i < n; i++) f->data[f->size + (uint64_t)i] = buf[i];
    f->size = end; f->dirty = 1;
    return n;
}
void clip_release(file_t *f) {
    if (f->dirty) clip_set((const char *)f->data, (uint32_t)f->size);
    if (f->data) kfree(f->data);
    f->data = 0;
}
long clip_ioctl(file_t *f, unsigned long req, void *arg) {
    (void)f;
    if ((req & 0xFFFFFFFFu) == CLIP_GEN) { if (!arg) return -14; *(uint32_t *)arg = g_clip_gen; return 0; }
    return -25;
}
