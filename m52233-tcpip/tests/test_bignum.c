/*
 * The big-number routines that have a special form checked against the
 * general ones, with the comparison the benchmark firmware runs on the
 * chip (port/m52233/asm_check.c). On a PC every routine is the C version,
 * so what this really tests is the reduction for the P-256 prime
 * (crypto_redc_p256_c) against the general Montgomery reduction.
 */
#include <stdio.h>
#include "crypto.h"
#include "asm_check.h"

int main(void) {
    struct asm_check_result res;
    unsigned bad = 0;

    for (uint32_t seed = 1; seed <= 20 && !bad; seed++) {
        bad += asm_check(50000, seed * 2654435761u, &res);
    }
    printf("bignum: 20 x 50000 rounds of numbers; differences: square %u, P-256 reduction %u, others %u\n",
           (unsigned)res.bad_sqr, (unsigned)res.bad_redc_p256,
           (unsigned)(res.bad_mul + res.bad_addmul + res.bad_redc + res.bad_addsub + res.bad_small +
                      res.bad_modfix + res.bad_addif));
    printf("%u checks, %u failures\n", 20u * 50000u, bad);
    return bad != 0;
}
