/* xhci.c — USB through an xHCI host controller (every USB controller of the
 * last decade): keyboards, mice, tablets and USB sticks.
 *
 * The controller is driven the way the xHCI specification lays it out (rev.
 * 1.2, §4.2 initialisation, §4.3 device slots) and as U-Boot's and the OSDev
 * wiki's drivers do it: a command ring, one event ring, a transfer ring per
 * endpoint.  Interrupts would need MSI through the GIC's ITS, so the event
 * ring is polled instead: 100 times a second from the timer for keyboards and
 * mice, continuously while a command or a disk transfer waits.
 *
 * Devices on the root ports are enumerated at start-up and when plugged in
 * later (hubs are not supported yet):
 *   - HID keyboards in the boot protocol (8-byte reports) → key events,
 *   - HID mice and tablets in the report protocol (the report descriptor is
 *     parsed for buttons, X, Y and the wheel) → pointer events,
 *   - mass storage, bulk-only SCSI (USB sticks, card readers) → disks "sda"…. */
#include <stdint.h>
#include "arm64.h"
#include "pci.h"
#include "blkdev.h"

extern void *pmm_alloc_frames(uint32_t n);
extern void input_dispatch(uint16_t type, uint16_t code, int32_t value);
static void up(const char *s) { while (*s) { if (*s == '\n') klog_putc('\r'); klog_putc((uint8_t)*s++); } }
static void ud(uint64_t v) { char t[24]; int k = 0; do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v); while (k) klog_putc((uint32_t)t[--k]); }
static void uh(uint64_t v) { for (int i = 12; i >= 0; i -= 4) { int d = (int)((v >> i) & 15); klog_putc((uint32_t)(d < 10 ? '0' + d : 'a' + d - 10)); } }
static void zero(void *p, uint64_t n) { uint8_t *b = p; while (n--) *b++ = 0; }
static void copy(void *d, const void *s, uint64_t n) { uint8_t *a = d; const uint8_t *b = s; while (n--) *a++ = *b++; }
static inline void mb(void) { __asm__ volatile("dsb sy" ::: "memory"); }

/* ── TRBs and rings ───────────────────────────────────────────────────────── */
typedef struct { uint64_t param; uint32_t status, control; } trb_t;
enum { TRB_NORMAL = 1, TRB_SETUP = 2, TRB_DATA = 3, TRB_STATUS = 4, TRB_LINK = 6,
       TRB_ENABLE_SLOT = 9, TRB_DISABLE_SLOT = 10, TRB_ADDRESS = 11, TRB_CONFIG_EP = 12, TRB_EVAL_CTX = 13,
       TRB_EV_TRANSFER = 32, TRB_EV_COMMAND = 33, TRB_EV_PORT = 34 };
#define RING_TRBS 256                            /* one page; the last TRB links back */
typedef struct { trb_t *trb; uint32_t idx, cycle; } ring_t;

static int ring_init(ring_t *r) {
    r->trb = pmm_alloc_frames(1);
    if (!r->trb) return 0;
    zero(r->trb, 4096);
    r->idx = 0; r->cycle = 1;
    r->trb[RING_TRBS - 1].param = V2P(r->trb);
    r->trb[RING_TRBS - 1].control = (TRB_LINK << 10) | 2;   /* toggle cycle */
    return 1;
}
/* Puts one TRB on a producer ring; returns its physical address. */
static uint64_t ring_put(ring_t *r, uint64_t param, uint32_t status, uint32_t control) {
    trb_t *t = &r->trb[r->idx];
    uint64_t pa = V2P(t);
    t->param = param; t->status = status;
    mb();
    t->control = (control & ~1u) | r->cycle;
    if (++r->idx == RING_TRBS - 1) {             /* hand the link TRB over, flip the cycle */
        trb_t *l = &r->trb[RING_TRBS - 1];
        l->control = (l->control & ~1u) | r->cycle;
        r->idx = 0; r->cycle ^= 1;
    }
    return pa;
}

/* ── The controller ──────────────────────────────────────────────────────── */
#define MAX_SLOTS 16
#define MAX_EP    4

typedef struct usbdev usbdev_t;
typedef struct {
    ring_t ring;
    int dci;                                     /* device context index: 2·endpoint + IN */
    uint16_t mps;
    volatile int done; volatile uint32_t cc, residue;   /* last completion (synchronous transfers) */
} ep_t;

enum { DEV_NONE, DEV_KBD, DEV_PTR, DEV_MSC };
typedef struct {                                 /* where a pointer's fields are in its reports */
    int report_id;                               /* 0: reports carry no ID */
    int btn_off, btn_n;                          /* bit offset, number of buttons */
    int x_off, x_size, y_off, y_size, w_off, w_size;
    int abs; int32_t x_max, y_max;
} hidmap_t;

