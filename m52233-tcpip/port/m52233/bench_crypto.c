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
} g_bench;

static uint8_t g_buf[1000], g_out[1016];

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

    g_bench.all_correct = g_bench.wrong == 0;
    g_bench.done = 1;
    board_led(0, 1);
    board_led(3, (int)g_bench.all_correct);
    for (;;) {
    }
}
