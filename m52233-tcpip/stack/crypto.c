/*
 * Cryptography for TLS 1.3; see crypto.h, including its warning.
 *
 * Secret-dependent branches and table look-ups are avoided: choices that
 * depend on secret bits are made with masks, and the big-number code does
 * the same work whatever the values. Exponents and loop counts that are
 * public (the field primes, the group order) are handled plainly.
 */
#include <string.h>
#include "crypto.h"

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

int crypto_equal(const void *a, const void *b, size_t len) {
    const uint8_t *x = a, *y = b;
    uint8_t diff = 0;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(x[i] ^ y[i]);
    }
    return diff == 0;
}

void crypto_wipe(void *p, size_t len) {
    volatile uint8_t *v = p;
    while (len--) {
        *v++ = 0;
    }
}

static uint32_t load_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void store_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t load_le32(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}

static void store_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ------------------------------------------------------------------ */
/* SHA-256                                                             */
/* ------------------------------------------------------------------ */

static const uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(uint32_t h[8], const uint8_t *block) {
    uint32_t w[64];
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];

    for (int i = 0; i < 16; i++) {
        w[i] = load_be32(block + 4 * i);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    for (int i = 0; i < 64; i++) {
        uint32_t s1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + s1 + ch + SHA256_K[i] + w[i];
        uint32_t s0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void sha256_init(struct sha256 *s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memcpy(s->h, iv, sizeof(iv));
    s->bytes = 0;
    s->fill = 0;
}

void sha256_update(struct sha256 *s, const void *data, size_t len) {
    const uint8_t *p = data;

    s->bytes += (uint32_t)len;
    while (len) {
        size_t take = 64u - s->fill;
        if (take > len) {
            take = len;
        }
        memcpy(s->block + s->fill, p, take);
        s->fill = (uint8_t)(s->fill + take);
        p += take;
        len -= take;
        if (s->fill == 64) {
            sha256_block(s->h, s->block);
            s->fill = 0;
        }
    }
}

void sha256_final(struct sha256 *s, uint8_t out[32]) {
    uint32_t bytes = s->bytes;
    uint8_t pad[72];
    size_t padlen = (s->fill < 56) ? 56u - s->fill : 120u - s->fill;

    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    /* the length in bits, 64 bits big-endian */
    store_be32(pad + padlen, bytes >> 29);
    store_be32(pad + padlen + 4, bytes << 3);
    sha256_update(s, pad, padlen + 8);
    for (int i = 0; i < 8; i++) {
        store_be32(out + 4 * i, s->h[i]);
    }
}

void sha256_peek(const struct sha256 *s, uint8_t out[32]) {
    struct sha256 copy = *s;
    sha256_final(&copy, out);
}

void sha256(const void *data, size_t len, uint8_t out[32]) {
    struct sha256 s;
    sha256_init(&s);
    sha256_update(&s, data, len);
    sha256_final(&s, out);
}

/* ------------------------------------------------------------------ */
/* HMAC and HKDF                                                       */
/* ------------------------------------------------------------------ */

void hmac_init(struct hmac_sha256 *h, const uint8_t *key, size_t keylen) {
    uint8_t ikey[64];

    memset(ikey, 0, sizeof(ikey));
    if (keylen > 64) {
        sha256(key, keylen, ikey);
    } else if (keylen) {
        memcpy(ikey, key, keylen);
    }
    for (int i = 0; i < 64; i++) {
        h->okey[i] = (uint8_t)(ikey[i] ^ 0x5c);
        ikey[i] ^= 0x36;
    }
    sha256_init(&h->inner);
    sha256_update(&h->inner, ikey, 64);
    crypto_wipe(ikey, sizeof(ikey));
}

void hmac_update(struct hmac_sha256 *h, const void *data, size_t len) {
    sha256_update(&h->inner, data, len);
}

void hmac_final(struct hmac_sha256 *h, uint8_t out[32]) {
    struct sha256 outer;
    uint8_t inner[32];

    sha256_final(&h->inner, inner);
    sha256_init(&outer);
    sha256_update(&outer, h->okey, 64);
    sha256_update(&outer, inner, 32);
    sha256_final(&outer, out);
}

void hmac_sha256(const uint8_t *key, size_t keylen, const void *data, size_t len, uint8_t out[32]) {
    struct hmac_sha256 h;
    hmac_init(&h, key, keylen);
    hmac_update(&h, data, len);
    hmac_final(&h, out);
}

void hkdf_extract(const uint8_t *salt, size_t saltlen, const uint8_t *ikm, size_t ikmlen,
                  uint8_t prk[32]) {
    static const uint8_t zeros[32] = {0};
    if (!salt || saltlen == 0) {
        salt = zeros;
        saltlen = 32;
    }
    hmac_sha256(salt, saltlen, ikm, ikmlen, prk);
}

int hkdf_expand(const uint8_t prk[32], const uint8_t *info, size_t infolen, uint8_t *out,
                size_t outlen) {
    uint8_t t[32];
    uint8_t counter = 1;
    size_t have = 0;

    /* HKDF gives at most 255 hashes' worth: beyond that the one-byte block
     * counter would start again and the output repeat. Nothing here asks
     * for more than 64 bytes; found missing by the Wycheproof vectors. */
    if (outlen > 255u * 32u) {
        return -1;
    }
    while (outlen) {
        struct hmac_sha256 h;
        hmac_init(&h, prk, 32);
        hmac_update(&h, t, have);
        hmac_update(&h, info, infolen);
        hmac_update(&h, &counter, 1);
        hmac_final(&h, t);
        have = 32;
        size_t take = outlen < 32 ? outlen : 32;
        memcpy(out, t, take);
        out += take;
        outlen -= take;
        counter++;
    }
    crypto_wipe(t, sizeof(t));
    return 0;
}

void hkdf_expand_label(const uint8_t secret[32], const char *label, const uint8_t *context,
                       size_t contextlen, uint8_t *out, size_t outlen) {
    uint8_t info[2 + 1 + 6 + 32 + 1 + 64];
    size_t labellen = 0, at = 0;

    while (label[labellen]) {
        labellen++;                     /* (no strlen: the firmware has no C library) */
    }

    if (labellen > 32 || contextlen > 64) {
        memset(out, 0, outlen);         /* not a label this protocol uses */
        return;
    }
    info[at++] = (uint8_t)(outlen >> 8);
    info[at++] = (uint8_t)outlen;
    info[at++] = (uint8_t)(6 + labellen);
    memcpy(info + at, "tls13 ", 6);
    at += 6;
    memcpy(info + at, label, labellen);
    at += labellen;
    info[at++] = (uint8_t)contextlen;
    if (contextlen) {
        memcpy(info + at, context, contextlen);
        at += contextlen;
    }
    if (hkdf_expand(secret, info, at, out, outlen) != 0) {
        memset(out, 0, outlen);         /* cannot happen for the lengths TLS asks for */
    }
}

/* ------------------------------------------------------------------ */
/* ChaCha20                                                            */
/* ------------------------------------------------------------------ */

#define ROL(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define QR(a, b, c, d) \
    a += b; d ^= a; d = ROL(d, 16); \
    c += d; b ^= c; b = ROL(b, 12); \
    a += b; d ^= a; d = ROL(d, 8);  \
    c += d; b ^= c; b = ROL(b, 7)

static void chacha20_block(const uint32_t in[16], uint8_t out[64]) {
    uint32_t x[16];

    memcpy(x, in, sizeof(x));
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]);
        QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]);
        QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) {
        store_le32(out + 4 * i, x[i] + in[i]);
    }
}

