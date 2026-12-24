/*
 * The cryptography TLS 1.3 needs, written for this stack:
 *
 *   SHA-256, HMAC-SHA-256, HKDF        (FIPS 180-4, RFC 2104, RFC 5869)
 *   ChaCha20-Poly1305                  (RFC 8439)
 *   X25519 key agreement               (RFC 7748)
 *   ECDSA signatures on P-256          (FIPS 186-4, nonce by RFC 6979)
 *
 * WARNING: this is cryptography written by one author and reviewed by
 * nobody. It is tested for correct results against OpenSSL, and written to
 * take the same time whatever the secret values are, but that has not been
 * measured, least of all on the target. Do not rely on it for anything
 * that matters.
 *
 * It uses only 32-bit integers: the firmware links no compiler support
 * library, so 64-bit multiplication or shifts would not link.
 */
#ifndef CRYPTO_H
#define CRYPTO_H

#include <stddef.h>
#include <stdint.h>

/* ---- SHA-256 ---- */

struct sha256 {
    uint32_t h[8];
    uint32_t bytes;         /* message length so far (messages under 512 MB) */
    uint8_t block[64];
    uint8_t fill;
};

void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const void *data, size_t len);
/* The hash of everything so far; s can go on being updated afterwards */
void sha256_peek(const struct sha256 *s, uint8_t out[32]);
void sha256_final(struct sha256 *s, uint8_t out[32]);
void sha256(const void *data, size_t len, uint8_t out[32]);

/* ---- HMAC-SHA-256 and HKDF ---- */

struct hmac_sha256 {
    struct sha256 inner;
    uint8_t okey[64];
};

void hmac_init(struct hmac_sha256 *h, const uint8_t *key, size_t keylen);
void hmac_update(struct hmac_sha256 *h, const void *data, size_t len);
void hmac_final(struct hmac_sha256 *h, uint8_t out[32]);
void hmac_sha256(const uint8_t *key, size_t keylen, const void *data, size_t len, uint8_t out[32]);

void hkdf_extract(const uint8_t *salt, size_t saltlen, const uint8_t *ikm, size_t ikmlen,
                  uint8_t prk[32]);
/* Returns 0, or -1 (and writes nothing) for more than 255 * 32 bytes, which
 * HKDF cannot give */
int hkdf_expand(const uint8_t prk[32], const uint8_t *info, size_t infolen, uint8_t *out,
                size_t outlen);
/* TLS 1.3 HKDF-Expand-Label (RFC 8446, 7.1); label without the "tls13 " prefix */
void hkdf_expand_label(const uint8_t secret[32], const char *label, const uint8_t *context,
                       size_t contextlen, uint8_t *out, size_t outlen);

/* ---- ChaCha20-Poly1305 ---- */

/* XOR len bytes with the ChaCha20 key stream starting at block `counter` */
void chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                  const uint8_t *in, uint8_t *out, size_t len);

struct poly1305 {
    uint32_t r[4], s[4], h[5];
    uint8_t block[16];
    uint8_t fill;
};

void poly1305_init(struct poly1305 *p, const uint8_t key[32]);
void poly1305_update(struct poly1305 *p, const void *data, size_t len);
void poly1305_final(struct poly1305 *p, uint8_t tag[16]);

/* Encrypt in to out (they may be the same) and compute the tag */
void aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
               const uint8_t *in, uint8_t *out, size_t len, uint8_t tag[16]);
/* Check the tag and, only if it is right, decrypt. Returns 0, or -1 if the
 * tag is wrong (out is then not written). */
int aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
              const uint8_t *in, uint8_t *out, size_t len, const uint8_t tag[16]);

/*
 * The two operations below take long on a small processor (on a 60 MHz
 * ColdFire: X25519 0.6 s, an ECDSA signature 2.6 s). Each therefore exists
 * in two forms: a plain function that does not return until it is done,
 * and a "job" that is begun, advanced a few milliseconds' work at a time
 * with ..._step() until that returns 1, and then asked for its result, so
 * that a program with a single main loop can go on with other things in
 * between. Both forms do exactly the same arithmetic.
 */

/* ---- X25519 ---- */

struct x25519_job {
    uint32_t x1[8], x2[8], z2[8], x3[8], z3[8];
    uint8_t k[32];
    int16_t bit;
    uint8_t phase;
    uint8_t swap;
};

void x25519_begin(struct x25519_job *j, const uint8_t scalar[32], const uint8_t point[32]);
/* Do some of the work. Returns 1 when the job is finished, else 0. */
int x25519_step(struct x25519_job *j);
/* The result of a finished job, which is then wiped. Returns 0, or -1 if
 * the result is all zero, which a proper peer never causes (RFC 7748,
 * section 6.1). */
int x25519_result(struct x25519_job *j, uint8_t out[32]);

/* out = scalar * point (u coordinate), in one go. Returns as x25519_result(). */
int x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
/* The public key that belongs to a private key */
void x25519_public(uint8_t out[32], const uint8_t scalar[32]);
/* The point that public keys are multiples of */
extern const uint8_t X25519_BASE[32];

/* ---- ECDSA on P-256 ---- */

