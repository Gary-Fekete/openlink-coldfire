/*
 * Host tests for the link, network and UDP layers: checksum, ARP, IPv4,
 * ICMP, UDP, routing, two stacks back to back, and malformed input.
 *
 * Built with AddressSanitizer and UndefinedBehaviorSanitizer (make test),
 * so an out-of-bounds access or undefined behaviour aborts the run.
 */
#include "test_util.h"

static const mac_t MAC_US = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_PEER = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};
static const mac_t MAC_HOST7 = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x07}};
static const mac_t MAC_ZERO = {{0, 0, 0, 0, 0, 0}};

#define IP_US       IP4(192, 168, 50, 2)
#define IP_PEER     IP4(192, 168, 50, 1)    /* also the gateway */
#define IP_HOST7    IP4(192, 168, 50, 7)
#define IP_MASK     IP4(255, 255, 255, 0)
#define IP_SUBNET_BCAST IP4(192, 168, 50, 255)

static struct net g_net;
static struct capture g_cap;

static void fresh_stack(void) {
    capture_reset(&g_cap);
    net_init(&g_net, &MAC_US, capture_tx, &g_cap);
    net_set_ip4(&g_net, IP_US, IP_MASK, IP_PEER);
    net_poll(&g_net, 1000);
}

/* Teach the stack the peer's MAC address, the way a real exchange would */
static void learn_peer(void) {
    uint8_t f[NET_FRAME_MAX];
    uint16_t n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g_net, f, n);
    capture_reset(&g_cap);
}

/* ------------------------------------------------------------------ */

static void test_checksum(void) {
    printf("checksum\n");

    /* The worked example of RFC 1071 */
    static const uint8_t rfc[] = {0x00, 0x01, 0xf2, 0x03, 0xf4, 0xf5, 0xf6, 0xf7};
    CHECK_EQ(net_sum_fold(net_sum(rfc, sizeof(rfc), 0)), 0x220d);

    /* Odd length: the last byte is the high half of a word */
    static const uint8_t odd[] = {0x12, 0x34, 0x56};
    CHECK_EQ(net_sum_fold(net_sum(odd, sizeof(odd), 0)), (uint16_t)~(0x1234 + 0x5600));

    /* All 0xFF sums to 0xFFFF, whose complement is 0 */
    uint8_t ff[1500];
    memset(ff, 0xFF, sizeof(ff));
    CHECK_EQ(net_sum_fold(net_sum(ff, sizeof(ff), 0)), 0);

    /* Against the independent implementation, on random data and lengths */
    srand(1);
    for (int i = 0; i < 2000; i++) {
        uint8_t buf[1600];
        size_t len = (size_t)(rand() % (int)sizeof(buf));
        for (size_t k = 0; k < len; k++) {
            buf[k] = (uint8_t)rand();
        }
        if (net_sum_fold(net_sum(buf, len, 0)) != ref_cksum(buf, len)) {
            CHECK(!"checksum differs from reference");
            break;
        }
        ip4_t s = (ip4_t)rand() * 65537u, d = (ip4_t)rand() * 257u;
        uint32_t ps = net_sum_pseudo(s, d, 17, (uint16_t)len);
        if (net_sum_fold(net_sum(buf, len, ps)) != ref_l4_cksum(s, d, 17, buf, (uint16_t)len)) {
            CHECK(!"pseudo-header checksum differs from reference");
            break;
        }
    }
    CHECK(1);
}

/* ------------------------------------------------------------------ */