static void chacha20_setup(uint32_t st[16], const uint8_t key[32], uint32_t counter,
                           const uint8_t nonce[12]) {
    st[0] = 0x61707865; st[1] = 0x3320646e; st[2] = 0x79622d32; st[3] = 0x6b206574;
    for (int i = 0; i < 8; i++) {
        st[4 + i] = load_le32(key + 4 * i);
    }
    st[12] = counter;
    st[13] = load_le32(nonce);
    st[14] = load_le32(nonce + 4);
    st[15] = load_le32(nonce + 8);
}

void chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                  const uint8_t *in, uint8_t *out, size_t len) {
    uint32_t st[16];
    uint8_t ks[64];

    chacha20_setup(st, key, counter, nonce);
    while (len) {
        size_t take = len < 64 ? len : 64;
        chacha20_block(st, ks);
        st[12]++;
        for (size_t i = 0; i < take; i++) {
            out[i] = (uint8_t)(in[i] ^ ks[i]);
        }
        in += take;
        out += take;
        len -= take;
    }
    crypto_wipe(st, sizeof(st));
    crypto_wipe(ks, sizeof(ks));
}

/* ------------------------------------------------------------------ */
/* Big-number building blocks (32-bit limbs, least significant first)  */
/* ------------------------------------------------------------------ */

/* hi:lo = a * b, from four 16 x 16 multiplications */
static void mul32(uint32_t a, uint32_t b, uint32_t *hi, uint32_t *lo) {
    uint32_t al = a & 0xFFFF, ah = a >> 16, bl = b & 0xFFFF, bh = b >> 16;
    uint32_t ll = al * bl, lh = al * bh, hl = ah * bl, hh = ah * bh;
    uint32_t mid = (ll >> 16) + (lh & 0xFFFF) + (hl & 0xFFFF);

    *lo = (ll & 0xFFFF) | (mid << 16);
    *hi = hh + (lh >> 16) + (hl >> 16) + (mid >> 16);
}

/* hi:lo = a * b + x + c (cannot overflow 64 bits) */
static void muladd(uint32_t a, uint32_t b, uint32_t x, uint32_t c, uint32_t *hi, uint32_t *lo) {
    uint32_t h, l;

    mul32(a, b, &h, &l);
    l += x;
    h += (l < x);
    l += c;
    h += (l < c);
    *hi = h;
    *lo = l;
}

/* r = a + b over n limbs; returns the carry */
static uint32_t bn_add(uint32_t *r, const uint32_t *a, const uint32_t *b, int n) {
    uint32_t carry = 0;
    for (int i = 0; i < n; i++) {
        uint32_t s = a[i] + carry;
        uint32_t c1 = s < carry;
        uint32_t t = s + b[i];
        carry = c1 | (t < s);
        r[i] = t;
    }
    return carry;
}

/* r = a - b over n limbs; returns the borrow */
static uint32_t bn_sub(uint32_t *r, const uint32_t *a, const uint32_t *b, int n) {
    uint32_t borrow = 0;
    for (int i = 0; i < n; i++) {
        uint32_t d = a[i] - borrow;
        uint32_t b1 = a[i] < borrow;
        uint32_t t = d - b[i];
        borrow = b1 | (d < b[i]);
        r[i] = t;
    }
    return borrow;
}

/* r = which ? a : b, without branching; which is 0 or 1 */
static void bn_select(uint32_t *r, const uint32_t *a, const uint32_t *b, uint32_t which, int n) {
    uint32_t mask = 0u - which;
    for (int i = 0; i < n; i++) {
        r[i] = (a[i] & mask) | (b[i] & ~mask);
    }
}

/* Add the small value v to the n limbs of r; returns the carry */
static uint32_t bn_add_small(uint32_t *r, uint32_t v, int n) {
    for (int i = 0; i < n; i++) {
        uint32_t t = r[i] + v;
        v = t < v;
        r[i] = t;
    }
    return v;
}

static uint32_t bn_sub_small(uint32_t *r, uint32_t v, int n) {
    for (int i = 0; i < n; i++) {
        uint32_t t = r[i] - v;
        v = r[i] < v;
        r[i] = t;
    }
    return v;
}

/* 1 if every limb is zero */
static uint32_t bn_is_zero(const uint32_t *a, int n) {
    uint32_t acc = 0;
    for (int i = 0; i < n; i++) {
        acc |= a[i];
    }
    return acc == 0;
}

/* The product of two numbers of na and nb limbs, into na + nb limbs */
static void bn_mul(uint32_t *r, const uint32_t *a, int na, const uint32_t *b, int nb) {
    uint32_t c0 = 0, c1 = 0, c2 = 0;

    for (int k = 0; k < na + nb - 1; k++) {
        int lo = k - (nb - 1) > 0 ? k - (nb - 1) : 0;
        int hi = k < na - 1 ? k : na - 1;
        for (int i = lo; i <= hi; i++) {
            uint32_t ph, pl;
            mul32(a[i], b[k - i], &ph, &pl);
            c0 += pl;
            uint32_t carry = c0 < pl;
            c1 += ph;
            c2 += c1 < ph;
            c1 += carry;
            c2 += c1 < carry;
        }
        r[k] = c0;
        c0 = c1;
        c1 = c2;
        c2 = 0;
    }
    r[na + nb - 1] = c0;
}

