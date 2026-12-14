#include "../include/crypto.h"
#include <stdint.h>

/* ── SHA-256 (FIPS 180-4) ──────────────────────────────────────────────────
 * Implementazione standard, verificata con i test vector ufficiali.          */

static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

#define ROR(x,n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(sha256_ctx *c, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i-15],7) ^ ROR(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR(w[i-2],17) ^ ROR(w[i-2],19)  ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=c->state[0],b=c->state[1],cc=c->state[2],d=c->state[3];
    uint32_t e=c->state[4],f=c->state[5],g=c->state[6],h=c->state[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e,6) ^ ROR(e,11) ^ ROR(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = ROR(a,2) ^ ROR(a,13) ^ ROR(a,22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=cc; cc=b; b=a; a=t1+t2;
    }
    c->state[0]+=a; c->state[1]+=b; c->state[2]+=cc; c->state[3]+=d;
    c->state[4]+=e; c->state[5]+=f; c->state[6]+=g; c->state[7]+=h;
}

void sha256_init(sha256_ctx *c) {
    c->state[0]=0x6a09e667; c->state[1]=0xbb67ae85; c->state[2]=0x3c6ef372; c->state[3]=0xa54ff53a;
    c->state[4]=0x510e527f; c->state[5]=0x9b05688c; c->state[6]=0x1f83d9ab; c->state[7]=0x5be0cd19;
    c->bitlen = 0; c->buflen = 0;
}

void sha256_update(sha256_ctx *c, const void *data, uint64_t len) {
    const uint8_t *p = (const uint8_t *)data;
    for (uint64_t i = 0; i < len; i++) {
        c->buf[c->buflen++] = p[i];
        if (c->buflen == 64) { sha256_block(c, c->buf); c->buflen = 0; c->bitlen += 512; }
    }
}

void sha256_final(sha256_ctx *c, uint8_t out[SHA256_DIGEST_LEN]) {
    c->bitlen += (uint64_t)c->buflen * 8;
    c->buf[c->buflen++] = 0x80;
    if (c->buflen > 56) {
        while (c->buflen < 64) c->buf[c->buflen++] = 0;
        sha256_block(c, c->buf); c->buflen = 0;
    }
    while (c->buflen < 56) c->buf[c->buflen++] = 0;
    for (int i = 7; i >= 0; i--) c->buf[c->buflen++] = (uint8_t)(c->bitlen >> (i*8));
    sha256_block(c, c->buf);
    for (int i = 0; i < 8; i++) {
        out[i*4]   = (uint8_t)(c->state[i] >> 24);
        out[i*4+1] = (uint8_t)(c->state[i] >> 16);
        out[i*4+2] = (uint8_t)(c->state[i] >> 8);
        out[i*4+3] = (uint8_t)(c->state[i]);
    }
}

void sha256(const void *data, uint64_t len, uint8_t out[SHA256_DIGEST_LEN]) {
    sha256_ctx c; sha256_init(&c); sha256_update(&c, data, len); sha256_final(&c, out);
}

/* ── HMAC-SHA256 (RFC 2104) ─────────────────────────────────────────────── */
void hmac_sha256(const uint8_t *key, uint32_t keylen,
                 const uint8_t *msg, uint32_t msglen,
                 uint8_t out[SHA256_DIGEST_LEN]) {
    uint8_t k[64], ipad[64], opad[64], ihash[SHA256_DIGEST_LEN];
    for (int i = 0; i < 64; i++) k[i] = 0;
    if (keylen > 64) sha256(key, keylen, k);
    else for (uint32_t i = 0; i < keylen; i++) k[i] = key[i];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }

    sha256_ctx c;
    sha256_init(&c); sha256_update(&c, ipad, 64); sha256_update(&c, msg, msglen); sha256_final(&c, ihash);
    sha256_init(&c); sha256_update(&c, opad, 64); sha256_update(&c, ihash, SHA256_DIGEST_LEN); sha256_final(&c, out);
}

/* ── PBKDF2-HMAC-SHA256 (RFC 8018) ──────────────────────────────────────── */
void pbkdf2_sha256(const uint8_t *pw, uint32_t pwlen,
                   const uint8_t *salt, uint32_t saltlen,
                   uint32_t iterations, uint8_t *out, uint32_t dklen) {
    uint32_t blocks = (dklen + 31) / 32;
    uint8_t saltblk[128];   /* salt || INT(i) — salt max ~124 byte */
    for (uint32_t b = 1; b <= blocks; b++) {
        uint32_t sl = 0;
        for (uint32_t i = 0; i < saltlen && i < 124; i++) saltblk[sl++] = salt[i];
        saltblk[sl++] = (uint8_t)(b >> 24); saltblk[sl++] = (uint8_t)(b >> 16);
        saltblk[sl++] = (uint8_t)(b >> 8);  saltblk[sl++] = (uint8_t)(b);

        uint8_t u[SHA256_DIGEST_LEN], t[SHA256_DIGEST_LEN];
        hmac_sha256(pw, pwlen, saltblk, sl, u);
        for (int i = 0; i < SHA256_DIGEST_LEN; i++) t[i] = u[i];
        for (uint32_t it = 1; it < iterations; it++) {
            hmac_sha256(pw, pwlen, u, SHA256_DIGEST_LEN, u);
            for (int i = 0; i < SHA256_DIGEST_LEN; i++) t[i] ^= u[i];
        }
        uint32_t off = (b - 1) * 32;
        for (int i = 0; i < 32 && off + (uint32_t)i < dklen; i++) out[off + i] = t[i];
    }
}
