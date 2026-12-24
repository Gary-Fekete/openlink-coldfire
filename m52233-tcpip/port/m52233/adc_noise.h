/*
 * Electrical noise from the chip's analogue-to-digital converter, as a
 * source of randomness: the MCF52233 has no random number generator.
 */
#ifndef ADC_NOISE_H
#define ADC_NOISE_H

#include <stdint.h>

struct adc_noise_stats {
    uint32_t scans;         /* scans of the eight inputs taken */
    uint32_t changes;       /* readings that differed from the same input's previous one */
    uint32_t timeouts;      /* scans the converter did not finish (0 unless it is broken) */
    uint16_t min[8], max[8];    /* the range each input's readings covered */
};

/* Power the converter up and set it to scan its eight inputs on request.
 * Returns 0, or -1 if it did not come up. */
int adc_noise_init(void);

/* One scan: the eight inputs, 12 bits each. Returns 0, or -1 on a timeout. */
int adc_scan(uint16_t out[8]);

/* Take the given number of scans and hash every reading, with the time
 * each scan ended, into out. st (may be NULL) says how much the readings
 * moved, which is how a converter that has stopped giving noise shows. */
void adc_noise_gather(uint8_t out[32], unsigned scans, struct adc_noise_stats *st);

#endif
