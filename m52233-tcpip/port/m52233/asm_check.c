/*
 * Compares the assembly routines of emac_mul.S and bn_addsub.S with the C
 * versions in stack/crypto.c, number for number: with numbers made of the
 * extreme limbs in every combination a generator comes up with, and with
 * random ones. Run by the benchmark firmware, on the chip.
 *
 * The square and the P-256 reduction are compared with the general C
 * product and reduction, not with their own C versions, so on a PC
 * (tests/test_bignum.c) the same code checks those C versions.
 */
#include <stdint.h>
#include <string.h>
#include "crypto.h"
#include "asm_check.h"

static uint32_t g_seed;

static uint32_t rnd(void) {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed;
}

/* A limb that is random or, more often than chance would have it, one of
 * the values at which carries and the accumulators' upper bits matter */
static uint32_t limb(unsigned style) {
    static const uint32_t extreme[8] = {0x00000000, 0xFFFFFFFF, 0x0000FFFF, 0xFFFF0000,
                                        0x00000001, 0x80000000, 0x7FFFFFFF, 0xFFFFFFFE};
    if (style == 0) {
        return rnd();
    }
    if (style == 1) {
        return 0xFFFFFFFF;
    }
    return (rnd() & 3) ? extreme[rnd() & 7] : rnd();
}

static void number(uint32_t *n, int limbs, unsigned style) {
    for (int i = 0; i < limbs; i++) {
        n[i] = limb(style);
    }
}

