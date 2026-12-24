/*
 * Runs the stack's cryptography on request, for tests/test_crypto.py, which
 * compares the results with OpenSSL and Python.
 *
 * One request per line on standard input: an operation and its arguments
 * in hex ("-" for an empty one). The result, in hex, on standard output.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "crypto.h"

#define MAXARG 8
#define MAXLEN 70000

static uint8_t g_arg[MAXARG][MAXLEN];
static size_t g_len[MAXARG];
static uint8_t g_out[MAXLEN + 64];

static int unhex(const char *text, uint8_t *out, size_t *len) {
    size_t n = strlen(text);
    if (strcmp(text, "-") == 0) { *len = 0; return 0; }
    if (n % 2 || n / 2 > MAXLEN) return -1;
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v;
        if (sscanf(text + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    *len = n / 2;
    return 0;
}

static void put(const uint8_t *data, size_t len) {
    if (len == 0) printf("-");
    for (size_t i = 0; i < len; i++) printf("%02x", data[i]);
    printf("\n");
    fflush(stdout);
}

int main(void) {
    static char line[MAXLEN * 2 * 3 + 200];

    while (fgets(line, sizeof(line), stdin)) {
        char *tok[MAXARG + 1];
        int n = 0;
        for (char *t = strtok(line, " \n"); t && n < MAXARG + 1; t = strtok(NULL, " \n")) tok[n++] = t;
        if (n == 0) continue;
        int bad = 0;
        for (int i = 1; i < n; i++) bad |= unhex(tok[i], g_arg[i - 1], &g_len[i - 1]);
        if (bad) { printf("BADARG\n"); fflush(stdout); continue; }
        const char *op = tok[0];
        #define A(i) g_arg[i]
        #define L(i) g_len[i]

        if (!strcmp(op, "sha256")) {
            sha256(A(0), L(0), g_out);
            put(g_out, 32);
        } else if (!strcmp(op, "sha256_pieces")) {
            /* the same message fed in pieces of the size given, with a peek in the middle */
            struct sha256 s;
            size_t piece = A(1)[0] ? A(1)[0] : 1;
            uint8_t mid[32];
            sha256_init(&s);
            for (size_t at = 0; at < L(0); at += piece) {
                sha256_update(&s, A(0) + at, L(0) - at < piece ? L(0) - at : piece);
                sha256_peek(&s, mid);
            }
            sha256_final(&s, g_out);
            put(g_out, 32);
        } else if (!strcmp(op, "hmac")) {
            hmac_sha256(A(0), L(0), A(1), L(1), g_out);
            put(g_out, 32);
        } else if (!strcmp(op, "hkdf_extract")) {
            hkdf_extract(A(0), L(0), A(1), L(1), g_out);
            put(g_out, 32);
        } else if (!strcmp(op, "hkdf_expand")) {
            size_t want = (size_t)A(2)[0] << 8 | A(2)[1];
            if (hkdf_expand(A(0), A(1), L(1), g_out, want) != 0) { printf("FAIL\n"); fflush(stdout); }
            else put(g_out, want);
        } else if (!strcmp(op, "label")) {
            char label[64];
            memcpy(label, A(1), L(1));
            label[L(1)] = 0;
            hkdf_expand_label(A(0), label, A(2), L(2), g_out, A(3)[0]);
            put(g_out, A(3)[0]);
        } else if (!strcmp(op, "chacha")) {
            uint32_t counter = (uint32_t)A(1)[0] << 24 | (uint32_t)A(1)[1] << 16 | (uint32_t)A(1)[2] << 8 | A(1)[3];
            chacha20_xor(A(0), counter, A(2), A(3), g_out, L(3));
            put(g_out, L(3));
        } else if (!strcmp(op, "poly")) {
            struct poly1305 p;
            poly1305_init(&p, A(0));
            poly1305_update(&p, A(1), L(1));
            poly1305_final(&p, g_out);
            put(g_out, 16);
        } else if (!strcmp(op, "poly_pieces")) {
            struct poly1305 p;
            size_t piece = A(2)[0] ? A(2)[0] : 1;
            poly1305_init(&p, A(0));
            for (size_t at = 0; at < L(1); at += piece) {
                poly1305_update(&p, A(1) + at, L(1) - at < piece ? L(1) - at : piece);
            }
            poly1305_final(&p, g_out);
            put(g_out, 16);
        } else if (!strcmp(op, "seal")) {
            /* in place, as TLS uses it */
            memcpy(g_out, A(3), L(3));
            aead_seal(A(0), A(1), A(2), L(2), g_out, g_out, L(3), g_out + L(3));
            put(g_out, L(3) + 16);
        } else if (!strcmp(op, "open")) {
            memset(g_out, 0xEE, L(3));
            if (aead_open(A(0), A(1), A(2), L(2), A(3), g_out, L(3), A(4)) != 0) {
                /* a refused message must leave the output untouched */
                int touched = 0;
                for (size_t i = 0; i < L(3); i++) touched |= g_out[i] != 0xEE;
                printf(touched ? "FAIL-BUT-WROTE\n" : "FAIL\n");
                fflush(stdout);
            } else {
                put(g_out, L(3));
            }
        } else if (!strcmp(op, "x25519")) {
            if (x25519(g_out, A(0), A(1)) != 0) { printf("ZERO\n"); fflush(stdout); }
            else put(g_out, 32);
        } else if (!strcmp(op, "x25519pub")) {
            x25519_public(g_out, A(0));
            put(g_out, 32);
        } else if (!strcmp(op, "p256pub")) {
            if (p256_public(A(0), g_out, g_out + 32) != 0) { printf("FAIL\n"); fflush(stdout); }
            else put(g_out, 64);
        } else if (!strcmp(op, "ecdsa")) {
            if (ecdsa_p256_sign(A(0), A(1), g_out, g_out + 32) != 0) { printf("FAIL\n"); fflush(stdout); }
            else put(g_out, 64);
        } else if (!strcmp(op, "equal")) {
            printf("%d\n", L(0) == L(1) && crypto_equal(A(0), A(1), L(0)));
            fflush(stdout);
        } else {
            printf("BADOP\n");
            fflush(stdout);
        }
    }
    return 0;
}
