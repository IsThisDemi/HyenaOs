/* random.c — the kernel's random number generator (/dev/random, /dev/urandom,
 * getrandom, AT_RANDOM), designed like Linux's since 5.18:
 *
 *   entropy sources ──► input pool (BLAKE2s) ──reseed──► CRNG (ChaCha20)
 *
 * Sources: the "rng-seed" the boot loader (QEMU) puts in the device tree's
 * /chosen node, the virtio-rng device (the host's random source), the CPU's
 * RNDR instruction when it has FEAT_RNG, and the timing of interrupts
 * (cycle counter at each IRQ, a few bits of real entropy each).
 *
 * Output: ChaCha20 keyed by a 256-bit key with "fast key erasure": every
 * request first draws a fresh key from the keystream, so a later compromise
 * of the state reveals nothing about earlier output.  The key is replaced
 * from the input pool every 60 s (and at once when a hardware source is
 * found).  Before the first seeding with ≥ 256 bits the generator still
 * works (getrandom never blocks here: by the time user space runs, the DTB
 * seed and virtio-rng have been absorbed). */
#include <stdint.h>
#include "arm64.h"
#include "platform.h"

static inline uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static inline uint64_t irq_save(void) { uint64_t d; __asm__ volatile("mrs %0, daif; msr daifset, #3" : "=r"(d) :: "memory"); return d; }
static inline void irq_restore(uint64_t d) { __asm__ volatile("msr daif, %0" :: "r"(d) : "memory"); }
static inline uint64_t cycles(void) { uint64_t c; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(c)); return c; }
static inline uint64_t freq(void) { uint64_t f; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f)); return f ? f : 24000000; }
static void kputs(const char *s) { while (*s) klog_putc((uint8_t)*s++); }
static void wipe(void *p, int n) { volatile uint8_t *b = p; while (n--) *b++ = 0; }

/* ── BLAKE2s (RFC 7693), for the input pool ────────────────────────────── */
static const uint32_t B2S_IV[8] = { 0x6A09E667, 0xBB67AE85, 0x3C6EF372, 0xA54FF53A,
                                    0x510E527F, 0x9B05688C, 0x1F83D9AB, 0x5BE0CD19 };