struct usbdev {
    int slot, port, speed, kind;
    void *out_ctx, *in_ctx;
    ep_t ep0, ep_in, ep_out;                     /* control; interrupt/bulk IN; bulk OUT */
    uint8_t *buf;                                /* one page: descriptors, reports, CBW/CSW */
    uint8_t prev[8];                             /* last keyboard report */
    int prev_btn;
    hidmap_t map;
    uint32_t tag, lba_count, iface;
};

static struct {
    volatile uint8_t *cap, *op, *rt, *db;
    uint32_t ctxsz, nports, nslots;
    uint64_t *dcbaa;
    ring_t cmd;
    trb_t *evt; uint32_t evt_idx, evt_cycle;
    volatile int cmd_done; volatile uint32_t cmd_cc, cmd_slot;
    usbdev_t *dev[MAX_SLOTS + 1];
    volatile uint32_t port_changed;              /* bit n: root port n+1 changed */
    int ready;
} X;

#define OP32(off)        mmio_r32(X.op + (off))
#define OPW32(off, v)    mmio_w32(X.op + (off), (v))
#define PORTSC(p)        (0x400 + 0x10 * ((p) - 1))
#define IR0(off)         (X.rt + 0x20 + (off))

static void doorbell(int slot, int target) { mmio_w32(X.db + 4 * slot, (uint32_t)target); }
static void *ctx(void *base, int i) { return (uint8_t *)base + (uint64_t)i * X.ctxsz; }

/* ── Events ───────────────────────────────────────────────────────────────── */
static void hid_report(usbdev_t *d, const uint8_t *r, uint32_t len);
#define HID_INFLIGHT 8                           /* reports queued at once: none lost between polls */

static void handle_event(trb_t *e) {
    uint32_t type = (e->control >> 10) & 63, cc = e->status >> 24;
    if (type == TRB_EV_COMMAND) {
        X.cmd_cc = cc; X.cmd_slot = e->control >> 24; mb(); X.cmd_done = 1;
    } else if (type == TRB_EV_PORT) {
        uint32_t port = (uint32_t)(e->param >> 24) & 0xff;
        if (port >= 1 && port <= 32) X.port_changed |= 1u << (port - 1);
    } else if (type == TRB_EV_TRANSFER) {
        uint32_t slot = e->control >> 24, dci = (e->control >> 16) & 31;
        usbdev_t *d = slot <= MAX_SLOTS ? X.dev[slot] : 0;
        if (!d) return;
        ep_t *ep = dci == 1 ? &d->ep0 : dci == (uint32_t)d->ep_in.dci ? &d->ep_in : dci == (uint32_t)d->ep_out.dci ? &d->ep_out : 0;
        if (!ep) return;
        if ((d->kind == DEV_KBD || d->kind == DEV_PTR) && ep == &d->ep_in) {
            uint64_t off = e->param - V2P(ep->ring.trb);  /* the TRB that completed → its buffer */
            if (off >= 4096) return;
            uint64_t bpa = ep->ring.trb[off / 16].param;
            if (cc == 1 || cc == 13) hid_report(d, (const uint8_t *)P2V(bpa), ep->mps - (e->status & 0xffffff));
            ring_put(&ep->ring, bpa, ep->mps, (TRB_NORMAL << 10) | (1 << 5) | (1 << 2));   /* again: IOC, ISP */
            doorbell(d->slot, ep->dci);
            return;
        }
        ep->cc = cc; ep->residue = e->status & 0xffffff; mb(); ep->done = 1;
    }
}

/* Consumes every pending event. */
static void events(void) {
    if (!X.evt) return;
    int any = 0;
    for (;;) {
        trb_t *e = &X.evt[X.evt_idx];
        if ((e->control & 1) != X.evt_cycle) break;
        mb();
        handle_event(e);
        any = 1;
        if (++X.evt_idx == RING_TRBS) { X.evt_idx = 0; X.evt_cycle ^= 1; }
    }
    if (any) mmio_w64(IR0(0x18), V2P(&X.evt[X.evt_idx]) | 8);   /* ERDP, clear "handler busy" */
}

static uint64_t now_us(void) {
    uint64_t c, f; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c)); __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return c / (f / 1000000);
}
static void delay_ms(uint32_t ms) { uint64_t t = now_us() + (uint64_t)ms * 1000; while (now_us() < t) {} }

static int wait_flag(volatile int *flag, uint32_t ms) {
    uint64_t t = now_us() + (uint64_t)ms * 1000;
    while (!*flag) { events(); if (now_us() > t) return 0; }
    return 1;
}

/* Runs one command; returns its completion code (1 = success), 0 on timeout. */
static uint32_t command(uint64_t param, uint32_t status, uint32_t control) {
    X.cmd_done = 0;
    ring_put(&X.cmd, param, status, control);
    doorbell(0, 0);
    if (!wait_flag(&X.cmd_done, 1000)) { up("xhci: command timed out\n"); return 0; }
    return X.cmd_cc;
}