static void test_arp(void) {
    printf("arp\n");
    uint8_t f[NET_FRAME_MAX];
    uint16_t n;

    /* A request for our address is answered, to the asker, padded to 60 bytes */
    fresh_stack();
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 1);
    if (g_cap.count == 1) {
        const uint8_t *r = g_cap.frame[0];
        CHECK_EQ(g_cap.len[0], 60);
        CHECK(memcmp(r, MAC_PEER.b, 6) == 0);
        CHECK(memcmp(r + 6, MAC_US.b, 6) == 0);
        CHECK_EQ(rd16(r + 12), ETH_TYPE_ARP);
        const uint8_t *a = r + 14;
        CHECK_EQ(rd16(a), 1);
        CHECK_EQ(rd16(a + 2), 0x0800);
        CHECK_EQ(a[4], 6);
        CHECK_EQ(a[5], 4);
        CHECK_EQ(rd16(a + 6), 2);
        CHECK(memcmp(a + 8, MAC_US.b, 6) == 0);
        CHECK_EQ(rd32(a + 14), IP_US);
        CHECK(memcmp(a + 18, MAC_PEER.b, 6) == 0);
        CHECK_EQ(rd32(a + 24), IP_PEER);
        for (int i = 42; i < 60; i++) {
            if (r[i] != 0) { CHECK(!"padding is not zero"); break; }
        }
    }
    CHECK_EQ(g_net.stats.arp_requests_rx, 1);
    CHECK_EQ(g_net.stats.arp_replies_tx, 1);
    /* ... and the asker is now known */
    CHECK(arp_lookup(&g_net, IP_PEER) != NULL);

    /* A request for somebody else is neither answered nor remembered */
    fresh_stack();
    n = build_arp(f, &MAC_BCAST, &MAC_HOST7, 1, &MAC_HOST7, IP_HOST7, &MAC_ZERO, IP_PEER);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
    CHECK(arp_lookup(&g_net, IP_HOST7) == NULL);

    /* An entry we have is refreshed by any ARP packet from that host */
    fresh_stack();
    learn_peer();
    static const mac_t new_mac = {{0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE}};
    n = build_arp(f, &MAC_BCAST, &new_mac, 1, &new_mac, IP_PEER, &MAC_ZERO, IP_HOST7);
    net_input(&g_net, f, n);
    const mac_t *m = arp_lookup(&g_net, IP_PEER);
    CHECK(m && memcmp(m->b, new_mac.b, 6) == 0);

    /* Malformed or unusable packets */
    fresh_stack();
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g_net, f, (uint16_t)(n - 1));               /* cut short */
    CHECK_EQ(g_cap.count, 0);
    f[14 + 1] = 6;                                          /* hardware type 6 */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    f[14 + 4] = 8;                                          /* hardware length 8 */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 3, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g_net, f, n);                                /* operation 3 */
    CHECK_EQ(g_cap.count, 0);
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_BCAST, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g_net, f, n);                                /* sender is a group address */
    CHECK_EQ(g_cap.count, 0);
    CHECK(arp_lookup(&g_net, IP_PEER) == NULL);

    /* An address probe (sender 0.0.0.0) for our address is answered but not stored */
    fresh_stack();
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP4_ANY, &MAC_ZERO, IP_US);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 1);
    CHECK(arp_lookup(&g_net, IP4_ANY) == NULL);

    /* Without an address of our own, nothing is answered */
    capture_reset(&g_cap);
    net_init(&g_net, &MAC_US, capture_tx, &g_cap);
    n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP4_ANY);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
}

/* ------------------------------------------------------------------ */

/* Check an echo reply against the request that caused it */
static void check_echo_reply(const uint8_t *r, uint16_t rlen, uint16_t id, uint16_t seq,
                             const uint8_t *data, uint16_t dlen) {
    uint16_t want = (uint16_t)(14 + 20 + 8 + dlen);
    CHECK_EQ(rlen, want < 60 ? 60 : want);
    CHECK(memcmp(r, MAC_PEER.b, 6) == 0);
    CHECK(memcmp(r + 6, MAC_US.b, 6) == 0);
    CHECK_EQ(rd16(r + 12), ETH_TYPE_IP4);
    const uint8_t *h = cap_ip(r);
    CHECK_EQ(h[0], 0x45);
    CHECK_EQ(rd16(h + 2), 20 + 8 + dlen);
    CHECK_EQ(rd16(h + 6), 0x4000);          /* don't fragment, offset 0 */
    CHECK_EQ(h[8], 64);
    CHECK_EQ(h[9], IP_PROTO_ICMP);
    CHECK_EQ(ref_cksum(h, 20), 0);
    CHECK_EQ(rd32(h + 12), IP_US);
    CHECK_EQ(rd32(h + 16), IP_PEER);
    const uint8_t *c = cap_l4(r);
    CHECK_EQ(c[0], 0);
    CHECK_EQ(c[1], 0);
    CHECK_EQ(ref_cksum(c, (size_t)(8 + dlen)), 0);
    CHECK_EQ(rd16(c + 4), id);
    CHECK_EQ(rd16(c + 6), seq);
    CHECK(dlen == 0 || memcmp(c + 8, data, dlen) == 0);
}

static void ping(uint8_t *f, uint16_t *len, ip4_t dst, const mac_t *eth_dst,
                 uint16_t id, uint16_t seq, const uint8_t *data, uint16_t dlen) {
    uint8_t seg[NET_FRAME_MAX];
    uint16_t sl = build_icmp_echo(seg, 8, id, seq, data, dlen);
    *len = build_ip4(f, eth_dst, &MAC_PEER, IP_PEER, dst, IP_PROTO_ICMP, seg, sl);
}

