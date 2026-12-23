#ifndef ASM_CHECK_H
#define ASM_CHECK_H

#include <stdint.h>

struct asm_check_result {
    uint32_t rounds;            /* rounds done; each tests every routine */
    uint32_t bad_mul;           /* rounds in which crypto_mul256() differed */
    uint32_t bad_addmul;        /* ... crypto_addmul256() */
    uint32_t bad_redc;          /* ... crypto_redc256() */
    uint32_t bad_addsub;        /* ... crypto_add256() or crypto_sub256() */
    uint32_t bad_small;         /* ... crypto_addsmall256() or crypto_subsmall256() */
    uint32_t bad_modfix;        /* ... crypto_modfix256() */
    uint32_t bad_addif;         /* ... crypto_addif256() */
    uint32_t bad_sqr;           /* ... crypto_sqr256(), against the C product a * a */
    uint32_t bad_redc_p256;     /* ... crypto_redc_p256(), against the general C reduction */
    uint32_t first_bad_round;
    uint32_t first_bad_what;    /* 1 product, 2 addmul, 3 reduction, 4 add/sub, 5 small, 6 modfix, 7 addif, 8 square, 9 P-256 reduction */
};

/* Returns the number of differences found (0 is the only good answer) */
unsigned asm_check(unsigned rounds, uint32_t seed, struct asm_check_result *res);

#endif