static const uint8_t B2S_SIGMA[10][16] = {
    { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 }, { 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
    { 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 }, { 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
    { 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 }, { 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
    { 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 }, { 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
    { 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 }, { 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 } };
typedef struct { uint32_t h[8], t[2], f[2]; uint8_t buf[64]; int n; } b2s_t;
static void b2s_compress(b2s_t *s, const uint8_t blk[64]) {
    uint32_t m[16], v[16];
    for (int i = 0; i < 16; i++) m[i] = (uint32_t)blk[4 * i] | (uint32_t)blk[4 * i + 1] << 8 | (uint32_t)blk[4 * i + 2] << 16 | (uint32_t)blk[4 * i + 3] << 24;
    for (int i = 0; i < 8; i++) { v[i] = s->h[i]; v[i + 8] = B2S_IV[i]; }
    v[12] ^= s->t[0]; v[13] ^= s->t[1]; v[14] ^= s->f[0]; v[15] ^= s->f[1];
#define G(a, b, c, d, x, y) do { v[a] += v[b] + x; v[d] = rotr(v[d] ^ v[a], 16); v[c] += v[d]; v[b] = rotr(v[b] ^ v[c], 12); \
                                 v[a] += v[b] + y; v[d] = rotr(v[d] ^ v[a], 8);  v[c] += v[d]; v[b] = rotr(v[b] ^ v[c], 7); } while (0)
    for (int r = 0; r < 10; r++) {
        const uint8_t *sg = B2S_SIGMA[r];
        G(0, 4, 8, 12, m[sg[0]], m[sg[1]]);   G(1, 5, 9, 13, m[sg[2]], m[sg[3]]);
        G(2, 6, 10, 14, m[sg[4]], m[sg[5]]);  G(3, 7, 11, 15, m[sg[6]], m[sg[7]]);
        G(0, 5, 10, 15, m[sg[8]], m[sg[9]]);  G(1, 6, 11, 12, m[sg[10]], m[sg[11]]);
        G(2, 7, 8, 13, m[sg[12]], m[sg[13]]); G(3, 4, 9, 14, m[sg[14]], m[sg[15]]);
    }
#undef G
    for (int i = 0; i < 8; i++) s->h[i] ^= v[i] ^ v[i + 8];
    wipe(m, sizeof m); wipe(v, sizeof v);
}
static void b2s_init(b2s_t *s) {
    for (int i = 0; i < 8; i++) s->h[i] = B2S_IV[i];
    s->h[0] ^= 0x01010000u ^ 32;                     /* digest 32 bytes, no key */
    s->t[0] = s->t[1] = s->f[0] = s->f[1] = 0; s->n = 0;
}
static void b2s_update(b2s_t *s, const void *data, int len) {
    const uint8_t *p = data;
    while (len > 0) {
        if (s->n == 64) {                            /* full block, and more data follows */
            s->t[0] += 64; if (s->t[0] < 64) s->t[1]++;
            b2s_compress(s, s->buf); s->n = 0;
        }
        int k = 64 - s->n; if (k > len) k = len;
        for (int i = 0; i < k; i++) s->buf[s->n + i] = p[i];
        s->n += k; p += k; len -= k;
    }
}
static void b2s_final(b2s_t *s, uint8_t out[32]) {
    s->t[0] += (uint32_t)s->n; if (s->t[0] < (uint32_t)s->n) s->t[1]++;
    s->f[0] = 0xFFFFFFFFu;
    for (int i = s->n; i < 64; i++) s->buf[i] = 0;
    b2s_compress(s, s->buf);
    for (int i = 0; i < 8; i++) for (int k = 0; k < 4; k++) out[4 * i + k] = (uint8_t)(s->h[i] >> (8 * k));
    wipe(s, sizeof *s);
}

/* ── ChaCha20 (RFC 8439) block function ────────────────────────────────── */
static void chacha20_block(const uint32_t key[8], uint64_t counter, uint32_t out[16]) {
    uint32_t x[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574,
                       key[0], key[1], key[2], key[3], key[4], key[5], key[6], key[7],
                       (uint32_t)counter, (uint32_t)(counter >> 32), 0, 0 };
    uint32_t s[16]; for (int i = 0; i < 16; i++) s[i] = x[i];
#define QR(a, b, c, d) do { x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 16); x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 12); \
                            x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 8);  x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 7); } while (0)
    for (int i = 0; i < 10; i++) {
        QR(0, 4, 8, 12); QR(1, 5, 9, 13); QR(2, 6, 10, 14); QR(3, 7, 11, 15);
        QR(0, 5, 10, 15); QR(1, 6, 11, 12); QR(2, 7, 8, 13); QR(3, 4, 9, 14);
    }
#undef QR
    for (int i = 0; i < 16; i++) out[i] = x[i] + s[i];
    wipe(x, sizeof x); wipe(s, sizeof s);
}

/* ── state ─────────────────────────────────────────────────────────────── */
static b2s_t    g_pool;                /* input pool                                   */
static int      g_pool_bits;           /* entropy credited since the last reseed       */
static uint32_t g_key[8];              /* CRNG key                                     */
static uint64_t g_ctr;
static int      g_seeded;              /* the CRNG got ≥ 256 bits                      */
static uint64_t g_last_reseed;
static uint64_t g_fast[4]; static int g_fast_n;   /* interrupt timings, mixed cheaply */

static void pool_mix(const void *data, int len, int bits) {
    uint64_t d = irq_save();
    b2s_update(&g_pool, data, len);
    g_pool_bits += bits;
    irq_restore(d);
}
/* New CRNG key = BLAKE2s(pool) ⊕ keystream: what was there stays mixed in. */
static void crng_reseed(void) {
    uint64_t d = irq_save();
    uint8_t h[32]; b2s_t p = g_pool;
    b2s_final(&p, h);
    b2s_init(&g_pool); b2s_update(&g_pool, h, 32);       /* the pool carries on from its hash */
    uint32_t ks[16]; chacha20_block(g_key, g_ctr++, ks);
    for (int i = 0; i < 8; i++) g_key[i] = ks[i] ^ ((uint32_t)h[4 * i] | (uint32_t)h[4 * i + 1] << 8 | (uint32_t)h[4 * i + 2] << 16 | (uint32_t)h[4 * i + 3] << 24);
    if (g_pool_bits >= 256) g_seeded = 1;
    g_pool_bits = 0;
    g_last_reseed = cycles();
    wipe(h, 32); wipe(ks, sizeof ks);
    irq_restore(d);
}

