/*
 * Measures the stack's cryptography on the M52233DEMO: how long each
 * operation takes, how much stack it uses, and whether the answers are
 * right (the chip is big-endian, the PC the code was tested on is not).
 *
 * Build and program with `make flash-bench`. There is no network in this
 * firmware. When LED 0 comes on the results are in g_bench, to be read
 * with a debugger; LED 3 on as well means every answer was right.
 */
#include <stdint.h>
#include <string.h>
#include "board.h"
#include "crypto.h"
#include "bench_expect.h"
#include "asm_check.h"
#include "adc_noise.h"

/* A 32-bit timer, so that operations of several seconds can be timed
 * (the millisecond clock of board.c must be read every two seconds) */
#define DTMR0   (*(volatile uint16_t *)0x40000400)
#define DTCN0   (*(volatile uint32_t *)0x4000040C)

extern uint8_t _bss_end[], _stack_top[];

volatile uint32_t g_fault_frame, g_fault_pc;    /* written by the fault handler in startup.S */

volatile struct {
    uint32_t done;              /* 1 when the figures below are complete */
    uint32_t all_correct;       /* 1 if every answer matched */
    uint32_t wrong;             /* one bit per test that did not */
    uint32_t ticks_per_ms;      /* the timer against the millisecond clock */
    uint32_t us_sha256_1k;      /* microseconds: SHA-256 of 1000 bytes */
    uint32_t us_aead_1k;        /* ChaCha20-Poly1305 over 1000 bytes */
    uint32_t us_hmac;           /* HMAC-SHA-256 of 32 bytes */
    uint32_t ms_x25519;         /* milliseconds: one X25519 operation */
    uint32_t ms_ecdsa;          /* one ECDSA signature */
    uint32_t stack_x25519;      /* bytes of stack used, from main() down */
    uint32_t stack_ecdsa;
    uint32_t stack_aead;
    uint32_t stack_free;        /* room there was for the stack in this build */
    uint32_t emac;              /* 1 if this build uses the assembly routines */
    uint32_t us10_mul256;       /* tenths of a microsecond: one 256-bit product */
    uint32_t us10_redc256;      /* one Montgomery reduction */
    uint32_t us10_addmul256;    /* one r += a * v */
    uint32_t us10_mul256_c;     /* the same three, in C */
    uint32_t us10_redc256_c;
    uint32_t us10_addmul256_c;
    uint32_t us10_add256;       /* one r = a + b */
    uint32_t us10_modfix256;    /* one "subtract m if not below m" */
    uint32_t us10_add256_c;
    uint32_t us10_modfix256_c;
    uint32_t us10_sqr256;       /* one square */
    uint32_t us10_redc_p256;    /* one reduction for the P-256 prime */
    uint32_t us10_redc_p256_c;
    uint32_t probe[13];         /* what single EMAC instructions did (see emac_probe) */
    struct asm_check_result check;      /* assembly against C, number for number */
} g_bench;

static uint8_t g_buf[1000], g_out[1016];

/* A survey of the analogue converter's noise: raw readings of the eight
 * inputs, to be read out with a debugger and studied on a PC */
#define ADC_SURVEY_SCANS 600
volatile uint16_t g_adc_raw[ADC_SURVEY_SCANS][8];
volatile struct {
    int32_t init;               /* 0 if the converter came up */
    uint32_t timeouts;
    uint32_t us_per_scan;       /* microseconds for one scan of the eight inputs */
    struct adc_noise_stats stats;       /* of a gathering of 512 scans, as the firmware does */
    uint32_t us_gather;         /* and how long that took */
    uint8_t digest[2][32];      /* what two gatherings one after the other hashed to */
} g_adc;