/* ── Transfers ────────────────────────────────────────────────────────────── */
/* A control transfer on endpoint 0; data (≤ 2 KB) goes through d->buf. */
static int control(usbdev_t *d, uint8_t rtype, uint8_t req, uint16_t value, uint16_t index, uint16_t len) {
    uint64_t setup = rtype | (uint64_t)req << 8 | (uint64_t)value << 16 | (uint64_t)index << 32 | (uint64_t)len << 48;
    int in = rtype & 0x80;
    uint32_t trt = len ? (in ? 3 : 2) : 0;
    d->ep0.done = 0;
    ring_put(&d->ep0.ring, setup, 8, (TRB_SETUP << 10) | (1 << 6) | (trt << 16));   /* immediate data */
    if (len) ring_put(&d->ep0.ring, V2P(d->buf), len, (TRB_DATA << 10) | (in ? 1u << 16 : 0));
    ring_put(&d->ep0.ring, 0, 0, (TRB_STATUS << 10) | (1 << 5) | (len && in ? 0 : 1u << 16));   /* IOC */
    doorbell(d->slot, 1);
    if (!wait_flag(&d->ep0.done, 2000)) return -1;
    return d->ep0.cc == 1 || d->ep0.cc == 13 ? 0 : -(int)d->ep0.cc;
}

/* A bulk transfer: the buffer split where it crosses 64 KB (xHCI's rule for one TRB). */
static int bulk(usbdev_t *d, ep_t *ep, void *buf, uint32_t len) {
    uint64_t pa = V2P(buf);
    ep->done = 0;
    if (!len) return 0;
    while (len) {
        uint32_t k = (uint32_t)(0x10000 - (pa & 0xffff));
        if (k > len) k = len;
        len -= k;
        ring_put(&ep->ring, pa, k, (TRB_NORMAL << 10) | (len ? 1u << 4 : (1u << 5)));   /* chain, or IOC on the last */
        pa += k;
    }
    doorbell(d->slot, ep->dci);
    if (!wait_flag(&ep->done, 5000)) return -1;
    return ep->cc == 1 || ep->cc == 13 ? 0 : -(int)ep->cc;
}

/* ── HID ──────────────────────────────────────────────────────────────────── */
/* HID keyboard usage → Linux key code (Linux's hid_keyboard[] table, the part a keyboard sends). */
static const uint8_t hid_keys[0x68] = {
      0,  0,  0,  0, 30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38,
     50, 49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,  2,  3,
      4,  5,  6,  7,  8,  9, 10, 11, 28,  1, 14, 15, 57, 12, 13, 26,
     27, 43, 43, 39, 40, 41, 51, 52, 53, 58, 59, 60, 61, 62, 63, 64,
     65, 66, 67, 68, 87, 88, 99, 70,119,110,102,104,111,107,109,106,
    105,108,103, 69, 98, 55, 74, 78, 96, 79, 80, 81, 75, 76, 77, 71,
     72, 73, 82, 83, 86,127,116,117 };
static const uint8_t hid_mods[8] = { 29, 42, 56, 125, 97, 54, 100, 126 };

static uint32_t bits(const uint8_t *r, uint32_t len, int off, int size) {
    uint32_t v = 0;
    for (int i = 0; i < size; i++) {
        int b = off + i;
        if ((uint32_t)(b >> 3) < len && (r[b >> 3] >> (b & 7)) & 1) v |= 1u << i;
    }
    return v;
}
static int32_t sbits(const uint8_t *r, uint32_t len, int off, int size) {
    uint32_t v = bits(r, len, off, size);
    if (size < 32 && (v >> (size - 1)) & 1) v |= ~0u << size;
    return (int32_t)v;
}

static void hid_report(usbdev_t *d, const uint8_t *r, uint32_t len) {
    if (d->kind == DEV_KBD) {
        if (len < 8) return;
        if (r[2] == 1) return;                   /* "phantom": too many keys held */
        for (int i = 0; i < 8; i++) {            /* modifiers */
            int was = (d->prev[0] >> i) & 1, is = (r[0] >> i) & 1;
            if (was != is) input_dispatch(1, hid_mods[i], is);
        }
        for (int i = 2; i < 8; i++) {            /* released: in the old report, not the new */
            uint8_t k = d->prev[i]; int still = 0;
            if (k < 4) continue;
            for (int j = 2; j < 8; j++) if (r[j] == k) still = 1;
            if (!still && k < sizeof hid_keys && hid_keys[k]) input_dispatch(1, hid_keys[k], 0);
        }
        for (int i = 2; i < 8; i++) {            /* pressed */
            uint8_t k = r[i]; int was = 0;
            if (k < 4) continue;
            for (int j = 2; j < 8; j++) if (d->prev[j] == k) was = 1;
            if (!was && k < sizeof hid_keys && hid_keys[k]) input_dispatch(1, hid_keys[k], 1);
        }
        copy(d->prev, r, 8);
        input_dispatch(0, 0, 0);
        return;
    }
    hidmap_t *m = &d->map;
    if (m->report_id) { if (!len || r[0] != m->report_id) return; }
    int btn = (int)bits(r, len, m->btn_off, m->btn_n > 3 ? 3 : m->btn_n);
    static const uint16_t codes[3] = { 0x110, 0x111, 0x112 };   /* BTN_LEFT, RIGHT, MIDDLE */
    for (int i = 0; i < 3 && i < m->btn_n; i++)
        if (((btn ^ d->prev_btn) >> i) & 1) input_dispatch(1, codes[i], (btn >> i) & 1);
    d->prev_btn = btn;
    if (m->abs) {
        int32_t x = (int32_t)bits(r, len, m->x_off, m->x_size), y = (int32_t)bits(r, len, m->y_off, m->y_size);
        input_dispatch(3, 0, (int32_t)((int64_t)x * 32767 / (m->x_max ? m->x_max : 32767)));
        input_dispatch(3, 1, (int32_t)((int64_t)y * 32767 / (m->y_max ? m->y_max : 32767)));
    } else {
        int32_t dx = sbits(r, len, m->x_off, m->x_size), dy = sbits(r, len, m->y_off, m->y_size);
        if (dx) input_dispatch(2, 0, dx);
        if (dy) input_dispatch(2, 1, dy);
    }
    if (m->w_size) { int32_t w = sbits(r, len, m->w_off, m->w_size); if (w) input_dispatch(2, 8, w); }
    input_dispatch(0, 0, 0);
}