/* RNDR (FEAT_RNG): 64 bits from the CPU's generator, if it has one. */
static int g_has_rndr = -1;
static int rndr(uint64_t *v) {
    if (g_has_rndr < 0) { uint64_t isar0; __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0)); g_has_rndr = ((isar0 >> 60) & 0xF) >= 1; }
    if (!g_has_rndr) return 0;
    uint64_t x, nzcv;
    __asm__ volatile("mrs %0, s3_3_c2_c4_0\n mrs %1, nzcv" : "=r"(x), "=r"(nzcv));   /* RNDR */
    if (nzcv & (1ull << 30)) return 0;                                                /* Z set: failed */
    *v = x; return 1;
}

/* ── virtio-rng (device id 4): the host's random source ────────────────── */
#define VIO_MAGIC 0x000
#define VIO_DEVICE_ID 0x008
#define VIO_DRV_FEAT 0x020
#define VIO_GUEST_PGSZ 0x028
#define VIO_Q_SEL 0x030
#define VIO_Q_NUM 0x038
#define VIO_Q_ALIGN 0x03c
#define VIO_Q_PFN 0x040
#define VIO_Q_NOTIFY 0x050
#define VIO_INT_ACK 0x064
#define VIO_INT_STATUS 0x060
#define VIO_STATUS 0x070
struct vq_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
static uint8_t g_rq[8192] __attribute__((aligned(4096)));
static uint8_t g_rbuf[64] __attribute__((aligned(64)));
static volatile uint8_t *g_rng;
static uint16_t g_rng_seen, g_rng_avail;
#define RR(off) (*(volatile uint32_t *)(g_rng + (off)))
static inline void mb(void) { __asm__ volatile("dsb sy" ::: "memory"); }

static int virtio_rng_read(uint8_t *out, int want) {
    if (!g_rng) return 0;
    struct vq_desc *desc = (struct vq_desc *)g_rq;
    volatile uint16_t *avail = (volatile uint16_t *)(g_rq + 16 * 8);
    volatile uint16_t *used = (volatile uint16_t *)(g_rq + 4096);
    desc[0].addr = V2P(g_rbuf); desc[0].len = sizeof g_rbuf; desc[0].flags = 2; desc[0].next = 0;   /* device writes */
    avail[2 + (g_rng_avail % 8)] = 0;
    mb(); avail[1] = ++g_rng_avail; mb();
    RR(VIO_Q_NOTIFY) = 0;
    uint64_t start = cycles();
    while (used[1] == g_rng_seen) {                     /* polled: used at boot and on reseeds */
        if (cycles() - start > freq()) return 0;         /* 1 s */
    }
    mb();
    uint32_t len = *(volatile uint32_t *)(g_rq + 4096 + 4 + (g_rng_seen % 8) * 8 + 4);
    g_rng_seen++;
    RR(VIO_INT_ACK) = RR(VIO_INT_STATUS);
    int n = (int)len < want ? (int)len : want;
    for (int i = 0; i < n; i++) out[i] = g_rbuf[i];
    wipe(g_rbuf, sizeof g_rbuf);
    return n;
}
static void virtio_rng_probe(void) {
    for (int i = 0; i < 32; i++) {
        volatile uint8_t *b = virtio_mmio_slot(i);
        if (!b) break;
        if (*(volatile uint32_t *)(b + VIO_MAGIC) != 0x74726976u || *(volatile uint32_t *)(b + VIO_DEVICE_ID) != 4) continue;
        g_rng = b;
        RR(VIO_STATUS) = 0; RR(VIO_STATUS) = 1; RR(VIO_STATUS) = 3;
        RR(VIO_DRV_FEAT) = 0; RR(VIO_GUEST_PGSZ) = 4096;
        RR(VIO_Q_SEL) = 0;
        for (unsigned k = 0; k < sizeof g_rq; k++) g_rq[k] = 0;
        RR(VIO_Q_NUM) = 8; RR(VIO_Q_ALIGN) = 4096;
        RR(VIO_Q_PFN) = (uint32_t)(V2P(g_rq) >> 12);
        RR(VIO_STATUS) = 7;
        return;
    }
}

/* ── interfaces ────────────────────────────────────────────────────────── */
/* Boot: absorbs the DTB seed, virtio-rng, RNDR and some timer jitter. */
/* Known-answer tests: BLAKE2s-256("abc") (RFC 7693 B) and the ChaCha20
 * keystream for an all-zero key and nonce (RFC 8439 A.1, test vector 1). */