/*
 * The three routines in which nearly all the time of the public-key
 * calculations is spent. These are the portable versions; a port whose
 * processor has something better than 16 x 16 multiplications in C can
 * supply crypto_mul256(), crypto_redc256() and crypto_addmul256() itself,
 * and the additions and subtractions below them (CRYPTO_ASM=1: the M52233
 * port does, with the EMAC unit and the processor's carry flag). The C
 * versions are always compiled, under the _c names, so that a port can
 * check its own against them.
 */

/* r[0..15] = a[0..7] * b[0..7]; r must not be a or b */
void crypto_mul256_c(uint32_t r[16], const uint32_t a[8], const uint32_t b[8]) {
    bn_mul(r, a, 8, b, 8);
}

/* r[0..15] = a[0..7] squared; r must not be a */
void crypto_sqr256_c(uint32_t r[16], const uint32_t a[8]) {
    bn_mul(r, a, 8, a, 8);
}

/*
 * Montgomery reduction for the P-256 prime p = 2^256 - 2^224 + 2^192 +
 * 2^96 - 1, with the same result as crypto_redc256() gives for it, but
 * without a single multiplication.
 *
 * The reduction adds q * p to t, with the 256-bit q chosen so that the low
 * 256 bits of the sum are zero, and takes the high half. For this prime
 *
 *     t + q * p = t + q * 2^256 - q * 2^224 + q * 2^192 + q * 2^96 - q
 *
 * so limb i of the sum is
 *
 *     t[i] + q[i-8] - q[i-7] + q[i-6] + q[i-3] - q[i]      (+ carry)
 *
 * taking q[k] as zero outside 0..7. In limbs 0 to 7 the "- q[i]" has to
 * make the limb zero, which says what q[i] is: the low 32 bits of all the
 * rest. In limbs 8 to 15 there is no q[i] and the low 32 bits are the
 * result. So one pass over the 16 limbs does it, with a carry that can be
 * anything from -1 to 3 and is kept, with the limb, as a signed 64-bit
 * number in two words.
 */
uint32_t crypto_redc_p256_c(uint32_t r[8], const uint32_t t[16]) {
    uint32_t q[8];
    uint32_t lo, hi = 0;        /* hi:lo, two's complement */

    for (int i = 0; i < 16; i++) {
        uint32_t x;

        lo = hi;                                /* what carried from the limb below */
        hi = 0u - (hi >> 31);                   /* with its sign */
        x = t[i];
        lo += x;
        hi += lo < x;
        if (i >= 8) {
            x = q[i - 8];
            lo += x;
            hi += lo < x;
        }
        if (i >= 6 && i <= 13) {
            x = q[i - 6];
            lo += x;
            hi += lo < x;
        }
        if (i >= 3 && i <= 10) {
            x = q[i - 3];
            lo += x;
            hi += lo < x;
        }
        if (i >= 7 && i <= 14) {
            x = q[i - 7];
            hi -= lo < x;
            lo -= x;
        }
        if (i < 8) {
            q[i] = lo;
        } else {
            r[i - 8] = lo;
        }
    }
    crypto_wipe(q, sizeof(q));
    return hi;
}

/* r[0..7] += a[0..7] * v; returns the limb that carries out */
uint32_t crypto_addmul256_c(uint32_t r[8], const uint32_t a[8], uint32_t v) {
    uint32_t c = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t hi, lo;
        muladd(a[i], v, r[i], c, &hi, &lo);
        r[i] = lo;
        c = hi;
    }
    return c;
}

/* Montgomery reduction: r[0..7] = the low 256 bits of (t + q * m) / 2^256,
 * where q is chosen so that the division is exact (m0inv = -1/m mod 2^32);
 * returns the bit above them. For t below m * 2^256 the result, carry
 * included, is below 2m. r must not be t or m. */
uint32_t crypto_redc256_c(uint32_t r[8], const uint32_t t_in[16], const uint32_t m[8],
                          uint32_t m0inv) {
    uint32_t t[17];

    memcpy(t, t_in, 16 * sizeof(uint32_t));
    t[16] = 0;
    for (int i = 0; i < 8; i++) {
        uint32_t q = t[i] * m0inv;
        uint32_t c = 0;
        for (int j = 0; j < 8; j++) {
            uint32_t hi, lo;
            muladd(q, m[j], t[i + j], c, &hi, &lo);
            t[i + j] = lo;
            c = hi;
        }
        for (int k = i + 8; k < 17; k++) {      /* always to the top: no early exit */
            uint32_t lo = t[k] + c;
            c = lo < c;
            t[k] = lo;
        }
    }
    memcpy(r, t + 8, 8 * sizeof(uint32_t));
    return t[16];
}

/* The additions and subtractions that go with them */
uint32_t crypto_add256_c(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    return bn_add(r, a, b, 8);
}

uint32_t crypto_sub256_c(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    return bn_sub(r, a, b, 8);
}

uint32_t crypto_addsmall256_c(uint32_t r[8], uint32_t v) {
    return bn_add_small(r, v, 8);
}

uint32_t crypto_subsmall256_c(uint32_t r[8], uint32_t v) {
    return bn_sub_small(r, v, 8);
}

/* top:r is below 2m: subtract m once if it is not below m */
void crypto_modfix256_c(uint32_t r[8], uint32_t top, const uint32_t m[8]) {
    uint32_t d[8];
    uint32_t borrow = bn_sub(d, r, m, 8);
    bn_select(r, d, r, top | (1u - borrow), 8);
}

/* r += m if yes is 1 */
void crypto_addif256_c(uint32_t r[8], const uint32_t m[8], uint32_t yes) {
    uint32_t t[8];
    bn_add(t, r, m, 8);
    bn_select(r, t, r, yes, 8);
}

#if !CRYPTO_ASM
uint32_t crypto_add256(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    return crypto_add256_c(r, a, b);
}
uint32_t crypto_sub256(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    return crypto_sub256_c(r, a, b);
}
uint32_t crypto_addsmall256(uint32_t r[8], uint32_t v) {
    return crypto_addsmall256_c(r, v);
}
uint32_t crypto_subsmall256(uint32_t r[8], uint32_t v) {
    return crypto_subsmall256_c(r, v);
}
void crypto_modfix256(uint32_t r[8], uint32_t top, const uint32_t m[8]) {
    crypto_modfix256_c(r, top, m);
}
void crypto_addif256(uint32_t r[8], const uint32_t m[8], uint32_t yes) {
    crypto_addif256_c(r, m, yes);
}
void crypto_mul256(uint32_t r[16], const uint32_t a[8], const uint32_t b[8]) {
    crypto_mul256_c(r, a, b);
}
void crypto_sqr256(uint32_t r[16], const uint32_t a[8]) {
    crypto_sqr256_c(r, a);
}
uint32_t crypto_redc_p256(uint32_t r[8], const uint32_t t[16]) {
    return crypto_redc_p256_c(r, t);
}
uint32_t crypto_addmul256(uint32_t r[8], const uint32_t a[8], uint32_t v) {
    return crypto_addmul256_c(r, a, v);
}
uint32_t crypto_redc256(uint32_t r[8], const uint32_t t[16], const uint32_t m[8], uint32_t m0inv) {
    return crypto_redc256_c(r, t, m, m0inv);
}
#endif

