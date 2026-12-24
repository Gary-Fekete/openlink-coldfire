/*
 * Randomness from the analogue-to-digital converter.
 *
 * A 12-bit converter does not give the same number twice for the same
 * voltage: the input, the reference and the converter itself are noisy,
 * and the lowest bits of every reading flicker. That flicker is not
 * predictable by anyone and is different after every reset, which is
 * exactly what the stack's random generator lacks when the board has just
 * started (it otherwise begins from the same stored seed every time and
 * has only the timing of network events to add).
 *
 * The eight inputs AN0 to AN7 are scanned as they are, whatever is or is
 * not connected to them; nothing is driven. All readings are hashed, so it
 * does not matter which bits of which input carry the noise. How much was
 * measured on the M52233DEMO is in the README.
 *
 * Reference manual chapter 28. The converter is used in "once sequential"
 * mode: one write starts a scan of all eight inputs.
 */
#include "adc_noise.h"
#include "board.h"
#include "crypto.h"

#define PANPAR      REG8(0x4010006A)    /* port AN pin assignment: 1 = analogue input */

#define ADC_CTRL1   REG16(0x40190000)
#define ADC_CTRL2   REG16(0x40190002)
#define ADC_ADLST1  REG16(0x40190006)
#define ADC_ADLST2  REG16(0x40190008)
#define ADC_ADSDIS  REG16(0x4019000A)
#define ADC_ADSTAT  REG16(0x4019000C)
#define ADC_RSLT(n) REG16(0x40190012 + 2 * (n))
#define ADC_OFS(n)  REG16(0x40190042 + 2 * (n))
#define ADC_POWER   REG16(0x40190052)

#define CTRL1_STOP0     0x4000
#define CTRL1_START0    0x2000          /* with the scan mode bits zero: once sequential */
#define ADSTAT_EOSI0    0x0800
#define POWER_PSTS      0x0C00          /* converters A and B not yet powered */
#define POWER_ON        0x00D0          /* both converters and the reference on, default start-up delay */

/* The converter's clock is the system clock / (2 * (DIV + 1)) and may not
 * exceed 5 MHz: 3.75 MHz from 60 MHz */
#define ADC_DIV         7

static int g_adc_up;

int adc_noise_init(void) {
    PANPAR = 0xFF;
    ADC_CTRL1 = CTRL1_STOP0;            /* stopped while it is set up; no interrupts */
    ADC_CTRL2 = ADC_DIV;
    ADC_ADLST1 = 0x3210;                /* samples 0 to 7 are inputs 0 to 7 */
    ADC_ADLST2 = 0x7654;
    ADC_ADSDIS = 0;
    for (int i = 0; i < 8; i++) {
        ADC_OFS(i) = 0;
    }
    ADC_POWER = POWER_ON;
    for (uint32_t tries = 100000; (ADC_POWER & POWER_PSTS) && tries; tries--) {
    }
    g_adc_up = (ADC_POWER & POWER_PSTS) == 0;
    ADC_CTRL1 = 0;
    return g_adc_up ? 0 : -1;
}

int adc_scan(uint16_t out[8]) {
    uint32_t tries = 100000;            /* a scan takes about 15 microseconds */

    ADC_ADSTAT = ADSTAT_EOSI0;          /* forget the previous scan's end */
    ADC_CTRL1 = CTRL1_START0;
    while (!(ADC_ADSTAT & ADSTAT_EOSI0) && tries) {
        tries--;
    }
    for (int i = 0; i < 8; i++) {
        out[i] = (uint16_t)((ADC_RSLT(i) >> 3) & 0x0FFF);
    }
    return tries ? 0 : -1;
}

void adc_noise_gather(uint8_t out[32], unsigned scans, struct adc_noise_stats *st) {
    struct sha256 h;
    uint16_t now[8], before[8];
    struct adc_noise_stats s;

    for (int i = 0; i < 8; i++) {
        s.min[i] = 0xFFFF;
        s.max[i] = 0;
        before[i] = 0;
    }
    s.scans = 0;
    s.changes = 0;
    s.timeouts = 0;
    if (!g_adc_up) {
        adc_noise_init();
    }
    sha256_init(&h);
    for (unsigned n = 0; n < scans; n++) {
        if (adc_scan(now) != 0) {
            s.timeouts++;
        }
        uint16_t when = board_jitter();
        sha256_update(&h, now, sizeof(now));
        sha256_update(&h, &when, sizeof(when));
        for (int i = 0; i < 8; i++) {
            if (n && now[i] != before[i]) {
                s.changes++;
            }
            if (now[i] < s.min[i]) {
                s.min[i] = now[i];
            }
            if (now[i] > s.max[i]) {
                s.max[i] = now[i];
            }
            before[i] = now[i];
        }
        s.scans++;
    }
    sha256_final(&h, out);
    crypto_wipe(now, sizeof(now));
    crypto_wipe(before, sizeof(before));
    if (st) {
        *st = s;
    }
}