/* A pointer's report descriptor (HID 1.11 §6.2.2): just enough of it to find
 * the buttons, X, Y and the wheel of the first report that has X. */
static int hid_parse(hidmap_t *m, const uint8_t *p, int n) {
    uint32_t page = 0, rsize = 0, rcount = 0, usages[16], nus = 0, umin = 0, umax = 0;
    int32_t lmax = 0; int rid = 0, off = 0, found_rid = -1;
    zero(m, sizeof *m);
    for (int i = 0; i < n;) {
        uint8_t h = p[i++];
        if (h == 0xfe) { if (i < n) i += 2 + p[i]; continue; }    /* long item */
        int sz = (h & 3) == 3 ? 4 : (h & 3);
        uint32_t v = 0;
        for (int k = 0; k < sz && i + k < n; k++) v |= (uint32_t)p[i + k] << (8 * k);
        int32_t sv = sz == 1 ? (int8_t)v : sz == 2 ? (int16_t)v : (int32_t)v;
        i += sz;
        switch (h & 0xfc) {
        case 0x04: page = v; break;                               /* usage page */
        case 0x24: lmax = sv; if (sz == 2 && sv < 0) lmax = (int32_t)(v & 0xffff); break;   /* logical maximum */
        case 0x74: rsize = v; break;
        case 0x94: rcount = v; break;
        case 0x84: if (found_rid >= 0 && (int)v != rid) goto done; rid = (int)v; off = 8; break;   /* report ID */
        case 0x08: if (nus < 16) usages[nus++] = sz == 4 ? v : (page << 16 | v); break;
        case 0x18: umin = sz == 4 ? v : (page << 16 | v); break;
        case 0x28: umax = sz == 4 ? v : (page << 16 | v); break;
        case 0x80: {                                              /* input */
            int constant = v & 1, rel = (v >> 2) & 1;
            for (uint32_t k = 0; k < rcount; k++) {
                uint32_t u = k < nus ? usages[k] : nus ? usages[nus - 1] : umin ? umin + k : 0;
                if (umin && !nus && umin + k > umax) u = 0;
                int at = off + (int)(k * rsize);
                if (constant) continue;
                if ((u >> 16) == 9 && (u & 0xffff) == 1) { m->btn_off = at; m->btn_n = (int)rcount; found_rid = rid; }
                if (u == 0x10030) { m->x_off = at; m->x_size = (int)rsize; m->abs = !rel; m->x_max = lmax; found_rid = rid; }
                if (u == 0x10031) { m->y_off = at; m->y_size = (int)rsize; m->y_max = lmax; }
                if (u == 0x10038) { m->w_off = at; m->w_size = (int)rsize; }
            }
            off += (int)(rcount * rsize);
            nus = 0; umin = umax = 0;
            break;
        }
        case 0x90: case 0xb0: nus = 0; umin = umax = 0; off += 0; break;   /* output, feature: not in input reports */
        case 0xa0: case 0xc0: nus = 0; break;                     /* collections */
        }
    }
done:
    m->report_id = found_rid > 0 ? found_rid : 0;
    return m->x_size > 0;
}

