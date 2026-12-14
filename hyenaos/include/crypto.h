#ifndef CRYPTO_H
#define CRYPTO_H
#include <stdint.h>

/* ── SHA-256 ────────────────────────────────────────────────────────────── */
#define SHA256_DIGEST_LEN 32

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buf[64];
    uint32_t buflen;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, uint64_t len);
void sha256_final(sha256_ctx *c, uint8_t out[SHA256_DIGEST_LEN]);
void sha256(const void *data, uint64_t len, uint8_t out[SHA256_DIGEST_LEN]);

/* ── HMAC-SHA256 ────────────────────────────────────────────────────────── */
void hmac_sha256(const uint8_t *key, uint32_t keylen,
                 const uint8_t *msg, uint32_t msglen,
                 uint8_t out[SHA256_DIGEST_LEN]);

/* ── PBKDF2-HMAC-SHA256 ─────────────────────────────────────────────────────
 * Deriva `dklen` byte da (password, salt) con `iterations` iterazioni.
 * Standard OWASP-accettabile per lo storage password (con iter alte + salt).  */
void pbkdf2_sha256(const uint8_t *pw, uint32_t pwlen,
                   const uint8_t *salt, uint32_t saltlen,
                   uint32_t iterations, uint8_t *out, uint32_t dklen);

#endif /* CRYPTO_H */