/* (Internal to the implementation; here because the job structures contain them) */
struct p256_modulus {
    const uint32_t *m;
    uint32_t m0inv;
    uint32_t one[8];
    uint32_t rr[8];
};
struct p256_point {
    uint32_t x[8], y[8], z[8];
};

/* Multiplication of the curve's base point by a number */
struct p256_mul_job {
    struct p256_modulus fp;
    struct p256_point r;
    uint32_t gx[8], gy[8], k[9], acc[8];
    int16_t bit;
    uint8_t phase;
};

struct ecdsa_job {
    struct p256_mul_job mul;
    struct p256_modulus fn;
    uint32_t d[8], z[8], k[8], r[8], s[8], acc[8];
    uint8_t gen_k[32], gen_v[32];       /* the nonce generator of RFC 6979 */
    int16_t bit;
    uint8_t phase;
    uint8_t attempts;
};

/* Begin signing a SHA-256 hash with private key d. Returns 0, or -1 if d
 * is not a usable private key. */
int ecdsa_p256_begin(struct ecdsa_job *j, const uint8_t d[32], const uint8_t hash[32]);
/* Do some of the work. Returns 1 when finished, 0 if not yet, -1 on failure. */
int ecdsa_p256_step(struct ecdsa_job *j);
/* The signature of a finished job (big-endian r and s); the job is wiped */
void ecdsa_p256_result(struct ecdsa_job *j, uint8_t r[32], uint8_t s[32]);

/* The public key (affine x and y, big-endian) of private key d.
 * Returns 0, or -1 if d is not a usable private key. */
int p256_public(const uint8_t d[32], uint8_t x[32], uint8_t y[32]);

/* Sign a SHA-256 hash with private key d, in one go. r and s are
 * big-endian. The nonce is derived from the key and the hash (RFC 6979),
 * so no random numbers are needed. Returns 0, or -1 if d is not a usable
 * private key. */
int ecdsa_p256_sign(const uint8_t d[32], const uint8_t hash[32], uint8_t r[32], uint8_t s[32]);

/* ---- Helpers ---- */

/* 1 if the two are equal; takes the same time wherever they differ */
/*
 * The inner routines of the public-key calculations: a 256 x 256 bit
 * product, r += a * v, and a Montgomery reduction (see crypto.c for what
 * each computes). Limbs are 32 bits, least significant first. With
 * CRYPTO_ASM=1 the port supplies them; the _c versions are the
 * portable ones and are always there to compare against.
 */
#ifndef CRYPTO_ASM
#define CRYPTO_ASM 0
#endif
void crypto_mul256(uint32_t r[16], const uint32_t a[8], const uint32_t b[8]);
void crypto_sqr256(uint32_t r[16], const uint32_t a[8]);            /* r = a * a; r is not a */
/* crypto_redc256() for the P-256 prime alone, whose form lets the
 * reduction be done with additions and subtractions only */
uint32_t crypto_redc_p256(uint32_t r[8], const uint32_t t[16]);
void crypto_sqr256_c(uint32_t r[16], const uint32_t a[8]);
uint32_t crypto_redc_p256_c(uint32_t r[8], const uint32_t t[16]);
uint32_t crypto_addmul256(uint32_t r[8], const uint32_t a[8], uint32_t v);
uint32_t crypto_redc256(uint32_t r[8], const uint32_t t[16], const uint32_t m[8], uint32_t m0inv);
/* Additions and subtractions of 256-bit numbers, replaceable in the same
 * way: r = a + b and r = a - b (returning the carry or borrow; r may be a
 * or b); r += v and r -= v for one limb v; "top:r is below 2m: subtract m
 * if it is not below m" (top is 0 or 1); and "r += m if yes is 1". None
 * of them may take a time that depends on the numbers. */
uint32_t crypto_add256(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]);
uint32_t crypto_sub256(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]);
uint32_t crypto_addsmall256(uint32_t r[8], uint32_t v);
uint32_t crypto_subsmall256(uint32_t r[8], uint32_t v);
void crypto_modfix256(uint32_t r[8], uint32_t top, const uint32_t m[8]);
void crypto_addif256(uint32_t r[8], const uint32_t m[8], uint32_t yes);
uint32_t crypto_add256_c(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]);
uint32_t crypto_sub256_c(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]);
uint32_t crypto_addsmall256_c(uint32_t r[8], uint32_t v);
uint32_t crypto_subsmall256_c(uint32_t r[8], uint32_t v);
void crypto_modfix256_c(uint32_t r[8], uint32_t top, const uint32_t m[8]);
void crypto_addif256_c(uint32_t r[8], const uint32_t m[8], uint32_t yes);

void crypto_mul256_c(uint32_t r[16], const uint32_t a[8], const uint32_t b[8]);
uint32_t crypto_addmul256_c(uint32_t r[8], const uint32_t a[8], uint32_t v);
uint32_t crypto_redc256_c(uint32_t r[8], const uint32_t t[16], const uint32_t m[8], uint32_t m0inv);

int crypto_equal(const void *a, const void *b, size_t len);
/* Overwrite with zeros (not optimised away) */
void crypto_wipe(void *p, size_t len);

#endif /* CRYPTO_H */