static void bn_from_be(uint32_t r[8], const uint8_t in[32]) {
    for (int i = 0; i < 8; i++) {
        r[i] = load_be32(in + 28 - 4 * i);
    }
}

static void bn_to_be(uint8_t out[32], const uint32_t a[8]) {
    for (int i = 0; i < 8; i++) {
        store_be32(out + 28 - 4 * i, a[i]);
    }
}

/* ------------------------------------------------------------------ */
/* Poly1305                                                            */
/* ------------------------------------------------------------------ */

void poly1305_init(struct poly1305 *p, const uint8_t key[32]) {
    p->r[0] = load_le32(key) & 0x0fffffff;
    p->r[1] = load_le32(key + 4) & 0x0ffffffc;
    p->r[2] = load_le32(key + 8) & 0x0ffffffc;
    p->r[3] = load_le32(key + 12) & 0x0ffffffc;
    for (int i = 0; i < 4; i++) {
        p->s[i] = load_le32(key + 16 + 4 * i);
    }
    memset(p->h, 0, sizeof(p->h));
    p->fill = 0;
}

/* h = (h + block + hibit * 2^128) * r  mod 2^130 - 5, not fully reduced:
 * h stays below 2^131 */
static void poly1305_block(struct poly1305 *p, const uint8_t block[16], uint32_t hibit) {
    uint32_t m[4], d[9], t[5], u[5];

    for (int i = 0; i < 4; i++) {
        m[i] = load_le32(block + 4 * i);
    }
    p->h[4] += hibit + bn_add(p->h, p->h, m, 4);

    bn_mul(d, p->h, 5, p->r, 4);

    /* d = low + 2^130 * high, and 2^130 = 5 (mod p), so h = low + 5 * high.
     * 5 * high is taken as 4 * high (d >> 128 with its two lowest bits
     * cleared) plus high (d >> 130). */
    for (int i = 0; i < 5; i++) {
        t[i] = d[4 + i];
    }
    for (int i = 0; i < 4; i++) {
        u[i] = (t[i] >> 2) | (t[i + 1] << 30);
    }
    u[4] = t[4] >> 2;
    uint32_t low4 = t[0] & 3;
    t[0] &= ~(uint32_t)3;

    p->h[0] = d[0]; p->h[1] = d[1]; p->h[2] = d[2]; p->h[3] = d[3];
    p->h[4] = low4;
    bn_add(p->h, p->h, t, 5);
    bn_add(p->h, p->h, u, 5);
}

void poly1305_update(struct poly1305 *p, const void *data, size_t len) {
    const uint8_t *in = data;

    while (len) {
        size_t take = 16u - p->fill;
        if (take > len) {
            take = len;
        }
        memcpy(p->block + p->fill, in, take);
        p->fill = (uint8_t)(p->fill + take);
        in += take;
        len -= take;
        if (p->fill == 16) {
            poly1305_block(p, p->block, 1);
            p->fill = 0;
        }
    }
}

void poly1305_final(struct poly1305 *p, uint8_t tag[16]) {
    uint32_t g[5];

    if (p->fill) {
        /* the last, short block: a 1 byte after it, then zeros */
        p->block[p->fill] = 1;
        memset(p->block + p->fill + 1, 0, 15u - p->fill);
        poly1305_block(p, p->block, 0);
    }

    /* Reduce h fully: fold what is above bit 130 back in (twice: the first
     * fold can carry into bit 130 again), then subtract p if h >= p */
    for (int pass = 0; pass < 2; pass++) {
        uint32_t over = p->h[4] >> 2;
        p->h[4] &= 3;
        bn_add_small(p->h, over * 5, 5);
    }
    memcpy(g, p->h, sizeof(g));
    bn_add_small(g, 5, 5);              /* g = h + 5; bit 130 set means h >= p */
    uint32_t ge = g[4] >> 2;
    g[4] &= 3;
    bn_select(p->h, g, p->h, ge, 5);

    bn_add(p->h, p->h, p->s, 4);        /* tag = (h + s) mod 2^128 */
    for (int i = 0; i < 4; i++) {
        store_le32(tag + 4 * i, p->h[i]);
    }
    crypto_wipe(p, sizeof(*p));
}

/* ------------------------------------------------------------------ */
/* ChaCha20-Poly1305 (RFC 8439)                                        */
/* ------------------------------------------------------------------ */

static void aead_tag(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad,
                     size_t aadlen, const uint8_t *ct, size_t len, uint8_t tag[16]) {
    static const uint8_t zeros[16] = {0};
    uint8_t polykey[64], lengths[16];
    struct poly1305 p;

    /* the one-time Poly1305 key is the start of key stream block 0 */
    memset(polykey, 0, sizeof(polykey));
    chacha20_xor(key, 0, nonce, polykey, polykey, sizeof(polykey));
    poly1305_init(&p, polykey);
    crypto_wipe(polykey, sizeof(polykey));

    poly1305_update(&p, aad, aadlen);
    poly1305_update(&p, zeros, (16u - (aadlen & 15)) & 15);
    poly1305_update(&p, ct, len);
    poly1305_update(&p, zeros, (16u - (len & 15)) & 15);
    memset(lengths, 0, sizeof(lengths));
    store_le32(lengths, (uint32_t)aadlen);
    store_le32(lengths + 8, (uint32_t)len);
    poly1305_update(&p, lengths, 16);
    poly1305_final(&p, tag);
}

void aead_seal(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
               const uint8_t *in, uint8_t *out, size_t len, uint8_t tag[16]) {
    chacha20_xor(key, 1, nonce, in, out, len);
    aead_tag(key, nonce, aad, aadlen, out, len, tag);
}

int aead_open(const uint8_t key[32], const uint8_t nonce[12], const uint8_t *aad, size_t aadlen,
              const uint8_t *in, uint8_t *out, size_t len, const uint8_t tag[16]) {
    uint8_t expect[16];

    aead_tag(key, nonce, aad, aadlen, in, len, expect);
    if (!crypto_equal(expect, tag, 16)) {
        return -1;
    }
    chacha20_xor(key, 1, nonce, in, out, len);
    return 0;
}