static int selftest(void) {
    static const uint8_t b2[8] = { 0x50, 0x8C, 0x5E, 0x8C, 0x32, 0x7C, 0x14, 0xE2 };
    uint8_t h[32]; b2s_t t; b2s_init(&t); b2s_update(&t, "abc", 3); b2s_final(&t, h);
    for (int i = 0; i < 8; i++) if (h[i] != b2[i]) return 0;
    static const uint8_t cc[8] = { 0x76, 0xb8, 0xe0, 0xad, 0xa0, 0xf1, 0x3d, 0x90 };
    uint32_t zero[8] = { 0 }, ks[16]; chacha20_block(zero, 0, ks);
    for (int i = 0; i < 8; i++) if ((uint8_t)(ks[i / 4] >> (8 * (i % 4))) != cc[i]) return 0;
    return 1;
}
void random_init(uint64_t dtb_pa) {
    if (!selftest()) kputs("random: SELF-TEST FAILED (BLAKE2s/ChaCha20)\n");
    extern int fdt_chosen_prop(uint64_t dtb_pa, const char *name, uint8_t *out, int max);
    b2s_init(&g_pool);
    uint64_t c = cycles(); pool_mix(&c, 8, 0);
    uint8_t seed[64];
    int n = dtb_pa ? fdt_chosen_prop(dtb_pa, "rng-seed", seed, sizeof seed) : 0;
    if (n > 0) pool_mix(seed, n, n * 8);
    n = dtb_pa ? fdt_chosen_prop(dtb_pa, "kaslr-seed", seed, sizeof seed) : 0;
    if (n > 0) pool_mix(seed, n, 0);                     /* not credited: may be reused */
    virtio_rng_probe();
    for (int k = 0; k < 2; k++) { n = virtio_rng_read(seed, 32); if (n > 0) pool_mix(seed, n, n * 8); }
    for (int k = 0; k < 8; k++) { uint64_t v; if (rndr(&v)) pool_mix(&v, 8, 64); }
    for (int k = 0; k < 64; k++) { c = cycles(); for (volatile int d = 0; d < 50; d++) {} uint64_t e = cycles() - c; pool_mix(&e, 8, 0); }
    wipe(seed, sizeof seed);
    crng_reseed();
    kputs(g_seeded ? "random: CRNG seeded (" : "random: CRNG NOT fully seeded (");
    kputs(g_rng ? "virtio-rng, " : ""); kputs(g_has_rndr == 1 ? "RNDR, " : ""); kputs("DTB seed, jitter)\n");
}
/* Every interrupt: its arrival time feeds the pool (cheaply; flushed every 64). */
void random_irq(uint32_t intid) {
    uint64_t c = cycles();
    g_fast[g_fast_n & 3] ^= c * 0x9E3779B97F4A7C15ull ^ intid;
    if (++g_fast_n >= 64) { b2s_update(&g_pool, g_fast, sizeof g_fast); g_pool_bits += 16; g_fast_n = 0; }
}
/* Fills buf with n random bytes (fast key erasure, periodic reseeding). */
void random_bytes(void *buf, uint64_t n) {
    uint8_t *out = buf;
    if (cycles() - g_last_reseed > 60 * freq()) {          /* reseed every 60 s */
        uint8_t hw[32]; int k = virtio_rng_read(hw, 32);
        if (k > 0) pool_mix(hw, k, k * 8);
        uint64_t v; if (rndr(&v)) pool_mix(&v, 8, 64);
        wipe(hw, 32);
        crng_reseed();
    }
    while (n) {
        /* one block under the global key: half becomes the next global key
         * (fast key erasure), half the private key of this chunk */
        uint32_t ks[16], key[8];
        uint64_t d = irq_save();
        chacha20_block(g_key, g_ctr++, ks);
        for (int i = 0; i < 8; i++) { g_key[i] = ks[i]; key[i] = ks[8 + i]; }
        irq_restore(d);
        uint64_t chunk = n > (1u << 16) ? (1u << 16) : n, blk = 0;
        for (uint64_t off = 0; off < chunk; off += 64) {
            uint32_t b[16]; chacha20_block(key, blk++, b);
            uint64_t k = chunk - off < 64 ? chunk - off : 64;
            for (uint64_t i = 0; i < k; i++) out[off + i] = (uint8_t)(b[i / 4] >> (8 * (i % 4)));
            wipe(b, sizeof b);
        }
        wipe(key, sizeof key); wipe(ks, sizeof ks);
        out += chunk; n -= chunk;
    }
}
int random_seeded(void) { return g_seeded; }
/* Data written to /dev/random: mixed in, no entropy credited. */
void random_write(const void *data, long n) {
    const uint8_t *p = data;
    while (n > 0) { int k = n > 256 ? 256 : (int)n; pool_mix(p, k, 0); p += k; n -= k; }
}