/* ── Mass storage: bulk-only transport, SCSI commands ─────────────────────── */
static int scsi(usbdev_t *d, const uint8_t *cdb, int cdblen, void *data, uint32_t len, int in) {
    uint8_t *cbw = d->buf + 3072, *csw = d->buf + 3584;
    zero(cbw, 31);
    *(uint32_t *)cbw = 0x43425355u;                  /* "USBC" */
    *(uint32_t *)(cbw + 4) = ++d->tag;
    *(uint32_t *)(cbw + 8) = len;
    cbw[12] = in ? 0x80 : 0; cbw[13] = 0; cbw[14] = (uint8_t)cdblen;
    copy(cbw + 15, cdb, (uint64_t)cdblen);
    if (bulk(d, &d->ep_out, cbw, 31)) return -1;
    if (len && bulk(d, in ? &d->ep_in : &d->ep_out, data, len)) {
        if (d->ep_in.cc != 6 && d->ep_out.cc != 6) return -1;
        /* a stall: clear it and still read the status */
        ep_t *e = in ? &d->ep_in : &d->ep_out;
        control(d, 0x02, 1, 0, (uint16_t)((e->dci / 2) | (in ? 0x80 : 0)), 0);   /* CLEAR_FEATURE(ENDPOINT_HALT) */
    }
    if (bulk(d, &d->ep_in, csw, 13)) return -1;
    if (*(uint32_t *)csw != 0x53425355u) return -1;  /* "USBS" */
    return csw[12];                                  /* 0 = passed */
}

static int msc_rw(void *ctx, int write, uint64_t sector, uint32_t count, void *buf) {
    usbdev_t *d = ctx;
    uint8_t *p = buf;
    uint64_t daif; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(daif) :: "memory");
    int rc = 0;
    while (count && !rc) {
        uint32_t k = count > 128 ? 128 : count;      /* 64 KB a command */
        uint8_t cdb[10] = { write ? 0x2a : 0x28, 0, (uint8_t)(sector >> 24), (uint8_t)(sector >> 16), (uint8_t)(sector >> 8),
                            (uint8_t)sector, 0, (uint8_t)(k >> 8), (uint8_t)k, 0 };
        if (scsi(d, cdb, 10, p, k * 512, !write)) rc = -1;
        sector += k; count -= k; p += (uint64_t)k * 512;
    }
    __asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
    return rc;
}

static int g_nsd;
static void msc_start(usbdev_t *d) {
    uint8_t *r = d->buf + 1024;
    static const uint8_t inquiry[6] = { 0x12, 0, 0, 0, 36, 0 }, tur[6] = { 0 }, cap[10] = { 0x25 };
    if (scsi(d, inquiry, 6, r, 36, 1)) { up("usb-storage: no answer\n"); return; }
    char model[25]; copy(model, r + 8, 24); model[24] = 0;
    for (int i = 23; i >= 0 && model[i] == ' '; i--) model[i] = 0;
    for (int t = 0; t < 20 && scsi(d, tur, 6, 0, 0, 0); t++) delay_ms(50);   /* media ready */
    if (scsi(d, cap, 10, r, 8, 1)) { up("usb-storage: no capacity\n"); return; }
    uint32_t last = (uint32_t)r[0] << 24 | r[1] << 16 | r[2] << 8 | r[3];
    uint32_t bsz = (uint32_t)r[4] << 24 | r[5] << 16 | r[6] << 8 | r[7];
    if (bsz != 512) { up("usb-storage: blocks are not 512 bytes (not supported yet)\n"); return; }
    char name[8] = "sda"; name[2] = (char)('a' + g_nsd++);
    blkdev_register(name, msc_rw, d, (uint64_t)last + 1, 8);
    up("usb-storage: "); up(name); up(" \""); up(model); up("\", "); ud(((uint64_t)last + 1) / 2048); up(" MB\n");
}

/* ── Enumeration ──────────────────────────────────────────────────────────── */
static int ep_add(usbdev_t *d, ep_t *ep, const uint8_t *desc, int type) {
    uint8_t addr = desc[2];
    ep->dci = (addr & 15) * 2 + ((addr & 0x80) ? 1 : 0);
    ep->mps = (uint16_t)((desc[4] | desc[5] << 8) & 0x7ff);
    if (!ring_init(&ep->ring)) return 0;
    uint32_t *c = ctx(d->in_ctx, ep->dci + 1);
    uint32_t interval = 0;
    if (type == 7) {                                 /* interrupt: bInterval → 125 µs exponent */
        uint32_t b = desc[6] ? desc[6] : 1;
        if (d->speed >= 3) interval = b - 1;         /* high/super speed: already an exponent */
        else { uint32_t f = b * 8; interval = 3; while ((1u << (interval + 1)) <= f && interval < 10) interval++; }
    }
    c[0] = interval << 16;
    c[1] = (3u << 1) | ((uint32_t)type << 3) | ((uint32_t)ep->mps << 16);   /* CErr 3, type, max packet */
    *(uint64_t *)&c[2] = V2P(ep->ring.trb) | 1;
    c[4] = (type == 7 ? 8u : 1024u) | (type == 7 ? (uint32_t)ep->mps << 16 : 0);   /* average TRB length, max ESIT payload */
    uint32_t *icc = d->in_ctx;
    icc[1] |= 1u << ep->dci;
    uint32_t *slot = ctx(d->in_ctx, 1);
    if ((uint32_t)ep->dci > (slot[0] >> 27)) slot[0] = (slot[0] & ~(31u << 27)) | ((uint32_t)ep->dci << 27);
    return 1;
}