/* ------------------------------------------------------------------ */
/* X25519: arithmetic modulo 2^255 - 19                                */
/* ------------------------------------------------------------------ */

/* Field elements are 8 limbs holding any value below 2^256; they are
 * brought into the range below the prime only at the very end.
 * 2^256 = 38 (mod p), so whatever overflows is folded back in times 38. */

static void fe_add(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t c = crypto_add256(r, a, b);
    c = crypto_addsmall256(r, c * 38);
    crypto_addsmall256(r, c * 38);
}

static void fe_sub(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t c = crypto_sub256(r, a, b);
    c = crypto_subsmall256(r, c * 38);
    crypto_subsmall256(r, c * 38);
}

static void fe_fold(uint32_t r[8], const uint32_t *high, uint32_t extra) {
    /* r += 38 * (high[0..7] + extra * 2^256), with carries folded in */
    uint32_t c = crypto_addmul256(r, high, 38);
    c = crypto_addsmall256(r, (c + extra * 38) * 38);
    crypto_addsmall256(r, c * 38);
}

static void fe_mul(uint32_t r[8], const uint32_t a[8], const uint32_t b[8]) {
    uint32_t t[16];

    if (a == b) {               /* which numbers, not what they are: no secret in this */
        crypto_sqr256(t, a);
    } else {
        crypto_mul256(t, a, b);
    }
    memcpy(r, t, 8 * sizeof(uint32_t));
    fe_fold(r, t + 8, 0);
}

static void fe_mul_small(uint32_t r[8], const uint32_t a[8], uint32_t v) {
    uint32_t t[8];
    memset(t, 0, sizeof(t));
    uint32_t c = crypto_addmul256(t, a, v);
    memcpy(r, t, sizeof(t));
    c = crypto_addsmall256(r, c * 38);  /* c < v, so c * 38 fits for v < 2^26 */
    crypto_addsmall256(r, c * 38);
}

/* Swap a and b if swap is 1, without branching */
static void fe_cswap(uint32_t a[8], uint32_t b[8], uint32_t swap) {
    uint32_t mask = 0u - swap;
    for (int i = 0; i < 8; i++) {
        uint32_t t = (a[i] ^ b[i]) & mask;
        a[i] ^= t;
        b[i] ^= t;
    }
}

/* Bring a into the range 0 .. p-1 */
static void fe_canon(uint32_t a[8]) {
    uint32_t t[8];

    for (int pass = 0; pass < 2; pass++) {
        uint32_t top = a[7] >> 31;      /* 2^255 = 19 (mod p) */
        a[7] &= 0x7fffffff;
        bn_add_small(a, top * 19, 8);
    }
    /* now a < 2^255; a >= p exactly when a + 19 reaches 2^255 */
    memcpy(t, a, sizeof(t));
    bn_add_small(t, 19, 8);
    uint32_t ge = t[7] >> 31;
    t[7] &= 0x7fffffff;
    bn_select(a, t, a, ge, 8);
}

const uint8_t X25519_BASE[32] = {9};

enum { XJ_LADDER = 0, XJ_INVERT, XJ_DONE };

#define X25519_LADDER_STEPS 4   /* per call of x25519_step(): about 9 ms at 60 MHz in C, 2 ms with the EMAC */
#define X25519_INVERT_STEPS 16  /* ... about 7 ms */

void x25519_begin(struct x25519_job *j, const uint8_t scalar[32], const uint8_t point[32]) {
    memcpy(j->k, scalar, 32);
    j->k[0] &= 248;
    j->k[31] &= 127;
    j->k[31] |= 64;

    for (int i = 0; i < 8; i++) {
        j->x1[i] = load_le32(point + 4 * i);
    }
    j->x1[7] &= 0x7fffffff;             /* the top bit of the point is ignored */
    memset(j->x2, 0, sizeof(j->x2)); j->x2[0] = 1;
    memset(j->z2, 0, sizeof(j->z2));
    memcpy(j->x3, j->x1, sizeof(j->x3));
    memset(j->z3, 0, sizeof(j->z3)); j->z3[0] = 1;
    j->swap = 0;
    j->bit = 254;
    j->phase = XJ_LADDER;
}

/* One step of the Montgomery ladder (RFC 7748, section 5) */
static void x25519_ladder_step(struct x25519_job *j) {
    uint32_t a[8], aa[8], b[8], bb[8], e[8], c[8], d[8], da[8], cb[8];
    int t = j->bit;
    uint32_t kt = (uint32_t)(j->k[t >> 3] >> (t & 7)) & 1;

    fe_cswap(j->x2, j->x3, j->swap ^ kt);
    fe_cswap(j->z2, j->z3, j->swap ^ kt);
    j->swap = (uint8_t)kt;

    fe_add(a, j->x2, j->z2);
    fe_mul(aa, a, a);
    fe_sub(b, j->x2, j->z2);
    fe_mul(bb, b, b);
    fe_sub(e, aa, bb);
    fe_add(c, j->x3, j->z3);
    fe_sub(d, j->x3, j->z3);
    fe_mul(da, d, a);
    fe_mul(cb, c, b);
    fe_add(j->x3, da, cb);
    fe_mul(j->x3, j->x3, j->x3);
    fe_sub(j->z3, da, cb);
    fe_mul(j->z3, j->z3, j->z3);
    fe_mul(j->z3, j->z3, j->x1);
    fe_mul(j->x2, aa, bb);
    fe_mul_small(j->z2, e, 121665);
    fe_add(j->z2, j->z2, aa);
    fe_mul(j->z2, j->z2, e);

    crypto_wipe(a, sizeof(a)); crypto_wipe(aa, sizeof(aa));
    crypto_wipe(b, sizeof(b)); crypto_wipe(bb, sizeof(bb));
    crypto_wipe(e, sizeof(e)); crypto_wipe(c, sizeof(c)); crypto_wipe(d, sizeof(d));
    crypto_wipe(da, sizeof(da)); crypto_wipe(cb, sizeof(cb));
}