static void test_icmp(void) {
    printf("icmp and ipv4 validation\n");
    uint8_t f[NET_FRAME_MAX + 64], data[1500];
    uint16_t n;

    for (int i = 0; i < (int)sizeof(data); i++) {
        data[i] = (uint8_t)(i * 7 + 1);
    }

    /* Echo with several payload sizes: empty, small, odd, largest possible */
    static const uint16_t sizes[] = {0, 1, 32, 33, 56, 1471, 1472};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        fresh_stack();
        learn_peer();
        ping(f, &n, IP_US, &MAC_US, 0xBEEF, (uint16_t)(100 + i), data, sizes[i]);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 1);
        if (g_cap.count == 1) {
            check_echo_reply(g_cap.frame[0], g_cap.len[0], 0xBEEF, (uint16_t)(100 + i), data, sizes[i]);
        }
    }
    CHECK_EQ(g_net.stats.icmp_echo_rx, 1);

    /* The sender is not in the ARP cache: the reply waits for ARP */
    fresh_stack();
    ping(f, &n, IP_US, &MAC_US, 1, 1, data, 32);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 1);
    CHECK_EQ(rd16(g_cap.frame[0] + 12), ETH_TYPE_ARP);
    n = build_arp(f, &MAC_US, &MAC_PEER, 2, &MAC_PEER, IP_PEER, &MAC_US, IP_US);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 2);
    if (g_cap.count == 2) {
        check_echo_reply(g_cap.frame[1], g_cap.len[1], 1, 1, data, 32);
    }

    /* Ethernet padding after a short packet is ignored */
    fresh_stack();
    learn_peer();
    ping(f, &n, IP_US, &MAC_US, 2, 2, data, 4);
    memset(f + n, 0xEE, 20);
    net_input(&g_net, f, (uint16_t)(n + 20));
    CHECK_EQ(g_cap.count, 1);
    if (g_cap.count == 1) {
        check_echo_reply(g_cap.frame[0], g_cap.len[0], 2, 2, data, 4);
    }

    /* A header with options (IHL = 6) is accepted; the reply has none */
    fresh_stack();
    learn_peer();
    {
        uint8_t seg[64];
        uint16_t sl = build_icmp_echo(seg, 8, 3, 3, data, 16);
        uint8_t *h = f + build_eth(f, &MAC_US, &MAC_PEER, ETH_TYPE_IP4);
        h[0] = 0x46;
        h[1] = 0;
        wr16(h + 2, (uint16_t)(24 + sl));
        wr16(h + 4, 1);
        wr16(h + 6, 0);
        h[8] = 64;
        h[9] = IP_PROTO_ICMP;
        wr16(h + 10, 0);
        wr32(h + 12, IP_PEER);
        wr32(h + 16, IP_US);
        memset(h + 20, 0x01, 4);    /* four no-operation options */
        wr16(h + 10, ref_cksum(h, 24));
        memcpy(h + 24, seg, sl);
        net_input(&g_net, f, (uint16_t)(14 + 24 + sl));
        CHECK_EQ(g_cap.count, 1);
        if (g_cap.count == 1) {
            check_echo_reply(g_cap.frame[0], g_cap.len[0], 3, 3, data, 16);
        }
    }

    /* Things that must not be answered */
    fresh_stack();
    learn_peer();

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    f[14 + 20 + 9] ^= 0x01;                         /* ICMP checksum now wrong */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
    CHECK_EQ(g_net.stats.rx_cksum_errors, 1);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    f[14 + 8] ^= 0x01;                              /* IP header checksum now wrong */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
    CHECK_EQ(g_net.stats.rx_cksum_errors, 2);

    ping(f, &n, IP_SUBNET_BCAST, &MAC_BCAST, 4, 4, data, 32);   /* broadcast ping */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);
    ping(f, &n, IP4_BROADCAST, &MAC_BCAST, 4, 4, data, 32);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_HOST7, &MAC_US, 4, 4, data, 32); /* our MAC, somebody else's IP */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_HOST7, 4, 4, data, 32); /* somebody else's MAC */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    f[14] = 0x55;                                   /* IP version 5 */
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    wr16(f + 14 + 6, 0x2000);                       /* "more fragments" */
    wr16(f + 14 + 10, 0);
    wr16(f + 14 + 10, ref_cksum(f + 14, 20));
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    wr16(f + 14 + 6, 0x0010);                       /* a later fragment */
    wr16(f + 14 + 10, 0);
    wr16(f + 14 + 10, ref_cksum(f + 14, 20));
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    wr16(f + 14 + 2, 2000);                         /* total length beyond the frame */
    wr16(f + 14 + 10, 0);
    wr16(f + 14 + 10, ref_cksum(f + 14, 20));
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    wr16(f + 14 + 2, 12);                           /* total length shorter than the header */
    wr16(f + 14 + 10, 0);
    wr16(f + 14 + 10, ref_cksum(f + 14, 20));
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    ping(f, &n, IP_US, &MAC_US, 4, 4, data, 32);
    f[14] = 0x44;                                   /* header length 16 */
    wr16(f + 14 + 10, 0);
    wr16(f + 14 + 10, ref_cksum(f + 14, 16));
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    {   /* source is our own address, or a broadcast */
        uint8_t seg[64];
        uint16_t sl = build_icmp_echo(seg, 8, 5, 5, data, 8);
        n = build_ip4(f, &MAC_US, &MAC_PEER, IP_US, IP_US, IP_PROTO_ICMP, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 0);
        n = build_ip4(f, &MAC_US, &MAC_PEER, IP4_BROADCAST, IP_US, IP_PROTO_ICMP, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 0);
        n = build_ip4(f, &MAC_US, &MAC_PEER, IP4(224, 0, 0, 1), IP_US, IP_PROTO_ICMP, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 0);
    }

    /* A valid request cut off at every possible length: never answered, never a crash */
    ping(f, &n, IP_US, &MAC_US, 6, 6, data, 32);
    for (uint16_t cut = 0; cut < n; cut++) {
        uint8_t copy[NET_FRAME_MAX];
        memcpy(copy, f, cut);       /* exact-size use, so the sanitizer sees any overrun */
        uint8_t *exact = malloc(cut ? cut : 1);
        memcpy(exact, copy, cut);
        net_input(&g_net, exact, cut);
        free(exact);
    }
    CHECK_EQ(g_cap.count, 0);

    /* Other ICMP types and an unknown protocol are ignored */
    {
        uint8_t seg[64];
        uint16_t sl = build_icmp_echo(seg, 0, 7, 7, data, 8);       /* an echo reply */
        n = build_ip4(f, &MAC_US, &MAC_PEER, IP_PEER, IP_US, IP_PROTO_ICMP, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 0);
        n = build_ip4(f, &MAC_US, &MAC_PEER, IP_PEER, IP_US, 47, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 0);
    }
}