static void attach(int port) {
    uint32_t sc = OP32(PORTSC(port));
    if (!(sc & 1)) return;
    if (!(sc & 2)) {                                 /* USB 2 port: reset it to enable it */
        OPW32(PORTSC(port), (sc & 0x0e00c3e0u) | (1u << 4));
        uint64_t t = now_us() + 500000;
        while (!(OP32(PORTSC(port)) & (1u << 21)) && now_us() < t) {}
        sc = OP32(PORTSC(port));
        OPW32(PORTSC(port), (sc & 0x0e00c3e0u) | (1u << 21));   /* clear "reset changed" */
        delay_ms(20);
        sc = OP32(PORTSC(port));
        if (!(sc & 2)) { up("xhci: port did not enable\n"); return; }
    }
    int speed = (int)((sc >> 10) & 15);
    if (command(0, 0, TRB_ENABLE_SLOT << 10) != 1) { up("xhci: no free device slot\n"); return; }
    int slot = (int)X.cmd_slot;
    if (slot < 1 || slot > MAX_SLOTS) return;
    usbdev_t *d = pmm_alloc_frames(1);
    if (!d) return;
    zero(d, 4096);
    d->slot = slot; d->port = port; d->speed = speed;
    d->out_ctx = pmm_alloc_frames(1); d->in_ctx = pmm_alloc_frames(2); d->buf = pmm_alloc_frames(1);
    if (!d->out_ctx || !d->in_ctx || !d->buf || !ring_init(&d->ep0.ring)) return;
    zero(d->out_ctx, 4096); zero(d->in_ctx, 8192);
    d->ep0.dci = 1;
    X.dcbaa[slot] = V2P(d->out_ctx);
    X.dev[slot] = d;

    /* Address Device: slot context + endpoint 0 */
    uint16_t mps0 = speed >= 4 ? 512 : speed == 3 ? 64 : 8;
    uint32_t *icc = d->in_ctx, *sl = ctx(d->in_ctx, 1), *e0 = ctx(d->in_ctx, 2);
    icc[1] = 3;                                      /* add: slot, endpoint 0 */
    sl[0] = (1u << 27) | ((uint32_t)speed << 20);
    sl[1] = (uint32_t)port << 16;
    e0[1] = (3u << 1) | (4u << 3) | ((uint32_t)mps0 << 16);   /* control endpoint */
    *(uint64_t *)&e0[2] = V2P(d->ep0.ring.trb) | 1;
    e0[4] = 8;
    mb();
    uint32_t cc = command(V2P(d->in_ctx), 0, (TRB_ADDRESS << 10) | ((uint32_t)slot << 24));
    if (cc != 1) { up("xhci: address device failed, code "); ud(cc); up("\n"); X.dev[slot] = 0; return; }
    delay_ms(10);

    if (control(d, 0x80, 6, 0x0100, 0, 8)) { up("xhci: no device descriptor\n"); return; }
    uint16_t real = speed >= 4 ? (uint16_t)(1u << d->buf[7]) : d->buf[7];
    if (real && real != mps0) {                      /* full speed: the real endpoint 0 packet size */
        zero(d->in_ctx, 8192);
        icc[1] = 2;
        e0[1] = (3u << 1) | (4u << 3) | ((uint32_t)real << 16);
        mb();
        command(V2P(d->in_ctx), 0, (TRB_EVAL_CTX << 10) | ((uint32_t)slot << 24));
    }
    if (control(d, 0x80, 6, 0x0100, 0, 18)) return;
    uint16_t vid = (uint16_t)(d->buf[8] | d->buf[9] << 8), pid = (uint16_t)(d->buf[10] | d->buf[11] << 8);
    if (control(d, 0x80, 6, 0x0200, 0, 9)) return;
    uint16_t total = (uint16_t)(d->buf[2] | d->buf[3] << 8);
    if (total > 1024) total = 1024;
    if (control(d, 0x80, 6, 0x0200, 0, total)) return;
    uint8_t cfgval = d->buf[5];
    static uint8_t cfg[1024]; copy(cfg, d->buf, total);

    /* the first interface we can drive */
    zero(d->in_ctx, 8192);
    copy(ctx(d->in_ctx, 1), d->out_ctx, X.ctxsz);    /* the slot context as the controller has it */
    sl[0] &= ~(31u << 27); sl[0] |= 1u << 27;
    icc[1] = 1;
    int kind = DEV_NONE, iface = -1, cur_if = -1, cur_cls = 0, cur_sub = 0, cur_proto = 0;
    for (int i = 0; i + 1 < total && cfg[i];) {
        const uint8_t *ds = cfg + i;
        if (ds[1] == 4) {                            /* interface */
            cur_if = ds[2]; cur_cls = ds[5]; cur_sub = ds[6]; cur_proto = ds[7];
            if (kind == DEV_NONE && ds[3] == 0) {
                if (cur_cls == 3 && cur_sub == 1 && cur_proto == 1) { kind = DEV_KBD; iface = cur_if; }
                else if (cur_cls == 3 && cur_proto != 1) { kind = DEV_PTR; iface = cur_if; }
                else if (cur_cls == 8 && cur_sub == 6 && cur_proto == 0x50) { kind = DEV_MSC; iface = cur_if; }
            }
        } else if (ds[1] == 5 && cur_if == iface && kind != DEV_NONE) {   /* endpoint of our interface */
            int type = ds[3] & 3, in = ds[2] & 0x80;
            if (kind != DEV_MSC && type == 3 && in && !d->ep_in.dci) ep_add(d, &d->ep_in, ds, 7);
            if (kind == DEV_MSC && type == 2 && in && !d->ep_in.dci) ep_add(d, &d->ep_in, ds, 6);
            if (kind == DEV_MSC && type == 2 && !in && !d->ep_out.dci) ep_add(d, &d->ep_out, ds, 2);
        }
        i += ds[0];
    }
    up("usb: port "); ud((uint64_t)port); up(" device "); uh(vid); klog_putc(':'); uh(pid);
    up(kind == DEV_KBD ? " keyboard\n" : kind == DEV_PTR ? " pointer\n" : kind == DEV_MSC ? " storage\n" : " (no driver)\n");
    if (kind == DEV_NONE || !d->ep_in.dci || (kind == DEV_MSC && !d->ep_out.dci)) return;
    mb();
    cc = command(V2P(d->in_ctx), 0, (TRB_CONFIG_EP << 10) | ((uint32_t)slot << 24));
    if (cc != 1) { up("xhci: configure endpoint failed, code "); ud(cc); up("\n"); return; }
    if (control(d, 0x00, 9, cfgval, 0, 0)) { up("usb: set configuration failed\n"); return; }
    d->iface = (uint32_t)iface;

    if (kind == DEV_MSC) { d->kind = kind; msc_start(d); return; }
    if (kind == DEV_KBD) control(d, 0x21, 0x0b, 0, (uint16_t)iface, 0);   /* SET_PROTOCOL: boot */
    control(d, 0x21, 0x0a, 0, (uint16_t)iface, 0);                       /* SET_IDLE: only on change */
    if (kind == DEV_PTR) {
        uint16_t rlen = 0;
        for (int i = 0; i + 1 < total && cfg[i]; i += cfg[i])
            if (cfg[i + 1] == 0x21 && cfg[i] >= 9) { rlen = (uint16_t)(cfg[i + 7] | cfg[i + 8] << 8); break; }
        if (!rlen || rlen > 1024) rlen = 1024;
        if (control(d, 0x81, 6, 0x2200, (uint16_t)iface, rlen) || !hid_parse(&d->map, d->buf, rlen)) {
            up("usb: pointer report not understood\n"); return;
        }
    }
    if (d->ep_in.mps > 256) d->ep_in.mps = 256;     /* report buffers: 8 × 256 B from offset 2048 */
    d->kind = kind;
    mb();
    for (int i = 0; i < HID_INFLIGHT; i++)
        ring_put(&d->ep_in.ring, V2P(d->buf + 2048 + 256 * i), d->ep_in.mps, (TRB_NORMAL << 10) | (1 << 5) | (1 << 2));
    doorbell(d->slot, d->ep_in.dci);
}