int x25519_step(struct x25519_job *j) {
    if (j->phase == XJ_LADDER) {
        for (int i = 0; i < X25519_LADDER_STEPS && j->bit >= 0; i++) {
            x25519_ladder_step(j);
            j->bit--;
        }
        if (j->bit < 0) {
            fe_cswap(j->x2, j->x3, j->swap);
            fe_cswap(j->z2, j->z3, j->swap);
            /* Next: 1/z2 = z2^(p-2), accumulated in x3. The exponent is
             * public, 2^255 - 21: every bit set except bits 2 and 4. */
            memcpy(j->x3, j->z2, sizeof(j->x3));        /* its top bit, 254 */
            j->bit = 253;
            j->phase = XJ_INVERT;
        }
        return 0;
    }
    if (j->phase == XJ_INVERT) {
        for (int i = 0; i < X25519_INVERT_STEPS && j->bit >= 0; i++) {
            fe_mul(j->x3, j->x3, j->x3);
            if (j->bit != 2 && j->bit != 4) {
                fe_mul(j->x3, j->x3, j->z2);
            }
            j->bit--;
        }
        if (j->bit < 0) {
            fe_mul(j->x2, j->x2, j->x3);
            fe_canon(j->x2);
            j->phase = XJ_DONE;
            return 1;
        }
        return 0;
    }
    return 1;
}

int x25519_result(struct x25519_job *j, uint8_t out[32]) {
    for (int i = 0; i < 8; i++) {
        store_le32(out + 4 * i, j->x2[i]);
    }
    uint32_t zero = bn_is_zero(j->x2, 8);
    crypto_wipe(j, sizeof(*j));
    return zero ? -1 : 0;
}

int x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]) {
    struct x25519_job j;

    x25519_begin(&j, scalar, point);
    while (!x25519_step(&j)) {
    }
    return x25519_result(&j, out);
}

void x25519_public(uint8_t out[32], const uint8_t scalar[32]) {
    x25519(out, scalar, X25519_BASE);
}

/* ------------------------------------------------------------------ */
/* P-256: Montgomery arithmetic modulo the field prime and the order   */
/* ------------------------------------------------------------------ */

static const uint32_t P256_P[8] = {0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
                                   0x00000000, 0x00000000, 0x00000001, 0xffffffff};
static const uint32_t P256_N[8] = {0xfc632551, 0xf3b9cac2, 0xa7179e84, 0xbce6faad,
                                   0xffffffff, 0xffffffff, 0x00000000, 0xffffffff};
static const uint32_t P256_GX[8] = {0xd898c296, 0xf4a13945, 0x2deb33a0, 0x77037d81,
                                    0x63a440f2, 0xf8bce6e5, 0xe12c4247, 0x6b17d1f2};
static const uint32_t P256_GY[8] = {0x37bf51f5, 0xcbb64068, 0x6b315ece, 0x2bce3357,
                                    0x7c0f9e16, 0x8ee7eb4a, 0xfe1a7f9b, 0x4fe342e2};

/* struct p256_modulus (see crypto.h) is a modulus with what Montgomery
 * multiplication needs to know about it: m0inv = -1/m mod 2^32; one =
 * 2^256 mod m, the number 1 in Montgomery form; rr = 2^512 mod m, which
 * converts into Montgomery form. */
#define modulus p256_modulus

/* r = a + b mod m, for a and b below m */
static void mod_add(uint32_t r[8], const uint32_t a[8], const uint32_t b[8], const uint32_t *m) {
    uint32_t carry = crypto_add256(r, a, b);
    crypto_modfix256(r, carry, m);
}

/* r = a - b mod m, for a and b below m */
static void mod_sub(uint32_t r[8], const uint32_t a[8], const uint32_t b[8], const uint32_t *m) {
    uint32_t borrow = crypto_sub256(r, a, b);
    crypto_addif256(r, m, borrow);
}

/* r = a * b / 2^256 mod m (Montgomery multiplication), for a and b below m */
static void mont_mul(uint32_t r[8], const uint32_t a[8], const uint32_t b[8],
                     const struct modulus *mod) {
    uint32_t t[16];

    if (a == b) {               /* which numbers, not what they are: no secret in this */
        crypto_sqr256(t, a);
    } else {
        crypto_mul256(t, a, b);
    }
    /* a and b are done with here, so r may be either */
    uint32_t top = mod->m == P256_P ? crypto_redc_p256(r, t)
                                    : crypto_redc256(r, t, mod->m, mod->m0inv);
    /* the result is below 2m: subtract m once if it is not below m */
    crypto_modfix256(r, top, mod->m);
}

static void modulus_init(struct modulus *mod, const uint32_t *m) {
    /* -1/m mod 2^32 by Newton's iteration (m is odd) */
    uint32_t x = m[0];
    for (int i = 0; i < 5; i++) {
        x *= 2u - m[0] * x;
    }
    mod->m = m;
    mod->m0inv = 0u - x;

    /* 2^256 mod m and 2^512 mod m by doubling */
    memset(mod->rr, 0, sizeof(mod->rr));
    mod->rr[0] = 1;
    for (int i = 0; i < 512; i++) {
        mod_add(mod->rr, mod->rr, mod->rr, m);
        if (i == 255) {
            memcpy(mod->one, mod->rr, sizeof(mod->one));
        }
    }
}

static void mont_to(uint32_t r[8], const uint32_t a[8], const struct modulus *mod) {
    mont_mul(r, a, mod->rr, mod);
}

static void mont_from(uint32_t r[8], const uint32_t a[8], const struct modulus *mod) {
    static const uint32_t one[8] = {1};
    mont_mul(r, a, one, mod);
}

/*
 * Inversion, r = 1/a = a^(m-2) in Montgomery form, is done a few bits of
 * the (public) exponent at a time: acc starts as 1 and for each bit, from
 * bit 255 down, is squared and then multiplied by a if the bit is set.
 */
#define INVERT_STEPS 16         /* per call: about 10 ms at 60 MHz */

/* Returns 1 when the last bit has been done */
static int mont_invert_steps(uint32_t acc[8], const uint32_t a[8], int16_t *bit,
                             const struct modulus *mod) {
    static const uint32_t two[8] = {2};
    uint32_t e[8];

    bn_sub(e, mod->m, two, 8);
    for (int i = 0; i < INVERT_STEPS && *bit >= 0; i++) {
        mont_mul(acc, acc, acc, mod);
        if ((e[*bit >> 5] >> (*bit & 31)) & 1) {
            mont_mul(acc, acc, a, mod);
        }
        (*bit)--;
    }
    return *bit < 0;
}

/* ------------------------------------------------------------------ */
/* P-256: points and multiplication of the base point                  */
/* ------------------------------------------------------------------ */

/* struct p256_point (see crypto.h) is a point in Jacobian coordinates
 * (x = X/Z^2, y = Y/Z^3), in Montgomery form */