/* ------------------------------------------------------------------ */

static struct {
    int calls;
    ip4_t src;
    uint16_t sport;
    uint16_t len;
    uint8_t data[NET_FRAME_MAX];
    int echo;
} g_udp;

static void udp_cb(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                   const uint8_t *data, uint16_t len) {
    g_udp.calls++;
    g_udp.src = src;
    g_udp.sport = sport;
    g_udp.len = len;
    memcpy(g_udp.data, data, len);
    if (g_udp.echo) {
        udp_send(n, s, src, sport, data, len);
    }
}

static uint16_t udp_frame(uint8_t *f, ip4_t src, ip4_t dst, const mac_t *eth_dst,
                          uint16_t sport, uint16_t dport, const uint8_t *data, uint16_t dlen) {
    uint8_t seg[NET_FRAME_MAX];
    uint16_t sl = build_udp(seg, src, dst, sport, dport, data, dlen);
    return build_ip4(f, eth_dst, &MAC_PEER, src, dst, IP_PROTO_UDP, seg, sl);
}

static void test_udp(void) {
    printf("udp\n");
    uint8_t f[NET_FRAME_MAX], data[1500];
    uint16_t n;

    for (int i = 0; i < (int)sizeof(data); i++) {
        data[i] = (uint8_t)(i * 13 + 5);
    }

    fresh_stack();
    learn_peer();
    memset(&g_udp, 0, sizeof(g_udp));
    g_udp.echo = 1;
    struct udp_sock *s = udp_bind(&g_net, 7, udp_cb, NULL);
    CHECK(s != NULL);

    /* A datagram reaches the socket and the echo goes back correctly */
    static const uint16_t sizes[] = {0, 1, 5, 512, 1471, 1472};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        capture_reset(&g_cap);
        g_udp.calls = 0;
        n = udp_frame(f, IP_PEER, IP_US, &MAC_US, 40000, 7, data, sizes[i]);
        net_input(&g_net, f, n);
        CHECK_EQ(g_udp.calls, 1);
        CHECK_EQ(g_udp.src, IP_PEER);
        CHECK_EQ(g_udp.sport, 40000);
        CHECK_EQ(g_udp.len, sizes[i]);
        CHECK(memcmp(g_udp.data, data, sizes[i]) == 0);
        CHECK_EQ(g_cap.count, 1);
        if (g_cap.count == 1) {
            const uint8_t *r = g_cap.frame[0];
            uint16_t want = (uint16_t)(14 + 20 + 8 + sizes[i]);
            CHECK_EQ(g_cap.len[0], want < 60 ? 60 : want);
            CHECK(memcmp(r, MAC_PEER.b, 6) == 0);
            const uint8_t *h = cap_ip(r);
            CHECK_EQ(h[9], IP_PROTO_UDP);
            CHECK_EQ(rd16(h + 2), 20 + 8 + sizes[i]);
            CHECK_EQ(ref_cksum(h, 20), 0);
            CHECK_EQ(rd32(h + 12), IP_US);
            CHECK_EQ(rd32(h + 16), IP_PEER);
            const uint8_t *u = cap_l4(r);
            CHECK_EQ(rd16(u), 7);
            CHECK_EQ(rd16(u + 2), 40000);
            CHECK_EQ(rd16(u + 4), 8 + sizes[i]);
            CHECK(rd16(u + 6) != 0);
            CHECK_EQ(ref_l4_cksum(IP_US, IP_PEER, IP_PROTO_UDP, u, (uint16_t)(8 + sizes[i])), 0);
            CHECK(memcmp(u + 8, data, sizes[i]) == 0);
        }
    }
    g_udp.echo = 0;

    /* Wrong checksum: dropped. No checksum (zero): accepted. */
    capture_reset(&g_cap);
    g_udp.calls = 0;
    n = udp_frame(f, IP_PEER, IP_US, &MAC_US, 40000, 7, data, 20);
    f[14 + 20 + 8 + 3] ^= 0x40;
    net_input(&g_net, f, n);
    CHECK_EQ(g_udp.calls, 0);
    CHECK_EQ(g_net.stats.rx_cksum_errors, 1);

    n = udp_frame(f, IP_PEER, IP_US, &MAC_US, 40000, 7, data, 20);
    wr16(f + 14 + 20 + 6, 0);
    net_input(&g_net, f, n);
    CHECK_EQ(g_udp.calls, 1);

    /* Bad length fields */
    g_udp.calls = 0;
    n = udp_frame(f, IP_PEER, IP_US, &MAC_US, 40000, 7, data, 20);
    wr16(f + 14 + 20 + 4, 100);     /* longer than the packet */
    net_input(&g_net, f, n);
    n = udp_frame(f, IP_PEER, IP_US, &MAC_US, 40000, 7, data, 20);
    wr16(f + 14 + 20 + 4, 7);       /* shorter than the header */
    net_input(&g_net, f, n);
    CHECK_EQ(g_udp.calls, 0);

    /* A broadcast datagram is delivered too */
    n = udp_frame(f, IP_PEER, IP4_BROADCAST, &MAC_BCAST, 40000, 7, data, 20);
    net_input(&g_net, f, n);
    CHECK_EQ(g_udp.calls, 1);

    /* No listener: ICMP "port unreachable" quoting the header and 8 bytes */
    capture_reset(&g_cap);
    n = udp_frame(f, IP_PEER, IP_US, &MAC_US, 40000, 9999, data, 20);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 1);
    CHECK_EQ(g_net.stats.udp_no_port, 1);
    if (g_cap.count == 1) {
        const uint8_t *r = g_cap.frame[0];
        const uint8_t *h = cap_ip(r);
        CHECK_EQ(h[9], IP_PROTO_ICMP);
        CHECK_EQ(rd16(h + 2), 20 + 8 + 28);
        CHECK_EQ(rd32(h + 16), IP_PEER);
        const uint8_t *c = cap_l4(r);
        CHECK_EQ(c[0], 3);
        CHECK_EQ(c[1], 3);
        CHECK_EQ(ref_cksum(c, 8 + 28), 0);
        CHECK(memcmp(c + 8, f + 14, 28) == 0);
    }
    /* ... but not for a broadcast */
    capture_reset(&g_cap);
    n = udp_frame(f, IP_PEER, IP_SUBNET_BCAST, &MAC_BCAST, 40000, 9999, data, 20);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 0);

    /* Binding rules */
    CHECK(udp_bind(&g_net, 7, udp_cb, NULL) == NULL);       /* taken */
    CHECK(udp_bind(&g_net, 0, udp_cb, NULL) == NULL);       /* invalid */
    struct udp_sock *extra[NET_UDP_SOCKETS];
    int bound = 0;
    for (int i = 0; i < NET_UDP_SOCKETS; i++) {
        extra[i] = udp_bind(&g_net, (uint16_t)(1000 + i), udp_cb, NULL);
        bound += extra[i] != NULL;
    }
    CHECK_EQ(bound, NET_UDP_SOCKETS - 1);                   /* one slot was in use */
    udp_close(s);
    CHECK(udp_bind(&g_net, 7, udp_cb, NULL) != NULL);       /* free again */

    /* Sending: size limit, closed socket */
    fresh_stack();
    learn_peer();
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP_PEER, 6000, data, 1473), -1);
    CHECK_EQ(g_cap.count, 0);
    CHECK_EQ(udp_send(&g_net, s, IP_PEER, 6000, data, 1472), 0);
    CHECK_EQ(g_cap.count, 1);
    CHECK_EQ(g_cap.len[0], 1514);
    udp_close(s);
    CHECK_EQ(udp_send(&g_net, s, IP_PEER, 6000, data, 10), -1);
    CHECK_EQ(udp_send(&g_net, NULL, IP_PEER, 6000, data, 10), -1);
}