unsigned asm_check(unsigned rounds, uint32_t seed, struct asm_check_result *res) {
    uint32_t a[8], b[8], m[8], t[16], p1[16], p2[16], r1[8], r2[8];
    unsigned bad = 0;

    g_seed = seed ? seed : 1;
    memset(res, 0, sizeof(*res));
    for (unsigned n = 0; n < rounds; n++) {
        unsigned style = n < 4 ? 1 : n % 3;     /* the first rounds: all ones */

        /* the product */
        number(a, 8, style);
        number(b, 8, n < 2 ? 1 : (n >> 2) % 3);
        crypto_mul256_c(p1, a, b);
        memset(p2, 0xA5, sizeof(p2));
        crypto_mul256(p2, a, b);
        if (memcmp(p1, p2, sizeof(p1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 1;
            }
            res->bad_mul++;
            bad++;
        }

        /* r += a * v */
        uint32_t v = n < 4 ? 0xFFFFFFFF : (n & 1) ? limb(2) : (n & 2) ? 38 : rnd();
        number(r1, 8, n < 3 ? 1 : (n >> 1) % 3);
        memcpy(r2, r1, sizeof(r1));
        uint32_t c1 = crypto_addmul256_c(r1, a, v);
        uint32_t c2 = crypto_addmul256(r2, a, v);
        if (c1 != c2 || memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 2;
            }
            res->bad_addmul++;
            bad++;
        }

        /* the reduction, for any odd modulus and any 512-bit number */
        number(m, 8, style);
        m[0] |= 1;
        number(t, 16, n < 4 ? 1 : (n >> 3) % 3);
        uint32_t inv = m[0];
        for (int i = 0; i < 5; i++) {
            inv *= 2u - m[0] * inv;
        }
        c1 = crypto_redc256_c(r1, t, m, 0u - inv);
        memset(r2, 0xA5, sizeof(r2));
        c2 = crypto_redc256(r2, t, m, 0u - inv);
        if (c1 != c2 || memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 3;
            }
            res->bad_redc++;
            bad++;
        }
        /* a + b and a - b, into a third number and in place */
        number(a, 8, (n >> 1) % 3);
        number(b, 8, n < 4 ? 1 : (n >> 3) % 3);
        if ((n & 15) == 5) {
            memcpy(b, a, sizeof(a));            /* equal numbers: a - b = 0 */
        }
        int sub = (int)(n & 1);
        c1 = sub ? crypto_sub256_c(r1, a, b) : crypto_add256_c(r1, a, b);
        memcpy(r2, (n & 2) ? a : b, sizeof(r2));
        if (n & 4) {
            memset(p2, 0xA5, 32);
            c2 = sub ? crypto_sub256(p2, a, b) : crypto_add256(p2, a, b);
            memcpy(r2, p2, sizeof(r2));
        } else if (n & 2) {
            c2 = sub ? crypto_sub256(r2, r2, b) : crypto_add256(r2, r2, b);    /* r is a */
        } else {
            c2 = sub ? crypto_sub256(r2, a, r2) : crypto_add256(r2, a, r2);    /* r is b */
        }
        if (c1 != c2 || memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 4;
            }
            res->bad_addsub++;
            bad++;
        }

        /* r += v and r -= v */
        v = (n & 3) == 0 ? 38 * 39 : limb(2);
        number(r1, 8, n < 6 ? 1 : (n >> 2) % 3);
        if ((n & 7) == 3) {
            memset(r1, 0, sizeof(r1));          /* the borrow runs to the top */
        }
        memcpy(r2, r1, sizeof(r1));
        c1 = sub ? crypto_subsmall256_c(r1, v) : crypto_addsmall256_c(r1, v);
        c2 = sub ? crypto_subsmall256(r2, v) : crypto_addsmall256(r2, v);
        if (c1 != c2 || memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 5;
            }
            res->bad_small++;
            bad++;
        }

        /* subtract m if not below m: r below, equal, just above, anything */
        number(m, 8, (n >> 1) % 3);
        number(r1, 8, (n >> 2) % 3);
        if ((n % 5) == 1) {
            memcpy(r1, m, sizeof(m));
        } else if ((n % 5) == 2) {
            memcpy(r1, m, sizeof(m));
            crypto_addsmall256_c(r1, 1);
        } else if ((n % 5) == 3) {
            memcpy(r1, m, sizeof(m));
            crypto_subsmall256_c(r1, 1);
        }
        memcpy(r2, r1, sizeof(r1));
        uint32_t top = (n >> 4) & 1;
        crypto_modfix256_c(r1, top, m);
        crypto_modfix256(r2, top, m);
        if (memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 6;
            }
            res->bad_modfix++;
            bad++;
        }

        /* r += m, or not */
        number(r1, 8, n < 4 ? 1 : n % 3);
        memcpy(r2, r1, sizeof(r1));
        crypto_addif256_c(r1, m, (n >> 3) & 1);
        crypto_addif256(r2, m, (n >> 3) & 1);
        if (memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 7;
            }
            res->bad_addif++;
            bad++;
        }
        /* the square, against the product of a number with itself */
        number(a, 8, n < 2 ? 1 : (n >> 1) % 3);
        crypto_mul256_c(p1, a, a);
        memset(p2, 0xA5, sizeof(p2));
        crypto_sqr256(p2, a);
        if (memcmp(p1, p2, sizeof(p1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 8;
            }
            res->bad_sqr++;
            bad++;
        }

        /* the reduction for the P-256 prime, against the general one */
        static const uint32_t p256[8] = {0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
                                         0x00000000, 0x00000000, 0x00000001, 0xffffffff};
        number(t, 16, n < 4 ? 1 : n < 8 ? 0 : (n >> 1) % 3);
        if (n >= 4 && n < 8) {
            memset(t, 0, sizeof(t));            /* zero, and single low limbs */
            t[n - 4] = n == 4 ? 0 : 0xFFFFFFFF;
        }
        c1 = crypto_redc256_c(r1, t, p256, 1);  /* -1/p mod 2^32 is 1 */
        memset(r2, 0xA5, sizeof(r2));
        c2 = crypto_redc_p256(r2, t);
        if (c1 != c2 || memcmp(r1, r2, sizeof(r1)) != 0) {
            if (!bad) {
                res->first_bad_round = n;
                res->first_bad_what = 9;
            }
            res->bad_redc_p256++;
            bad++;
        }
        res->rounds = n + 1;
    }
    return bad;
}