static void detach(int port) {
    for (int s = 1; s <= MAX_SLOTS; s++) {
        usbdev_t *d = X.dev[s];
        if (!d || d->port != port) continue;
        if (d->kind == DEV_MSC) continue;            /* a registered disk stays (reads fail) */
        X.dev[s] = 0;
        command(0, 0, (TRB_DISABLE_SLOT << 10) | ((uint32_t)s << 24));
        X.dcbaa[s] = 0;
        up("usb: port "); ud((uint64_t)port); up(" unplugged\n");
    }
}

static void ports(void) {
    uint32_t ch = X.port_changed;
    X.port_changed = 0;
    for (uint32_t p = 1; p <= X.nports; p++) {
        if (!(ch & (1u << (p - 1)))) continue;
        uint32_t sc = OP32(PORTSC(p));
        OPW32(PORTSC(p), (sc & 0x0e00c3e0u) | (sc & 0x00fe0000u));   /* acknowledge the changes */
        if (!(sc & (1u << 17))) continue;            /* not a connect change */
        detach((int)p);
        if (sc & 1) attach((int)p);
    }
}

/* 100 times a second from the timer: keyboard and mouse reports, plugging. */
void xhci_poll(void) {
    if (!X.ready) return;
    events();
    if (X.port_changed) ports();
}

