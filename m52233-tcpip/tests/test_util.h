/*
 * Helpers shared by the host tests: a capturing driver, frame builders
 * and an independent checksum.
 */
#ifndef TEST_UTIL_H
#define TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"

/* ------------------------------------------------------------------ */
/* Checks                                                              */
/* ------------------------------------------------------------------ */

static int g_checks, g_failures;

#define CHECK(cond) \
    do { \
        g_checks++; \
        if (!(cond)) { \
            g_failures++; \
            printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        } \
    } while (0)

#define CHECK_EQ(a, b) \
    do { \
        long long va_ = (long long)(a), vb_ = (long long)(b); \
        g_checks++; \
        if (va_ != vb_) { \
            g_failures++; \
            printf("  FAIL %s:%d: %s = %lld (0x%llx), expected %s = %lld (0x%llx)\n", \
                   __FILE__, __LINE__, #a, va_, (unsigned long long)va_, #b, vb_, \
                   (unsigned long long)vb_); \
        } \
    } while (0)

/* ------------------------------------------------------------------ */
/* A driver that records what the stack transmits                      */
/* ------------------------------------------------------------------ */

#define CAP_MAX 64

struct capture {
    uint8_t frame[CAP_MAX][NET_FRAME_MAX];
    uint16_t len[CAP_MAX];
    int count;
    int fail;   /* make the driver refuse frames */
};

static int capture_tx(void *drv, const uint8_t *frame, uint16_t len) {
    struct capture *c = drv;
    if (c->fail) {
        return -1;
    }
    if (c->count < CAP_MAX && len <= NET_FRAME_MAX) {
        memcpy(c->frame[c->count], frame, len);
        c->len[c->count] = len;
        c->count++;
    }
    return 0;
}

static inline void capture_reset(struct capture *c) {
    c->count = 0;
    c->fail = 0;
}

/* ------------------------------------------------------------------ */
/* Independent Internet checksum (written differently from the stack)  */
/* ------------------------------------------------------------------ */

static inline uint16_t ref_cksum2(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen) {
    /* Sum both parts as one byte stream of big-endian 16-bit words */
    uint64_t sum = 0;
    size_t pos = 0;
    for (size_t i = 0; i < alen; i++, pos++) {
        sum += (pos & 1) ? a[i] : (uint64_t)a[i] << 8;
    }
    for (size_t i = 0; i < blen; i++, pos++) {
        sum += (pos & 1) ? b[i] : (uint64_t)b[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFF);
}

static inline uint16_t ref_cksum(const uint8_t *a, size_t alen) {
    return ref_cksum2(a, alen, NULL, 0);
}

/* TCP/UDP checksum including the pseudo-header */
static inline uint16_t ref_l4_cksum(ip4_t src, ip4_t dst, uint8_t proto,
                                    const uint8_t *seg, uint16_t len) {
    uint8_t ph[12];
    wr32(ph, src);
    wr32(ph + 4, dst);
    ph[8] = 0;
    ph[9] = proto;
    wr16(ph + 10, len);
    return ref_cksum2(ph, sizeof(ph), seg, len);
}

/* ------------------------------------------------------------------ */
/* Frame builders                                                      */
/* ------------------------------------------------------------------ */

static const mac_t MAC_BCAST = {{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};

static inline uint16_t build_eth(uint8_t *f, const mac_t *dst, const mac_t *src, uint16_t type) {
    memcpy(f, dst->b, 6);
    memcpy(f + 6, src->b, 6);
    wr16(f + 12, type);
    return ETH_HDR_LEN;
}

static inline uint16_t build_arp(uint8_t *f, const mac_t *eth_dst, const mac_t *eth_src,
                                 uint16_t oper, const mac_t *sha, ip4_t spa,
                                 const mac_t *tha, ip4_t tpa) {
    uint8_t *a = f + build_eth(f, eth_dst, eth_src, ETH_TYPE_ARP);
    wr16(a, 1);
    wr16(a + 2, ETH_TYPE_IP4);
    a[4] = 6;
    a[5] = 4;
    wr16(a + 6, oper);
    memcpy(a + 8, sha->b, 6);
    wr32(a + 14, spa);
    memcpy(a + 18, tha->b, 6);
    wr32(a + 24, tpa);
    return ETH_HDR_LEN + 28;
}

/* IPv4 header without options, checksum filled in. Returns frame length. */
static inline uint16_t build_ip4(uint8_t *f, const mac_t *eth_dst, const mac_t *eth_src,
                                 ip4_t src, ip4_t dst, uint8_t proto,
                                 const uint8_t *payload, uint16_t plen) {
    uint8_t *h = f + build_eth(f, eth_dst, eth_src, ETH_TYPE_IP4);
    h[0] = 0x45;
    h[1] = 0;
    wr16(h + 2, (uint16_t)(20 + plen));
    wr16(h + 4, 0x1234);
    wr16(h + 6, 0);
    h[8] = 64;
    h[9] = proto;
    wr16(h + 10, 0);
    wr32(h + 12, src);
    wr32(h + 16, dst);
    wr16(h + 10, ref_cksum(h, 20));
    if (plen) {
        memcpy(h + 20, payload, plen);
    }
    return (uint16_t)(ETH_HDR_LEN + 20 + plen);
}

static inline uint16_t build_icmp_echo(uint8_t *seg, uint8_t type, uint16_t id, uint16_t seq,
                                       const uint8_t *data, uint16_t dlen) {
    seg[0] = type;
    seg[1] = 0;
    wr16(seg + 2, 0);
    wr16(seg + 4, id);
    wr16(seg + 6, seq);
    if (dlen) {
        memcpy(seg + 8, data, dlen);
    }
    wr16(seg + 2, ref_cksum(seg, (size_t)(8 + dlen)));
    return (uint16_t)(8 + dlen);
}

static inline uint16_t build_udp(uint8_t *seg, ip4_t src, ip4_t dst, uint16_t sport,
                                 uint16_t dport, const uint8_t *data, uint16_t dlen) {
    wr16(seg, sport);
    wr16(seg + 2, dport);
    wr16(seg + 4, (uint16_t)(8 + dlen));
    wr16(seg + 6, 0);
    if (dlen) {
        memcpy(seg + 8, data, dlen);
    }
    uint16_t ck = ref_l4_cksum(src, dst, IP_PROTO_UDP, seg, (uint16_t)(8 + dlen));
    wr16(seg + 6, ck == 0 ? 0xFFFF : ck);
    return (uint16_t)(8 + dlen);
}

/* Parts of a captured IPv4 frame */
static inline const uint8_t *cap_ip(const uint8_t *frame) { return frame + ETH_HDR_LEN; }
static inline const uint8_t *cap_l4(const uint8_t *frame) { return frame + ETH_HDR_LEN + 20; }

#endif /* TEST_UTIL_H */