/* ------------------------------------------------------------------ */

static void test_routing(void) {
    printf("routing and arp resolution\n");
    uint8_t f[NET_FRAME_MAX];
    static const uint8_t msg[] = "hello, coldfire";
    uint16_t n;

    /* Unknown neighbour: an ARP request goes out and the datagram waits */
    fresh_stack();
    struct udp_sock *s = udp_bind(&g_net, 5000, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP_HOST7, 6000, msg, sizeof(msg)), 0);
    CHECK_EQ(g_cap.count, 1);
    if (g_cap.count == 1) {
        const uint8_t *r = g_cap.frame[0];
        CHECK(memcmp(r, MAC_BCAST.b, 6) == 0);
        CHECK_EQ(rd16(r + 12), ETH_TYPE_ARP);
        CHECK_EQ(rd16(r + 14 + 6), 1);
        CHECK_EQ(rd32(r + 14 + 14), IP_US);
        CHECK_EQ(rd32(r + 14 + 24), IP_HOST7);
    }
    /* A second datagram while waiting does not repeat the request */
    CHECK_EQ(udp_send(&g_net, s, IP_HOST7, 6000, msg, sizeof(msg)), 0);
    CHECK_EQ(g_cap.count, 1);
    CHECK_EQ(g_net.stats.arp_unresolved, 1);    /* the first one was replaced */

    /* The reply releases the waiting datagram, addressed correctly */
    n = build_arp(f, &MAC_US, &MAC_HOST7, 2, &MAC_HOST7, IP_HOST7, &MAC_US, IP_US);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 2);
    if (g_cap.count == 2) {
        const uint8_t *r = g_cap.frame[1];
        CHECK(memcmp(r, MAC_HOST7.b, 6) == 0);
        CHECK(memcmp(r + 6, MAC_US.b, 6) == 0);
        CHECK_EQ(rd16(r + 12), ETH_TYPE_IP4);
        CHECK_EQ(rd32(cap_ip(r) + 16), IP_HOST7);
        const uint8_t *u = cap_l4(r);
        CHECK_EQ(ref_l4_cksum(IP_US, IP_HOST7, IP_PROTO_UDP, u, (uint16_t)(8 + sizeof(msg))), 0);
        CHECK(memcmp(u + 8, msg, sizeof(msg)) == 0);
    }
    /* From now on it goes straight out */
    CHECK_EQ(udp_send(&g_net, s, IP_HOST7, 6000, msg, sizeof(msg)), 0);
    CHECK_EQ(g_cap.count, 3);
    CHECK_EQ(rd16(g_cap.frame[2] + 12), ETH_TYPE_IP4);

    /* A destination on another network goes to the router's MAC address */
    fresh_stack();
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP4(8, 8, 8, 8), 53, msg, sizeof(msg)), 0);
    CHECK_EQ(g_cap.count, 1);
    CHECK_EQ(rd32(g_cap.frame[0] + 14 + 24), IP_PEER);      /* asks for the router */
    n = build_arp(f, &MAC_US, &MAC_PEER, 2, &MAC_PEER, IP_PEER, &MAC_US, IP_US);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 2);
    if (g_cap.count == 2) {
        CHECK(memcmp(g_cap.frame[1], MAC_PEER.b, 6) == 0);
        CHECK_EQ(rd32(cap_ip(g_cap.frame[1]) + 16), IP4(8, 8, 8, 8));
    }

    /* Without a router, off-link destinations cannot be reached */
    fresh_stack();
    net_set_ip4(&g_net, IP_US, IP_MASK, IP4_ANY);
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP4(8, 8, 8, 8), 53, msg, sizeof(msg)), -1);
    CHECK_EQ(g_cap.count, 0);

    /* Broadcasts need no ARP */
    fresh_stack();
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP4_BROADCAST, 6000, msg, sizeof(msg)), 0);
    CHECK_EQ(udp_send(&g_net, s, IP_SUBNET_BCAST, 6000, msg, sizeof(msg)), 0);
    CHECK_EQ(g_cap.count, 2);
    if (g_cap.count == 2) {
        CHECK(memcmp(g_cap.frame[0], MAC_BCAST.b, 6) == 0);
        CHECK(memcmp(g_cap.frame[1], MAC_BCAST.b, 6) == 0);
        CHECK_EQ(rd16(g_cap.frame[1] + 12), ETH_TYPE_IP4);
    }

    /* An unanswered request times out and takes the waiting datagram with it */
    fresh_stack();
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP_HOST7, 6000, msg, sizeof(msg)), 0);
    net_poll(&g_net, 1000 + NET_ARP_PENDING_MS - 1);
    CHECK_EQ(g_net.stats.arp_unresolved, 0);
    net_poll(&g_net, 1000 + NET_ARP_PENDING_MS);
    CHECK_EQ(g_net.stats.arp_unresolved, 1);
    n = build_arp(f, &MAC_US, &MAC_HOST7, 2, &MAC_HOST7, IP_HOST7, &MAC_US, IP_US);
    net_input(&g_net, f, n);
    CHECK_EQ(g_cap.count, 1);       /* only the request; nothing was released late */
    /* ... and the next datagram asks again */
    fresh_stack();
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    udp_send(&g_net, s, IP_HOST7, 6000, msg, sizeof(msg));
    net_poll(&g_net, 1000 + NET_ARP_PENDING_MS);
    udp_send(&g_net, s, IP_HOST7, 6000, msg, sizeof(msg));
    CHECK_EQ(g_cap.count, 2);
    CHECK_EQ(g_net.stats.arp_requests_tx, 2);

    /* A resolved entry expires after its lifetime, also across clock wrap-around */
    capture_reset(&g_cap);
    net_init(&g_net, &MAC_US, capture_tx, &g_cap);
    net_set_ip4(&g_net, IP_US, IP_MASK, IP_PEER);
    net_poll(&g_net, 0xFFFFFF00u);
    learn_peer();
    CHECK(arp_lookup(&g_net, IP_PEER) != NULL);
    net_poll(&g_net, (uint32_t)(0xFFFFFF00u + NET_ARP_TTL_MS - 1));  /* wraps past zero */
    CHECK(arp_lookup(&g_net, IP_PEER) != NULL);
    net_poll(&g_net, (uint32_t)(0xFFFFFF00u + NET_ARP_TTL_MS));
    CHECK(arp_lookup(&g_net, IP_PEER) == NULL);

    /* More neighbours than cache entries: the oldest is replaced, nothing breaks */
    fresh_stack();
    for (int i = 0; i < NET_ARP_ENTRIES + 3; i++) {
        mac_t m = {{0x02, 0, 0, 0, 1, (uint8_t)i}};
        net_poll(&g_net, 1000 + (uint32_t)i);
        n = build_arp(f, &MAC_BCAST, &m, 1, &m, IP4(192, 168, 50, 100 + i), &MAC_ZERO, IP_US);
        net_input(&g_net, f, n);
    }
    CHECK(arp_lookup(&g_net, IP4(192, 168, 50, 100)) == NULL);
    CHECK(arp_lookup(&g_net, IP4(192, 168, 50, 100 + NET_ARP_ENTRIES + 2)) != NULL);

    /* Before an address is set: only broadcasts go out, and a unicast
     * reply to our MAC address still comes in (as a DHCP offer does) */
    capture_reset(&g_cap);
    net_init(&g_net, &MAC_US, capture_tx, &g_cap);
    net_poll(&g_net, 1000);
    memset(&g_udp, 0, sizeof(g_udp));
    s = udp_bind(&g_net, 68, udp_cb, NULL);
    CHECK_EQ(udp_send(&g_net, s, IP_PEER, 67, msg, sizeof(msg)), -1);
    CHECK_EQ(udp_send(&g_net, s, IP4_BROADCAST, 67, msg, sizeof(msg)), 0);
    CHECK_EQ(g_cap.count, 1);
    if (g_cap.count == 1) {
        CHECK_EQ(rd32(cap_ip(g_cap.frame[0]) + 12), IP4_ANY);
        CHECK(memcmp(g_cap.frame[0], MAC_BCAST.b, 6) == 0);
    }
    n = udp_frame(f, IP_PEER, IP4(192, 168, 50, 77), &MAC_US, 67, 68, msg, sizeof(msg));
    net_input(&g_net, f, n);
    CHECK_EQ(g_udp.calls, 1);

    /* A driver that refuses the frame is reported and counted */
    fresh_stack();
    learn_peer();
    s = udp_bind(&g_net, 5000, udp_cb, NULL);
    g_cap.fail = 1;
    CHECK_EQ(udp_send(&g_net, s, IP_PEER, 6000, msg, sizeof(msg)), -1);
    CHECK_EQ(g_net.stats.tx_errors, 1);
}

