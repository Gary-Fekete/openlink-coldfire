#ifndef EMAC_CHECK_H
#define EMAC_CHECK_H

#include <stdint.h>

struct emac_check_result {
    uint32_t rounds;            /* rounds done; each tests all three routines */
    uint32_t bad_mul;           /* rounds in which crypto_mul256() differed */
    uint32_t bad_addmul;        /* ... crypto_addmul256() */
    uint32_t bad_redc;          /* ... crypto_redc256() */
    uint32_t first_bad_round;
    uint32_t first_bad_what;    /* 1 product, 2 addmul, 3 reduction */
};

/* Returns the number of differences found (0 is the only good answer) */
unsigned emac_check(unsigned rounds, uint32_t seed, struct emac_check_result *res);

#endif
