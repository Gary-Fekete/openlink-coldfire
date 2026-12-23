/*
 * Compares the EMAC routines of emac_mul.S with the C versions in
 * stack/crypto.c, number for number: with numbers made of the extreme
 * limbs in every combination a generator comes up with, and with random
 * ones. Used by the benchmark firmware (on the chip) and by the QEMU test.
 */
#include <stdint.h>
#include <string.h>
#include "crypto.h"
#include "emac_check.h"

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

unsigned emac_check(unsigned rounds, uint32_t seed, struct emac_check_result *res) {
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
        res->rounds = n + 1;
    }
    return bad;
}