#if CRYPTO_ASM
/*
 * What the EMAC really does, instruction by instruction, in unsigned
 * integer mode, with x = FFFF0003 and y = FFFE0005:
 *   out[0] ACC0 = low(x) * low(y)        expected 0000000F
 *   out[1] ACC1 = high(x) * high(y)      expected FFFD0002
 *   out[2] ACC2 = low(x) * high(y)       expected 0002FFFA
 *   out[3] MACSR
 * and where each accumulator's upper 16 bits are read: with all four
 * cleared, 20 times high(x)^2 = 13 FFD8 0014 is put into accumulator n,
 * and the two extension registers read:
 *   out[4], out[5]    ACCext01, ACCext23 for n = 0
 *   out[6], out[7]    for n = 1
 *   out[8], out[9]    for n = 2
 *   out[10], out[11]  for n = 3
 * The 0013 shows where accumulator n's upper bits are. Then
 *   out[12] ACCext23 after ACC3 is loaded with zero: is the 0013 gone?
 */
void emac_probe(uint32_t x, uint32_t y, volatile uint32_t out[13]);
__asm__(".text\n.globl emac_probe\nemac_probe:\n"
        " move.l %d2,-(%sp)\n move.l %d3,-(%sp)\n"
        " move.l (12,%sp),%d0\n move.l (16,%sp),%d1\n move.l (20,%sp),%a0\n"
        " moveq #0,%d2\n move.l #0x40,%macsr\n"
        " move.l %d2,%acc0\n move.l %d2,%acc1\n move.l %d2,%acc2\n move.l %d2,%acc3\n"
        " mac.w %d0l,%d1l,%acc0\n mac.w %d0u,%d1u,%acc1\n mac.w %d0l,%d1u,%acc2\n"
        " move.l %acc0,%d3\n move.l %d3,(%a0)\n move.l %acc1,%d3\n move.l %d3,(4,%a0)\n"
        " move.l %acc2,%d3\n move.l %d3,(8,%a0)\n move.l %macsr,%d3\n move.l %d3,(12,%a0)\n"
        /* accumulator 0 */
        " move.l %d2,%acc0\n move.l %d2,%acc1\n move.l %d2,%acc2\n move.l %d2,%acc3\n"
        " moveq #19,%d3\n1: mac.w %d0u,%d0u,%acc0\n subq.l #1,%d3\n bpl.s 1b\n"
        " move.l %accext01,%d3\n move.l %d3,(16,%a0)\n move.l %accext23,%d3\n move.l %d3,(20,%a0)\n"
        /* accumulator 1 */
        " move.l %d2,%acc0\n move.l %d2,%acc1\n move.l %d2,%acc2\n move.l %d2,%acc3\n"
        " moveq #19,%d3\n2: mac.w %d0u,%d0u,%acc1\n subq.l #1,%d3\n bpl.s 2b\n"
        " move.l %accext01,%d3\n move.l %d3,(24,%a0)\n move.l %accext23,%d3\n move.l %d3,(28,%a0)\n"
        /* accumulator 2 */
        " move.l %d2,%acc0\n move.l %d2,%acc1\n move.l %d2,%acc2\n move.l %d2,%acc3\n"
        " moveq #19,%d3\n3: mac.w %d0u,%d0u,%acc2\n subq.l #1,%d3\n bpl.s 3b\n"
        " move.l %accext01,%d3\n move.l %d3,(32,%a0)\n move.l %accext23,%d3\n move.l %d3,(36,%a0)\n"
        /* accumulator 3 */
        " move.l %d2,%acc0\n move.l %d2,%acc1\n move.l %d2,%acc2\n move.l %d2,%acc3\n"
        " moveq #19,%d3\n4: mac.w %d0u,%d0u,%acc3\n subq.l #1,%d3\n bpl.s 4b\n"
        " move.l %accext01,%d3\n move.l %d3,(40,%a0)\n move.l %accext23,%d3\n move.l %d3,(44,%a0)\n"
        " move.l %d2,%acc3\n move.l %accext23,%d3\n move.l %d3,(48,%a0)\n"
        " move.l (%sp)+,%d3\n move.l (%sp)+,%d2\n rts\n");
#endif

/* Tenths of a microsecond for one call, from the time of 200 */
#define TIME_200(result, call) do { \
        uint32_t t_ = DTCN0; \
        for (int i_ = 0; i_ < 200; i_++) { call; } \
        (result) = elapsed_us(t_) / 20u; \
    } while (0)