/* ------------------------------------------------------------------ */
/* Two stacks joined by a wire                                         */
/* ------------------------------------------------------------------ */

struct wire_end {
    struct net net;
    struct wire_end *other;
    uint8_t q[16][NET_FRAME_MAX];
    uint16_t qlen[16];
    int head, tail;     /* frames waiting to be delivered to this end */
    int received;
    char last[64];
    int echo;
};

static int wire_tx(void *drv, const uint8_t *frame, uint16_t len) {
    struct wire_end *me = drv, *to = me->other;
    int next = (to->tail + 1) % 16;
    if (next == to->head) {
        return -1;
    }
    memcpy(to->q[to->tail], frame, len);
    to->qlen[to->tail] = len;
    to->tail = next;
    return 0;
}

static void wire_pump(struct wire_end *a, struct wire_end *b) {
    for (int guard = 0; guard < 100; guard++) {
        int moved = 0;
        struct wire_end *ends[2] = {a, b};
        for (int i = 0; i < 2; i++) {
            struct wire_end *e = ends[i];
            if (e->head != e->tail) {
                int slot = e->head;
                e->head = (e->head + 1) % 16;
                net_input(&e->net, e->q[slot], e->qlen[slot]);
                moved = 1;
            }
        }
        if (!moved) {
            return;
        }
    }
}