/* ── Start-up ─────────────────────────────────────────────────────────────── */
void xhci_probe(pci_dev_t *pd) {
    if (X.ready) { up("xhci: one controller supported, more ignored\n"); return; }
    pci_enable(pd);
    X.cap = pci_map_bar(pd, 0);
    if (!X.cap) { up("xhci: registers out of reach\n"); return; }
    uint32_t caplen = mmio_r32(X.cap) & 0xff, hcs1 = mmio_r32(X.cap + 4), hcs2 = mmio_r32(X.cap + 8), hcc1 = mmio_r32(X.cap + 0x10);
    X.op = X.cap + caplen;
    X.db = X.cap + (mmio_r32(X.cap + 0x14) & ~3u);
    X.rt = X.cap + (mmio_r32(X.cap + 0x18) & ~31u);
    X.ctxsz = (hcc1 & 4) ? 64 : 32;
    X.nports = hcs1 >> 24;
    X.nslots = (hcs1 & 0xff) < MAX_SLOTS ? (hcs1 & 0xff) : MAX_SLOTS;
    if (X.nports > 32) X.nports = 32;

    /* take it from the firmware (USB legacy support capability) */
    for (uint32_t off = (hcc1 >> 16) * 4; off;) {
        volatile uint8_t *c = X.cap + off;
        uint32_t v = mmio_r32(c);
        if ((v & 0xff) == 1) {
            mmio_w32(c, v | (1u << 24));
            uint64_t t = now_us() + 1000000;
            while ((mmio_r32(c) & (1u << 16)) && now_us() < t) {}
            mmio_w32(c + 4, mmio_r32(c + 4) & ~0x000e1feeu);   /* SMI enables off (as Linux does) */
        }
        uint32_t next = (v >> 8) & 0xff;
        off = next ? off + next * 4 : 0;
    }

    OPW32(0x00, OP32(0x00) & ~1u);                   /* stop */
    uint64_t t = now_us() + 100000;
    while (!(OP32(0x04) & 1) && now_us() < t) {}
    OPW32(0x00, 2);                                  /* reset */
    t = now_us() + 1000000;
    while ((OP32(0x00) & 2 || OP32(0x04) & (1u << 11)) && now_us() < t) {}
    if (OP32(0x00) & 2) { up("xhci: controller did not reset\n"); return; }

    OPW32(0x38, X.nslots);                           /* CONFIG: device slots enabled */
    X.dcbaa = pmm_alloc_frames(1);
    if (!X.dcbaa) return;
    zero(X.dcbaa, 4096);
    uint32_t nscratch = ((hcs2 >> 21) & 0x1f) << 5 | (hcs2 >> 27);
    if (nscratch) {                                  /* the controller's own working memory */
        uint64_t *arr = pmm_alloc_frames(1);
        if (!arr || nscratch > 512) return;
        for (uint32_t i = 0; i < nscratch; i++) { void *pg = pmm_alloc_frames(1); if (!pg) return; zero(pg, 4096); arr[i] = V2P(pg); }
        X.dcbaa[0] = V2P(arr);
    }
    mmio_w64(X.op + 0x30, V2P(X.dcbaa));
    if (!ring_init(&X.cmd)) return;
    mmio_w64(X.op + 0x18, V2P(X.cmd.trb) | 1);       /* CRCR: ring, cycle 1 */

    X.evt = pmm_alloc_frames(1);
    uint64_t *erst = pmm_alloc_frames(1);
    if (!X.evt || !erst) return;
    zero(X.evt, 4096); zero(erst, 4096);
    erst[0] = V2P(X.evt); erst[1] = RING_TRBS;
    X.evt_idx = 0; X.evt_cycle = 1;
    mmio_w32(IR0(0x08), 1);                          /* ERSTSZ */
    mmio_w64(IR0(0x18), V2P(X.evt));                 /* ERDP */
    mmio_w64(IR0(0x10), V2P(erst));                  /* ERSTBA */
    mmio_w32(IR0(0x00), 0);                          /* no interrupts: polled */

    OPW32(0x00, 1);                                  /* run */
    t = now_us() + 100000;
    while ((OP32(0x04) & 1) && now_us() < t) {}
    up("xhci: "); ud(X.nports); up(" ports, "); ud(X.nslots); up(" slots, contexts of "); ud(X.ctxsz); up(" bytes\n");
    for (uint32_t p = 1; p <= X.nports; p++) {       /* power the ports (where software switches it) */
        uint32_t sc = OP32(PORTSC(p));
        if (!(sc & (1u << 9))) OPW32(PORTSC(p), (sc & 0x0e00c3e0u) | (1u << 9));
    }
    delay_ms(100);                                   /* let the links come up */
    for (uint32_t p = 1; p <= X.nports; p++) {
        uint32_t sc = OP32(PORTSC(p));
        if (!(sc & 1)) continue;
        OPW32(PORTSC(p), (sc & 0x0e00c3e0u) | (sc & 0x00fe0000u));
        attach((int)p);
    }
    events();
    X.port_changed = 0;                              /* the start-up changes are handled */
    X.ready = 1;                                     /* from now on the timer polls */
}