/* p = 2p (the curve has a = -3) */
static void p256_double(struct p256_point *p, const struct modulus *fp) {
    uint32_t delta[8], gamma[8], beta[8], alpha[8], t1[8], t2[8];
    const uint32_t *m = fp->m;

    mont_mul(delta, p->z, p->z, fp);
    mont_mul(gamma, p->y, p->y, fp);
    mont_mul(beta, p->x, gamma, fp);
    mod_sub(t1, p->x, delta, m);
    mod_add(t2, p->x, delta, m);
    mont_mul(alpha, t1, t2, fp);
    mod_add(t1, alpha, alpha, m);
    mod_add(alpha, t1, alpha, m);           /* alpha = 3 (X - delta)(X + delta) */

    mod_add(t1, p->y, p->z, m);
    mont_mul(t1, t1, t1, fp);
    mod_sub(t1, t1, gamma, m);
    mod_sub(p->z, t1, delta, m);            /* Z3 = (Y + Z)^2 - gamma - delta */

    mod_add(t1, beta, beta, m);
    mod_add(t1, t1, t1, m);                 /* 4 beta */
    mod_add(t2, t1, t1, m);                 /* 8 beta */
    mont_mul(p->x, alpha, alpha, fp);
    mod_sub(p->x, p->x, t2, m);             /* X3 = alpha^2 - 8 beta */

    mod_sub(t1, t1, p->x, m);
    mont_mul(t1, alpha, t1, fp);
    mont_mul(t2, gamma, gamma, fp);
    mod_add(t2, t2, t2, m);
    mod_add(t2, t2, t2, m);
    mod_add(t2, t2, t2, m);                 /* 8 gamma^2 */
    mod_sub(p->y, t1, t2, m);               /* Y3 = alpha (4 beta - X3) - 8 gamma^2 */
}

/* r = p + (gx, gy), the second point affine. Not valid if p is that point,
 * its negative, or the point at infinity; the caller sees to that. */
static void p256_add_affine(struct p256_point *r, const struct p256_point *p, const uint32_t gx[8],
                            const uint32_t gy[8], const struct modulus *fp) {
    uint32_t zz[8], u2[8], s2[8], h[8], hh[8], hhh[8], v[8], rr[8], t[8];
    const uint32_t *m = fp->m;

    mont_mul(zz, p->z, p->z, fp);
    mont_mul(u2, gx, zz, fp);
    mont_mul(s2, p->z, zz, fp);
    mont_mul(s2, gy, s2, fp);
    mod_sub(h, u2, p->x, m);
    mod_sub(rr, s2, p->y, m);
    mont_mul(hh, h, h, fp);
    mont_mul(hhh, h, hh, fp);
    mont_mul(v, p->x, hh, fp);

    mont_mul(t, rr, rr, fp);
    mod_sub(t, t, hhh, m);
    mod_sub(t, t, v, m);
    mod_sub(t, t, v, m);                    /* X3 = r^2 - H^3 - 2V */
    mod_sub(v, v, t, m);
    mont_mul(v, rr, v, fp);
    mont_mul(hhh, p->y, hhh, fp);
    mod_sub(r->y, v, hhh, m);               /* Y3 = r (V - X3) - Y1 H^3 */
    mont_mul(r->z, p->z, h, fp);            /* Z3 = Z1 H */
    memcpy(r->x, t, sizeof(t));
}

/*
 * k * G for 6 <= k <= n - 6.
 *
 * k is first made exactly 257 bits long by adding the group order n once
 * or twice, which does not change the result. Then every step doubles the
 * running point, adds G, and keeps the sum or not according to the bit:
 * the same work for every k.
 *
 * The simple addition formula used is wrong if the running point is G, -G
 * or the point at infinity when G is added. The running point after a
 * doubling is 2m G, where m is the number formed by the bits used so far.
 * 2m is 0, 1 or -1 modulo n only for m = (n-1)/2, (n+1)/2 or n, which the
 * leading bits of the lengthened k form only for k within 5 of a multiple
 * of n. Those few values are excluded; a signature nonce is one of them
 * with a probability of about 2^-252.
 */
enum { PM_MUL = 0, PM_INVERT, PM_DONE };

/* 1 if 6 <= k <= n - 6 */
static uint32_t p256_scalar_ok(const uint32_t k[8]) {
    static const uint32_t six[8] = {6};
    uint32_t t[8], limit[8];

    uint32_t below = bn_sub(t, k, six, 8);          /* borrow: k < 6 */
    bn_sub(limit, P256_N, six, 8);
    uint32_t above = bn_sub(t, limit, k, 8);        /* borrow: k > n - 6 */
    return 1u - (below | above);
}

static void p256_mul_begin(struct p256_mul_job *j, const uint32_t k[8]) {
    uint32_t k2[9], n9[9];

    modulus_init(&j->fp, P256_P);

    memcpy(n9, P256_N, sizeof(P256_N));
    n9[8] = 0;
    memcpy(j->k, k, 8 * sizeof(uint32_t));
    j->k[8] = 0;
    bn_add(j->k, j->k, n9, 9);
    bn_add(k2, j->k, n9, 9);
    bn_select(j->k, j->k, k2, j->k[8] & 1, 9);      /* whichever has bit 256 set */

    mont_to(j->gx, P256_GX, &j->fp);
    mont_to(j->gy, P256_GY, &j->fp);
    memcpy(j->r.x, j->gx, sizeof(j->gx));           /* bit 256: the point starts as G */
    memcpy(j->r.y, j->gy, sizeof(j->gy));
    memcpy(j->r.z, j->fp.one, sizeof(j->r.z));
    j->bit = 255;
    j->phase = PM_MUL;
    crypto_wipe(k2, sizeof(k2));
}

/* Returns 1 when the multiplication is finished */
static int p256_mul_step(struct p256_mul_job *j) {
    if (j->phase == PM_MUL) {
        /* one bit per call: about 9 ms at 60 MHz */
        struct p256_point t;
        uint32_t kb = (j->k[j->bit >> 5] >> (j->bit & 31)) & 1;

        p256_double(&j->r, &j->fp);
        p256_add_affine(&t, &j->r, j->gx, j->gy, &j->fp);
        bn_select(j->r.x, t.x, j->r.x, kb, 8);
        bn_select(j->r.y, t.y, j->r.y, kb, 8);
        bn_select(j->r.z, t.z, j->r.z, kb, 8);
        crypto_wipe(&t, sizeof(t));
        if (--j->bit < 0) {
            /* next: 1/Z, to turn the result into ordinary coordinates */
            memcpy(j->acc, j->fp.one, sizeof(j->acc));
            j->bit = 255;
            j->phase = PM_INVERT;
        }
        return 0;
    }
    if (j->phase == PM_INVERT) {
        if (mont_invert_steps(j->acc, j->r.z, &j->bit, &j->fp)) {
            j->phase = PM_DONE;
            return 1;
        }
        return 0;
    }
    return 1;
}