static void wire_cb(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                    const uint8_t *data, uint16_t len) {
    struct wire_end *e = s->user;
    e->received++;
    memset(e->last, 0, sizeof(e->last));
    memcpy(e->last, data, len < sizeof(e->last) - 1 ? len : sizeof(e->last) - 1);
    if (e->echo) {
        udp_send(n, s, src, sport, data, len);
    }
}

static void test_two_stacks(void) {
    printf("two stacks back to back\n");
    static struct wire_end a, b;
    static const mac_t mac_a = {{0x02, 0, 0, 0, 0, 0x0A}}, mac_b = {{0x02, 0, 0, 0, 0, 0x0B}};

    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.other = &b;
    b.other = &a;
    net_init(&a.net, &mac_a, wire_tx, &a);
    net_init(&b.net, &mac_b, wire_tx, &b);
    net_set_ip4(&a.net, IP4(10, 0, 0, 1), IP4(255, 255, 255, 0), IP4_ANY);
    net_set_ip4(&b.net, IP4(10, 0, 0, 2), IP4(255, 255, 255, 0), IP4_ANY);
    net_poll(&a.net, 5);
    net_poll(&b.net, 5);

    struct udp_sock *sa = udp_bind(&a.net, 5000, wire_cb, &a);
    struct udp_sock *sb = udp_bind(&b.net, 7, wire_cb, &b);
    b.echo = 1;

    /* Neither side knows the other's MAC address: ARP happens on its own */
    CHECK_EQ(udp_send(&a.net, sa, IP4(10, 0, 0, 2), 7, (const uint8_t *)"first", 5), 0);
    wire_pump(&a, &b);
    CHECK_EQ(b.received, 1);
    CHECK(strcmp(b.last, "first") == 0);
    CHECK_EQ(a.received, 1);
    CHECK(strcmp(a.last, "first") == 0);
    CHECK_EQ(a.net.stats.arp_requests_tx, 1);
    CHECK_EQ(b.net.stats.arp_replies_tx, 1);

    /* Later datagrams need no further ARP */
    for (int i = 0; i < 20; i++) {
        char msg[16];
        int len = snprintf(msg, sizeof(msg), "msg %d", i);
        CHECK_EQ(udp_send(&a.net, sa, IP4(10, 0, 0, 2), 7, (const uint8_t *)msg, (uint16_t)len), 0);
        wire_pump(&a, &b);
        CHECK(strcmp(a.last, msg) == 0);
    }
    CHECK_EQ(a.received, 21);
    CHECK_EQ(a.net.stats.arp_requests_tx, 1);
    CHECK_EQ(b.net.stats.arp_requests_tx, 0);   /* B learned A from A's request */
    CHECK_EQ(a.net.stats.rx_cksum_errors + b.net.stats.rx_cksum_errors, 0);
    (void)sb;
}