#define PAINT 0xA5C35A3Cu

/* Fill the unused part of the stack with a pattern ... */
static void stack_paint(void) {
    volatile uint32_t mark;
    uint32_t *p = (uint32_t *)(((uintptr_t)_bss_end + 3) & ~(uintptr_t)3);
    uint32_t *end = (uint32_t *)((uintptr_t)&mark - 64);
    while (p < end) {
        *p++ = PAINT;
    }
}

/* ... and see how far down it was overwritten */
static uint32_t stack_used(void) {
    uint32_t *p = (uint32_t *)(((uintptr_t)_bss_end + 3) & ~(uintptr_t)3);
    while (*p == PAINT) {
        p++;
    }
    return (uint32_t)((uintptr_t)_stack_top - (uintptr_t)p);
}

static uint32_t elapsed_us(uint32_t start) {
    /* the tick rate is measured, not assumed; kept in 32 bits: ticks / (ticks per ms) * 1000 */
    uint32_t ticks = DTCN0 - start;
    uint32_t per_ms = g_bench.ticks_per_ms ? g_bench.ticks_per_ms : 1;
    return (ticks / per_ms) * 1000u + ((ticks % per_ms) * 1000u) / per_ms;
}

int main(void) {
    uint8_t scalar[32], point[32], d[32], hash[32], key[32], nonce[12], aad[5], out[64];
    uint32_t t0;

    board_init();
    for (int i = 0; i < 4; i++) {
        board_led(i, 0);
    }
    g_bench.stack_free = (uint32_t)((uintptr_t)_stack_top - (uintptr_t)_bss_end);

    DTMR0 = 0;
    DTMR0 = (uint16_t)((29u << 8) | (1u << 1) | 1u);    /* bus clock / 30, running */
    uint32_t ms0 = board_millis();
    t0 = DTCN0;
    while (board_millis() - ms0 < 200) {
    }
    g_bench.ticks_per_ms = (DTCN0 - t0) / 200u;

    for (int i = 0; i < 32; i++) {
        scalar[i] = (uint8_t)(1 + i);
        point[i] = (uint8_t)(101 + i);
        d[i] = (uint8_t)(33 + i);
        hash[i] = (uint8_t)(65 + i);
        key[i] = (uint8_t)(1 + i);
    }
    for (int i = 0; i < 12; i++) nonce[i] = (uint8_t)(1 + i);
    for (int i = 0; i < 5; i++) aad[i] = (uint8_t)(1 + i);
    for (int i = 0; i < 1000; i++) g_buf[i] = (uint8_t)i;

    /* SHA-256: the answer for 200 bytes, the time for 1000 */
    sha256(g_buf, 200, out);
    if (memcmp(out, EXPECT_SHA256, 32) != 0) g_bench.wrong |= 1;
    t0 = DTCN0;
    for (int i = 0; i < 20; i++) sha256(g_buf, 1000, out);
    g_bench.us_sha256_1k = elapsed_us(t0) / 20u;

    t0 = DTCN0;
    for (int i = 0; i < 20; i++) hmac_sha256(key, 32, hash, 32, out);
    g_bench.us_hmac = elapsed_us(t0) / 20u;

    /* ChaCha20-Poly1305 */
    stack_paint();
    aead_seal(key, nonce, aad, 5, g_buf, g_out, 100, g_out + 100);
    g_bench.stack_aead = stack_used();
    if (memcmp(g_out + 100, EXPECT_SEAL_TAG, 16) != 0) g_bench.wrong |= 2;
    if (aead_open(key, nonce, aad, 5, g_out, g_out, 100, g_out + 100) != 0 || memcmp(g_out, g_buf, 100) != 0) g_bench.wrong |= 4;
    t0 = DTCN0;
    for (int i = 0; i < 20; i++) aead_seal(key, nonce, aad, 5, g_buf, g_out, 1000, g_out + 1000);
    g_bench.us_aead_1k = elapsed_us(t0) / 20u;

    /* X25519: the public key, then a shared secret (timed) */
    x25519_public(out, scalar);
    if (memcmp(out, EXPECT_X25519_PUB, 32) != 0) g_bench.wrong |= 8;
    stack_paint();
    t0 = DTCN0;
    x25519(out, scalar, point);
    g_bench.ms_x25519 = elapsed_us(t0) / 1000u;
    g_bench.stack_x25519 = stack_used();
    if (memcmp(out, EXPECT_X25519, 32) != 0) g_bench.wrong |= 16;

    /* ECDSA */
    stack_paint();
    t0 = DTCN0;
    int rc = ecdsa_p256_sign(d, hash, out, out + 32);
    g_bench.ms_ecdsa = elapsed_us(t0) / 1000u;
    g_bench.stack_ecdsa = stack_used();
    if (rc != 0 || memcmp(out, EXPECT_ECDSA, 64) != 0) g_bench.wrong |= 32;

    /* The three inner routines: timed, and the EMAC ones compared with C */
    {
        static uint32_t a[8], b[8], t[16], r[8];
        static const uint32_t m[8] = {0xfc632551, 0xf3b9cac2, 0xa7179e84, 0xbce6faad,
                                      0xffffffff, 0xffffffff, 0x00000000, 0xffffffff};
        for (int i = 0; i < 8; i++) {
            a[i] = 0x9E3779B9u * (uint32_t)(i + 1);
            b[i] = 0x85EBCA6Bu * (uint32_t)(i + 3);
        }
        TIME_200(g_bench.us10_mul256, crypto_mul256(t, a, b));
        TIME_200(g_bench.us10_redc256, crypto_redc256(r, t, m, 0xee00bc4f));
        TIME_200(g_bench.us10_addmul256, crypto_addmul256(r, a, 38));
        TIME_200(g_bench.us10_mul256_c, crypto_mul256_c(t, a, b));
        TIME_200(g_bench.us10_redc256_c, crypto_redc256_c(r, t, m, 0xee00bc4f));
        TIME_200(g_bench.us10_addmul256_c, crypto_addmul256_c(r, a, 38));
        TIME_200(g_bench.us10_add256, crypto_add256(r, a, b));
        TIME_200(g_bench.us10_modfix256, crypto_modfix256(r, 0, m));
        TIME_200(g_bench.us10_add256_c, crypto_add256_c(r, a, b));
        TIME_200(g_bench.us10_modfix256_c, crypto_modfix256_c(r, 0, m));
        TIME_200(g_bench.us10_sqr256, crypto_sqr256(t, a));
        TIME_200(g_bench.us10_redc_p256, crypto_redc_p256(r, t));
        TIME_200(g_bench.us10_redc_p256_c, crypto_redc_p256_c(r, t));
    }
#if CRYPTO_ASM
    g_bench.emac = 1;
    emac_probe(0xFFFF0003, 0xFFFE0005, g_bench.probe);
    if (asm_check(20000, 0x2545F491, (struct asm_check_result *)&g_bench.check) != 0) {
        g_bench.wrong |= 64;
    }
#endif

    /* The analogue converter as a noise source */
    {
        uint16_t v[8];
        g_adc.init = adc_noise_init();
        t0 = DTCN0;
        for (int i = 0; i < ADC_SURVEY_SCANS; i++) {
            if (adc_scan(v) != 0) {
                g_adc.timeouts++;
            }
            for (int k = 0; k < 8; k++) {
                g_adc_raw[i][k] = v[k];
            }
        }
        g_adc.us_per_scan = elapsed_us(t0) / ADC_SURVEY_SCANS;
        t0 = DTCN0;
        adc_noise_gather((uint8_t *)g_adc.digest[0], 512, (struct adc_noise_stats *)&g_adc.stats);
        g_adc.us_gather = elapsed_us(t0);
        adc_noise_gather((uint8_t *)g_adc.digest[1], 512, 0);
    }

    g_bench.all_correct = g_bench.wrong == 0;
    g_bench.done = 1;
    board_led(0, 1);
    board_led(3, (int)g_bench.all_correct);
    for (;;) {
    }
}