/* The finished product in ordinary (not Montgomery) form; y may be NULL */
static void p256_mul_result(struct p256_mul_job *j, uint32_t x[8], uint32_t y[8]) {
    uint32_t zi2[8];

    mont_mul(zi2, j->acc, j->acc, &j->fp);
    mont_mul(x, j->r.x, zi2, &j->fp);
    mont_from(x, x, &j->fp);
    if (y) {
        mont_mul(zi2, zi2, j->acc, &j->fp);
        mont_mul(y, j->r.y, zi2, &j->fp);
        mont_from(y, y, &j->fp);
    }
    crypto_wipe(j, sizeof(*j));
}

int p256_public(const uint8_t d[32], uint8_t x[32], uint8_t y[32]) {
    struct p256_mul_job j;
    uint32_t k[8], px[8], py[8];

    bn_from_be(k, d);
    if (!p256_scalar_ok(k)) {
        return -1;
    }
    p256_mul_begin(&j, k);
    while (!p256_mul_step(&j)) {
    }
    p256_mul_result(&j, px, py);
    bn_to_be(x, px);
    bn_to_be(y, py);
    crypto_wipe(k, sizeof(k));
    return 0;
}

/* ------------------------------------------------------------------ */
/* ECDSA signing                                                       */
/* ------------------------------------------------------------------ */

enum { EJ_MUL = 0, EJ_INVERT, EJ_DONE, EJ_FAILED };

/* The nonce generator of RFC 6979, section 3.2: one of its HMAC steps */
static void rfc6979_step(struct ecdsa_job *j, const uint8_t *mark, const uint8_t *x,
                         const uint8_t *h) {
    struct hmac_sha256 hm;

    hmac_init(&hm, j->gen_k, 32);
    hmac_update(&hm, j->gen_v, 32);
    if (mark) {
        hmac_update(&hm, mark, 1);
        if (x) {
            hmac_update(&hm, x, 32);
            hmac_update(&hm, h, 32);
        }
    }
    hmac_final(&hm, mark ? j->gen_k : j->gen_v);
    if (mark) {
        hmac_sha256(j->gen_k, 32, j->gen_v, 32, j->gen_v);
    }
}

/* Take nonce candidates until one is usable, and begin multiplying with it.
 * Returns 0, or -1 if (absurdly) none was found. */
static int ecdsa_next_nonce(struct ecdsa_job *j) {
    static const uint8_t mark0 = 0;

    while (j->attempts < 64) {
        if (j->attempts++ > 0) {
            rfc6979_step(j, &mark0, NULL, NULL);    /* the previous candidate was no good */
        }
        rfc6979_step(j, NULL, NULL, NULL);
        bn_from_be(j->k, j->gen_v);
        if (p256_scalar_ok(j->k)) {
            p256_mul_begin(&j->mul, j->k);
            j->phase = EJ_MUL;
            return 0;
        }
    }
    j->phase = EJ_FAILED;
    return -1;
}

int ecdsa_p256_begin(struct ecdsa_job *j, const uint8_t d[32], const uint8_t hash[32]) {
    static const uint8_t mark0 = 0, mark1 = 1;
    uint32_t t[8];
    uint8_t zb[32];

    bn_from_be(j->d, d);
    if (!p256_scalar_ok(j->d)) {
        crypto_wipe(j, sizeof(*j));
        j->phase = EJ_FAILED;
        return -1;
    }
    modulus_init(&j->fn, P256_N);

    /* the hash as a number modulo the order (it is below 2n) */
    bn_from_be(j->z, hash);
    uint32_t borrow = bn_sub(t, j->z, P256_N, 8);
    bn_select(j->z, t, j->z, 1u - borrow, 8);
    bn_to_be(zb, j->z);

    memset(j->gen_v, 0x01, 32);
    memset(j->gen_k, 0x00, 32);
    rfc6979_step(j, &mark0, d, zb);
    rfc6979_step(j, &mark1, d, zb);
    j->attempts = 0;
    return ecdsa_next_nonce(j);
}

int ecdsa_p256_step(struct ecdsa_job *j) {
    uint32_t x[8], t[8];

    switch (j->phase) {
        case EJ_MUL:
            if (p256_mul_step(&j->mul)) {
                p256_mul_result(&j->mul, x, NULL);
                /* r = x mod n (x is below 2n) */
                uint32_t borrow = bn_sub(t, x, P256_N, 8);
                bn_select(j->r, t, x, 1u - borrow, 8);
                /* next: 1/k modulo n */
                mont_to(j->k, j->k, &j->fn);
                memcpy(j->acc, j->fn.one, sizeof(j->acc));
                j->bit = 255;
                j->phase = EJ_INVERT;
            }
            return 0;

        case EJ_INVERT:
            if (mont_invert_steps(j->acc, j->k, &j->bit, &j->fn)) {
                /* s = (z + r d) / k mod n */
                uint32_t rm[8], dm[8], zm[8];
                mont_to(rm, j->r, &j->fn);
                mont_to(dm, j->d, &j->fn);
                mont_to(zm, j->z, &j->fn);
                mont_mul(j->s, rm, dm, &j->fn);
                mod_add(j->s, j->s, zm, P256_N);
                mont_mul(j->s, j->s, j->acc, &j->fn);
                mont_from(j->s, j->s, &j->fn);
                crypto_wipe(dm, sizeof(dm));
                if (bn_is_zero(j->r, 8) || bn_is_zero(j->s, 8)) {
                    return ecdsa_next_nonce(j) == 0 ? 0 : -1;
                }
                j->phase = EJ_DONE;
                return 1;
            }
            return 0;

        case EJ_DONE:
            return 1;

        default:
            return -1;
    }
}

void ecdsa_p256_result(struct ecdsa_job *j, uint8_t r[32], uint8_t s[32]) {
    bn_to_be(r, j->r);
    bn_to_be(s, j->s);
    crypto_wipe(j, sizeof(*j));
}

int ecdsa_p256_sign(const uint8_t d[32], const uint8_t hash[32], uint8_t r[32], uint8_t s[32]) {
    struct ecdsa_job j;
    int state;

    if (ecdsa_p256_begin(&j, d, hash) != 0) {
        return -1;
    }
    while ((state = ecdsa_p256_step(&j)) == 0) {
    }
    if (state < 0) {
        crypto_wipe(&j, sizeof(j));
        return -1;
    }
    ecdsa_p256_result(&j, r, s);
    return 0;
}