/* ------------------------------------------------------------------ */

static uint32_t g_rng = 12345;
static uint32_t rng(void) {
    g_rng = g_rng * 1664525u + 1013904223u;
    return g_rng >> 8;
}

static void test_fuzz(void) {
    printf("malformed input\n");
    uint8_t valid[4][NET_FRAME_MAX];
    uint16_t vlen[4];
    static uint8_t data[64];

    fresh_stack();
    learn_peer();
    memset(&g_udp, 0, sizeof(g_udp));
    g_udp.echo = 1;
    udp_bind(&g_net, 7, udp_cb, NULL);

    vlen[0] = build_arp(valid[0], &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    ping(valid[1], &vlen[1], IP_US, &MAC_US, 1, 1, data, 48);
    vlen[2] = udp_frame(valid[2], IP_PEER, IP_US, &MAC_US, 40000, 7, data, 48);
    vlen[3] = udp_frame(valid[3], IP_PEER, IP_US, &MAC_US, 40000, 9999, data, 48);

    /* Valid frames with a few bytes changed, at their exact length */
    const int rounds = 40000;
    for (int i = 0; i < rounds; i++) {
        int which = (int)(rng() % 4);
        uint16_t len = vlen[which];
        if (rng() % 4 == 0) {
            len = (uint16_t)(rng() % (unsigned)(len + 1));  /* sometimes cut short */
        }
        uint8_t *f = malloc(len ? len : 1);
        memcpy(f, valid[which], len);
        int flips = (int)(rng() % 4);
        for (int k = 0; k < flips && len; k++) {
            f[rng() % len] = (uint8_t)rng();
        }
        capture_reset(&g_cap);
        net_poll(&g_net, 1000 + (uint32_t)i);
        net_input(&g_net, f, len);
        free(f);
        if (g_cap.count > 2) {
            CHECK(!"one input frame produced more than two output frames");
            break;
        }
    }

    /* Entirely random frames */
    for (int i = 0; i < rounds; i++) {
        uint16_t len = (uint16_t)(rng() % 200);
        uint8_t *f = malloc(len ? len : 1);
        for (uint16_t k = 0; k < len; k++) {
            f[k] = (uint8_t)rng();
        }
        if (len >= 14 && rng() % 2) {
            memcpy(f, MAC_US.b, 6);
            wr16(f + 12, (rng() % 2) ? ETH_TYPE_IP4 : ETH_TYPE_ARP);
            if (len > 14) f[14] = 0x45;
        }
        net_input(&g_net, f, len);
        free(f);
    }
    CHECK(1);
    printf("  %d mutated and %d random frames: %u received, %u dropped, %u checksum errors\n",
           rounds, rounds, (unsigned)g_net.stats.rx_frames, (unsigned)g_net.stats.rx_dropped,
           (unsigned)g_net.stats.rx_cksum_errors);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    test_checksum();
    test_arp();
    test_icmp();
    test_udp();
    test_routing();
    test_two_stacks();
    test_fuzz();
    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
