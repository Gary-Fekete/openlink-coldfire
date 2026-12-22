/*
 * Host tests for the DHCP client, against a simulated server: acquiring an
 * address, retransmission, renewing, rebinding, expiry, refusals, replies
 * that must be ignored, and malformed replies.
 *
 * Built with AddressSanitizer and UndefinedBehaviorSanitizer (make test).
 */
#include "test_util.h"

static const mac_t MAC_US = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_SERVER = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};
static const mac_t MAC_ZERO = {{0, 0, 0, 0, 0, 0}};

#define IP_SERVER   IP4(192, 168, 50, 1)
#define IP_LEASED   IP4(192, 168, 50, 123)
#define IP_MASK     IP4(255, 255, 255, 0)
#define IP_DNS      IP4(192, 168, 50, 53)

static struct net g_net;
static struct capture g_cap;
static uint32_t g_now;
static int g_bound_events, g_lost_events;

static void on_dhcp(struct net *n, int bound) {
    (void)n;
    if (bound) g_bound_events++; else g_lost_events++;
}

/* The simulated server answers ARP requests for its address, as a live
 * machine would (g_server_arp = 0 makes it a dead one). The answer is fed
 * in after the stack has returned from transmitting. */
static int g_server_arp, g_arp_wanted;

static int test_tx(void *drv, const uint8_t *frame, uint16_t len) {
    if (len >= ETH_HDR_LEN + 28 && rd16(frame + 12) == ETH_TYPE_ARP &&
        rd16(frame + ETH_HDR_LEN + 6) == 1 && rd32(frame + ETH_HDR_LEN + 24) == IP_SERVER) {
        g_arp_wanted = 1;
    }
    return capture_tx(drv, frame, len);
}

static void server_arp(void) {
    if (g_arp_wanted && g_server_arp && g_net.ip != IP4_ANY) {
        uint8_t f[NET_FRAME_MAX];
        uint16_t n = build_arp(f, &MAC_US, &MAC_SERVER, 2, &MAC_SERVER, IP_SERVER, &MAC_US, g_net.ip);
        net_input(&g_net, f, n);
    }
    g_arp_wanted = 0;
}

static void advance(uint32_t ms) {
    while (ms) {
        uint32_t step = ms > 100 ? 100 : ms;
        g_now += step;
        ms -= step;
        net_poll(&g_net, g_now);
        server_arp();
    }
}

static void fresh_at(uint32_t start) {
    capture_reset(&g_cap);
    g_now = start;
    g_bound_events = g_lost_events = 0;
    g_server_arp = 1;
    g_arp_wanted = 0;
    net_init(&g_net, &MAC_US, test_tx, &g_cap);
    net_poll(&g_net, g_now);
}

static void fresh(void) { fresh_at(1000); }

/* ------------------------------------------------------------------ */
/* What the client sent, parsed independently of the stack             */
/* ------------------------------------------------------------------ */

struct sent {
    int found;
    int eth_broadcast, to_server_mac;
    ip4_t ip_src, ip_dst;
    int cksum_ok;
    uint16_t bootp_len;
    uint8_t op, htype, hlen;
    uint32_t xid;
    uint16_t secs, flags;
    ip4_t ciaddr, yiaddr;
    uint8_t chaddr[6];
    uint8_t type;
    int has_req, has_sid, has_cid, has_params, has_host, has_max, ended, bad_options;
    ip4_t req, sid;
    uint8_t cid[7];
    char host[64];
    uint16_t max_size;
};

/* Parse captured frame number idx if it is a DHCP message from the client */
static int parse_sent(int idx, struct sent *m) {
    memset(m, 0, sizeof(*m));
    if (idx >= g_cap.count) return 0;
    const uint8_t *f = g_cap.frame[idx];
    uint16_t flen = g_cap.len[idx];
    if (flen < ETH_HDR_LEN + 28 || rd16(f + 12) != ETH_TYPE_IP4 || f[ETH_HDR_LEN + 9] != IP_PROTO_UDP) return 0;
    const uint8_t *ip = f + ETH_HDR_LEN;
    const uint8_t *udp = ip + 20;
    if (rd16(udp) != 68 || rd16(udp + 2) != 67) return 0;
    uint16_t ulen = rd16(udp + 4);
    if (ulen < 8 || ETH_HDR_LEN + 20 + ulen > flen) return 0;

    m->found = 1;
    m->eth_broadcast = memcmp(f, MAC_BCAST.b, 6) == 0;
    m->to_server_mac = memcmp(f, MAC_SERVER.b, 6) == 0;
    m->ip_src = rd32(ip + 12);
    m->ip_dst = rd32(ip + 16);
    m->cksum_ok = ref_cksum(ip, 20) == 0 &&
                  ref_l4_cksum(m->ip_src, m->ip_dst, IP_PROTO_UDP, udp, ulen) == 0;
    const uint8_t *b = udp + 8;
    uint16_t blen = (uint16_t)(ulen - 8);
    m->bootp_len = blen;
    if (blen < 240) { m->bad_options = 1; return 1; }
    m->op = b[0]; m->htype = b[1]; m->hlen = b[2];
    m->xid = rd32(b + 4);
    m->secs = rd16(b + 8);
    m->flags = rd16(b + 10);
    m->ciaddr = rd32(b + 12);
    m->yiaddr = rd32(b + 16);
    memcpy(m->chaddr, b + 28, 6);
    if (rd32(b + 236) != 0x63825363u) { m->bad_options = 1; return 1; }
    for (uint16_t i = 240; i < blen;) {
        uint8_t code = b[i];
        if (code == 0) { i++; continue; }
        if (code == 255) { m->ended = 1; break; }
        if (i + 1 >= blen || i + 2 + b[i + 1] > blen) { m->bad_options = 1; break; }
        uint8_t l = b[i + 1];
        const uint8_t *v = b + i + 2;
        switch (code) {
            case 53: if (l == 1) m->type = v[0]; else m->bad_options = 1; break;
            case 50: if (l == 4) { m->has_req = 1; m->req = rd32(v); } else m->bad_options = 1; break;
            case 54: if (l == 4) { m->has_sid = 1; m->sid = rd32(v); } else m->bad_options = 1; break;
            case 61: if (l == 7) { m->has_cid = 1; memcpy(m->cid, v, 7); } else m->bad_options = 1; break;
            case 55: m->has_params = 1; break;
            case 12: if (l < 64) { m->has_host = 1; memcpy(m->host, v, l); } break;
            case 57: if (l == 2) { m->has_max = 1; m->max_size = rd16(v); } break;
            default: break;
        }
        i = (uint16_t)(i + 2 + l);
    }
    return 1;
}

/* The latest DHCP message among the captured frames */
static int last_sent(struct sent *m) {
    for (int i = g_cap.count - 1; i >= 0; i--) {
        if (parse_sent(i, m)) return 1;
    }
    memset(m, 0, sizeof(*m));
    return 0;
}

static int count_sent(void) {
    struct sent m;
    int c = 0;
    for (int i = 0; i < g_cap.count; i++) c += parse_sent(i, &m);
    return c;
}

/* ------------------------------------------------------------------ */
/* The simulated server                                                */
/* ------------------------------------------------------------------ */

struct reply {
    uint8_t type;
    uint32_t xid;
    ip4_t yiaddr, server, mask, router, dns;
    uint32_t lease, t1, t2;
    int has_lease, has_t1, has_t2, no_server_id;
    const mac_t *chaddr;
    ip4_t ip_dst;       /* 0 = unicast to yiaddr */
};

static struct reply reply_for(const struct sent *m, uint8_t type) {
    struct reply r;
    memset(&r, 0, sizeof(r));
    r.type = type;
    r.xid = m->xid;
    r.yiaddr = IP_LEASED;
    r.server = IP_SERVER;
    r.mask = IP_MASK;
    r.router = IP_SERVER;
    r.dns = IP_DNS;
    r.lease = 600;
    r.has_lease = 1;
    r.chaddr = &MAC_US;
    return r;
}

static uint8_t *opt32(uint8_t *p, uint8_t code, uint32_t v) {
    *p++ = code; *p++ = 4; wr32(p, v);
    return p + 4;
}

static uint16_t build_reply(uint8_t *b, const struct reply *r) {
    memset(b, 0, 300);
    b[0] = 2; b[1] = 1; b[2] = 6;
    wr32(b + 4, r->xid);
    wr32(b + 16, r->type == 6 ? 0 : r->yiaddr);
    wr32(b + 20, r->server);
    memcpy(b + 28, r->chaddr->b, 6);
    wr32(b + 236, 0x63825363u);
    uint8_t *p = b + 240;
    *p++ = 53; *p++ = 1; *p++ = r->type;
    if (!r->no_server_id) p = opt32(p, 54, r->server);
    if (r->type != 6) {
        if (r->has_lease) p = opt32(p, 51, r->lease);
        if (r->has_t1) p = opt32(p, 58, r->t1);
        if (r->has_t2) p = opt32(p, 59, r->t2);
        if (r->mask) p = opt32(p, 1, r->mask);
        if (r->router) p = opt32(p, 3, r->router);
        if (r->dns) p = opt32(p, 6, r->dns);
    }
    *p++ = 255;
    uint16_t len = (uint16_t)(p - b);
    return len < 300 ? 300 : len;
}

static void deliver_bootp(const uint8_t *b, uint16_t blen, ip4_t ip_dst) {
    uint8_t seg[NET_FRAME_MAX], f[NET_FRAME_MAX];
    uint16_t slen = build_udp(seg, IP_SERVER, ip_dst, 67, 68, b, blen);
    uint16_t n = build_ip4(f, ip_dst == IP4_BROADCAST ? &MAC_BCAST : &MAC_US, &MAC_SERVER,
                           IP_SERVER, ip_dst, IP_PROTO_UDP, seg, slen);
    net_input(&g_net, f, n);
}

static void deliver(const struct reply *r) {
    uint8_t b[600];
    uint16_t len = build_reply(b, r);
    deliver_bootp(b, len, r->ip_dst ? r->ip_dst : r->yiaddr);
    server_arp();
}

/* Let the client learn the server's MAC address */
static void learn_server(void) {
    uint8_t f[NET_FRAME_MAX];
    uint16_t n = build_arp(f, &MAC_BCAST, &MAC_SERVER, 1, &MAC_SERVER, IP_SERVER, &MAC_ZERO, g_net.ip);
    net_input(&g_net, f, n);
}

/* Go through DISCOVER, OFFER, REQUEST, ACK with the given lease */
static void acquire(uint32_t lease) {
    struct sent m;
    struct reply r;
    CHECK_EQ(dhcp_start(&g_net, on_dhcp), 0);
    last_sent(&m);
    r = reply_for(&m, 2); r.lease = lease;
    deliver(&r);
    last_sent(&m);
    r = reply_for(&m, 5); r.lease = lease;
    deliver(&r);
    learn_server();
    capture_reset(&g_cap);
}

/* ------------------------------------------------------------------ */

static void test_acquire(void) {
    printf("dhcp: acquiring an address\n");
    struct sent m, m2;
    struct reply r;

    fresh();
    CHECK_EQ(dhcp_bound(&g_net), 0);
    CHECK_EQ(dhcp_start(&g_net, on_dhcp), 0);

    /* DISCOVER: a broadcast from no address, well formed */
    CHECK_EQ(count_sent(), 1);
    CHECK(parse_sent(0, &m));
    CHECK(m.eth_broadcast);
    CHECK_EQ(m.ip_src, IP4_ANY);
    CHECK_EQ(m.ip_dst, IP4_BROADCAST);
    CHECK(m.cksum_ok);
    CHECK(m.bootp_len >= 300);
    CHECK_EQ(m.op, 1); CHECK_EQ(m.htype, 1); CHECK_EQ(m.hlen, 6);
    CHECK_EQ(m.type, 1);
    CHECK_EQ(m.ciaddr, 0); CHECK_EQ(m.yiaddr, 0);
    CHECK(memcmp(m.chaddr, MAC_US.b, 6) == 0);
    CHECK(m.has_cid && m.cid[0] == 1 && memcmp(m.cid + 1, MAC_US.b, 6) == 0);
    CHECK(m.has_params && m.has_max && m.ended && !m.bad_options);
    CHECK(!m.has_req && !m.has_sid);
    CHECK_EQ(m.max_size, 1500);
#ifdef NET_DHCP_HOSTNAME
    CHECK(m.has_host && strcmp(m.host, NET_DHCP_HOSTNAME) == 0);
#endif
    CHECK_EQ(g_net.ip, IP4_ANY);

    /* OFFER -> REQUEST, still a broadcast, naming the address and the server */
    capture_reset(&g_cap);
    r = reply_for(&m, 2);
    deliver(&r);
    CHECK_EQ(count_sent(), 1);
    CHECK(last_sent(&m2));
    CHECK_EQ(m2.type, 3);
    CHECK(m2.eth_broadcast && m2.ip_src == IP4_ANY && m2.ip_dst == IP4_BROADCAST && m2.cksum_ok);
    CHECK_EQ(m2.xid, m.xid);
    CHECK_EQ(m2.ciaddr, 0);
    CHECK(m2.has_req && m2.req == IP_LEASED);
    CHECK(m2.has_sid && m2.sid == IP_SERVER);
    CHECK(m2.ended && !m2.bad_options);
    CHECK_EQ(g_net.ip, IP4_ANY);             /* not ours until acknowledged */
    CHECK_EQ(g_bound_events, 0);

    /* a second offer, from another server, changes nothing */
    capture_reset(&g_cap);
    r = reply_for(&m, 2); r.server = IP4(192, 168, 50, 9); r.yiaddr = IP4(192, 168, 50, 200);
    deliver(&r);
    CHECK_EQ(count_sent(), 0);

    /* ACK -> the address is in use and announced */
    r = reply_for(&m2, 5);
    deliver(&r);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_net.netmask, IP_MASK);
    CHECK_EQ(g_net.gateway, IP_SERVER);
    CHECK_EQ(g_net.dhcp.dns, IP_DNS);
    CHECK_EQ(g_net.dhcp.lease_s, 600);
    CHECK_EQ(g_net.dhcp.t1_s, 300);
    CHECK_EQ(g_net.dhcp.t2_s, 525);
    CHECK_EQ(dhcp_bound(&g_net), 1);
    CHECK_EQ(g_bound_events, 1);
    CHECK_EQ(g_lost_events, 0);
    CHECK_EQ(g_cap.count, 1);               /* the announcement (gratuitous ARP) */
    CHECK(rd16(g_cap.frame[0] + 12) == ETH_TYPE_ARP && rd32(g_cap.frame[0] + ETH_HDR_LEN + 14) == IP_LEASED);

    /* it now answers ping on that address */
    capture_reset(&g_cap);
    {
        uint8_t seg[64], f[NET_FRAME_MAX];
        learn_server();
        capture_reset(&g_cap);
        uint16_t sl = build_icmp_echo(seg, 8, 1, 1, (const uint8_t *)"abcd", 4);
        uint16_t n = build_ip4(f, &MAC_US, &MAC_SERVER, IP_SERVER, IP_LEASED, IP_PROTO_ICMP, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 1);
    }

    /* a repeated ACK while bound is ignored */
    capture_reset(&g_cap);
    r = reply_for(&m2, 5); r.lease = 5;
    deliver(&r);
    CHECK_EQ(g_net.dhcp.lease_s, 600);
    CHECK_EQ(g_bound_events, 1);

    /* The offer and the ACK may also come as broadcasts */
    fresh();
    dhcp_start(&g_net, on_dhcp);
    last_sent(&m);
    r = reply_for(&m, 2); r.ip_dst = IP4_BROADCAST;
    deliver(&r);
    last_sent(&m);
    CHECK_EQ(m.type, 3);
    r = reply_for(&m, 5); r.ip_dst = IP4_BROADCAST;
    deliver(&r);
    CHECK_EQ(g_net.ip, IP_LEASED);

    /* An address set by hand stays in use as a fallback while the client
     * asks, and is replaced when a server answers */
    fresh();
    net_set_ip4(&g_net, IP4(192, 168, 50, 2), IP_MASK, IP4_ANY);
    CHECK_EQ(dhcp_start(&g_net, on_dhcp), 0);
    CHECK_EQ(g_net.ip, IP4(192, 168, 50, 2));
    CHECK_EQ(g_lost_events, 0);
    CHECK_EQ(dhcp_bound(&g_net), 0);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    CHECK_EQ(m.ip_src, IP4_ANY);            /* still from no address */
    CHECK_EQ(m.ciaddr, 0);
    CHECK_EQ(m.flags, 0x8000);              /* and the reply must be a broadcast */
    CHECK(m.cksum_ok);
    {   /* the fallback address answers ping meanwhile */
        uint8_t seg[64], f[NET_FRAME_MAX];
        uint16_t n = build_arp(f, &MAC_BCAST, &MAC_SERVER, 1, &MAC_SERVER, IP_SERVER, &MAC_ZERO, g_net.ip);
        net_input(&g_net, f, n);
        capture_reset(&g_cap);
        uint16_t sl = build_icmp_echo(seg, 8, 1, 1, (const uint8_t *)"abcd", 4);
        n = build_ip4(f, &MAC_US, &MAC_SERVER, IP_SERVER, IP4(192, 168, 50, 2), IP_PROTO_ICMP, seg, sl);
        net_input(&g_net, f, n);
        CHECK_EQ(g_cap.count, 1);
    }
    capture_reset(&g_cap);
    advance(5500);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    r = reply_for(&m, 2); r.ip_dst = IP4_BROADCAST;
    deliver(&r);
    last_sent(&m2);
    CHECK_EQ(m2.type, 3);
    CHECK_EQ(m2.ip_src, IP4_ANY);
    CHECK_EQ(m2.ciaddr, 0);
    CHECK_EQ(m2.flags, 0x8000);
    CHECK(m2.has_req && m2.req == IP_LEASED);
    CHECK_EQ(g_net.ip, IP4(192, 168, 50, 2));
    r = reply_for(&m2, 5); r.ip_dst = IP4_BROADCAST;
    deliver(&r);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_net.gateway, IP_SERVER);
    CHECK_EQ(g_bound_events, 1);
    CHECK_EQ(dhcp_bound(&g_net), 1);
    /* with a lease, the flag is no longer set */
    capture_reset(&g_cap);
    advance(301000);
    last_sent(&m);
    CHECK_EQ(m.type, 3);
    CHECK_EQ(m.flags, 0);
    CHECK_EQ(m.ip_src, IP_LEASED);
    /* when the lease is lost the interface has no address, and the
     * DISCOVER that follows comes from none even if the application sets
     * the fallback again at once */
    capture_reset(&g_cap);
    r = reply_for(&m, 6);
    deliver(&r);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_lost_events, 1);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    CHECK_EQ(m.ip_src, IP4_ANY);
    CHECK_EQ(m.flags, 0);

    /* Without a fallback no broadcast is asked for */
    fresh();
    dhcp_start(&g_net, on_dhcp);
    last_sent(&m);
    CHECK_EQ(m.flags, 0);

    /* No free UDP socket: it says so */
    fresh();
    for (int i = 0; i < NET_UDP_SOCKETS; i++) {
        CHECK(udp_bind(&g_net, (uint16_t)(5000 + i), NULL, NULL) != NULL);
    }
    CHECK_EQ(dhcp_start(&g_net, on_dhcp), -1);
    CHECK_EQ(count_sent(), 0);
}

static void test_retransmit(void) {
    printf("dhcp: no answer\n");
    struct sent m, first;

    fresh();
    dhcp_start(&g_net, on_dhcp);
    last_sent(&first);

    /* DISCOVER is repeated after about 4, 8, 16, 32, 64, 64 ... seconds
     * (each with up to a second of jitter), under the same number */
    static const uint32_t gaps[] = {4000, 8000, 16000, 32000, 64000, 64000, 64000};
    uint32_t sent_at = g_now;
    for (unsigned i = 0; i < sizeof(gaps) / sizeof(gaps[0]); i++) {
        uint32_t waited = 0;
        capture_reset(&g_cap);
        while (count_sent() == 0 && waited < 100000) {
            advance(100);
            waited = g_now - sent_at;
        }
        CHECK(waited >= gaps[i] && waited <= gaps[i] + 1100);
        CHECK_EQ(count_sent(), 1);
        last_sent(&m);
        CHECK_EQ(m.type, 1);
        CHECK_EQ(m.xid, first.xid);
        CHECK(m.cksum_ok);
        sent_at = g_now;
    }
    CHECK(m.secs > 0);
    CHECK_EQ(g_net.ip, IP4_ANY);

    /* A late offer to an old DISCOVER of the same exchange is still good */
    capture_reset(&g_cap);
    struct reply r = reply_for(&first, 2);
    deliver(&r);
    last_sent(&m);
    CHECK_EQ(m.type, 3);

    /* The chosen server never confirms: REQUEST is repeated, then the
     * client starts over with a new DISCOVER under a new number */
    int requests = 0, discovers = 0;
    uint32_t new_xid = 0;
    for (int s = 0; s < 120 && !discovers; s++) {
        capture_reset(&g_cap);
        advance(1000);
        if (last_sent(&m)) {
            if (m.type == 3) requests++;
            if (m.type == 1) { discovers++; new_xid = m.xid; }
        }
    }
    CHECK_EQ(requests, 3);
    CHECK_EQ(discovers, 1);
    CHECK(new_xid != first.xid);
    CHECK_EQ(g_net.ip, IP4_ANY);

    /* The transmit path failing does not stop it trying */
    fresh();
    g_cap.fail = 1;
    CHECK_EQ(dhcp_start(&g_net, on_dhcp), 0);
    advance(6000);
    g_cap.fail = 0;
    capture_reset(&g_cap);
    advance(10000);
    CHECK(count_sent() >= 1);
}

static void test_ignored(void) {
    printf("dhcp: replies that must be ignored\n");
    struct sent m, m2;
    struct reply r;
    static const mac_t other = {{0x02, 0, 0, 0, 0, 0x55}};

    fresh();
    dhcp_start(&g_net, on_dhcp);
    last_sent(&m);
    capture_reset(&g_cap);

    r = reply_for(&m, 2); r.xid ^= 1; deliver(&r);                  /* another exchange */
    r = reply_for(&m, 2); r.chaddr = &other; deliver(&r);           /* for another client */
    r = reply_for(&m, 5); deliver(&r);                              /* ACK without a REQUEST */
    r = reply_for(&m, 6); deliver(&r);                              /* NAK without a REQUEST */
    r = reply_for(&m, 2); r.no_server_id = 1; r.server = 0; deliver(&r);    /* nobody to answer */
    static const ip4_t bad_addr[] = {IP4(0, 0, 0, 0), IP4(255, 255, 255, 255), IP4(127, 0, 0, 1),
                                     IP4(224, 0, 0, 1), IP4(240, 1, 2, 3), IP4(0, 1, 2, 3)};
    for (unsigned i = 0; i < sizeof(bad_addr) / sizeof(bad_addr[0]); i++) {
        r = reply_for(&m, 2); r.yiaddr = bad_addr[i]; r.ip_dst = IP4_BROADCAST; deliver(&r);
    }
    {   /* a request (op 1) echoed back, a bad magic number, a wrong source port */
        uint8_t b[600];
        r = reply_for(&m, 2);
        uint16_t len = build_reply(b, &r);
        b[0] = 1; deliver_bootp(b, len, IP_LEASED); b[0] = 2;
        b[236] ^= 0xFF; deliver_bootp(b, len, IP_LEASED); b[236] ^= 0xFF;
        b[1] = 6; deliver_bootp(b, len, IP_LEASED); b[1] = 1;
        b[2] = 16; deliver_bootp(b, len, IP_LEASED); b[2] = 6;
        uint8_t seg[NET_FRAME_MAX], f[NET_FRAME_MAX];
        uint16_t slen = build_udp(seg, IP_SERVER, IP_LEASED, 1067, 68, b, len);
        uint16_t n = build_ip4(f, &MAC_US, &MAC_SERVER, IP_SERVER, IP_LEASED, IP_PROTO_UDP, seg, slen);
        net_input(&g_net, f, n);
        /* cut short anywhere before the server has named itself (the
         * options start at 240: message type, then the server) */
        for (uint16_t cut = 0; cut < 249; cut++) deliver_bootp(b, cut, IP_LEASED);
    }
    CHECK_EQ(count_sent(), 0);
    CHECK_EQ(g_net.dhcp.state, DHCP_SELECTING);
    CHECK_EQ(g_net.ip, IP4_ANY);

    /* Options that run past the end, or have no length */
    {
        uint8_t b[600];
        r = reply_for(&m, 2);
        build_reply(b, &r);
        b[240 + 3 + 1] = 200;       /* length of the server-id option: far too long */
        deliver_bootp(b, 250, IP_LEASED);
        build_reply(b, &r);
        deliver_bootp(b, 240 + 3 + 1, IP_LEASED);   /* cut after an option code */
    }
    CHECK_EQ(g_net.dhcp.state, DHCP_SELECTING);

    /* While waiting for the ACK: one from another server, for another
     * address, without a lease or with a lease of zero is not accepted */
    r = reply_for(&m, 2); deliver(&r);
    last_sent(&m2);
    CHECK_EQ(m2.type, 3);
    r = reply_for(&m2, 5); r.server = IP4(192, 168, 50, 9); deliver(&r);
    r = reply_for(&m2, 5); r.yiaddr = IP4(192, 168, 50, 200); deliver(&r);
    r = reply_for(&m2, 5); r.has_lease = 0; deliver(&r);
    r = reply_for(&m2, 5); r.lease = 0; deliver(&r);
    r = reply_for(&m2, 6); r.server = IP4(192, 168, 50, 9); deliver(&r);    /* NAK from a stranger */
    r = reply_for(&m2, 2); deliver(&r);                                     /* the offer again */
    CHECK_EQ(g_net.dhcp.state, DHCP_REQUESTING);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_bound_events, 0);

    /* A refusal from the chosen server: start over with a new number */
    capture_reset(&g_cap);
    r = reply_for(&m2, 6); deliver(&r);
    CHECK_EQ(g_net.dhcp.state, DHCP_SELECTING);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    CHECK(m.xid != m2.xid);

    /* Odd but usable settings: a mask that is not one, a router elsewhere,
     * renewal times that make no sense */
    fresh();
    dhcp_start(&g_net, on_dhcp);
    last_sent(&m);
    r = reply_for(&m, 2); deliver(&r);
    last_sent(&m);
    r = reply_for(&m, 5);
    r.mask = IP4(255, 0, 255, 0); r.router = IP4(10, 0, 0, 1); r.dns = IP4(127, 0, 0, 1);
    r.has_t1 = r.has_t2 = 1; r.t1 = 900; r.t2 = 100;
    deliver(&r);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_net.netmask, IP4(255, 255, 255, 0));
    CHECK_EQ(g_net.gateway, IP4_ANY);
    CHECK_EQ(g_net.dhcp.dns, IP4_ANY);
    CHECK_EQ(g_net.dhcp.t1_s, 300);
    CHECK_EQ(g_net.dhcp.t2_s, 525);

    /* The server's own renewal times are used when they make sense */
    fresh();
    dhcp_start(&g_net, on_dhcp);
    last_sent(&m);
    r = reply_for(&m, 2); deliver(&r);
    last_sent(&m);
    r = reply_for(&m, 5); r.has_t1 = r.has_t2 = 1; r.t1 = 100; r.t2 = 400;
    deliver(&r);
    CHECK_EQ(g_net.dhcp.t1_s, 100);
    CHECK_EQ(g_net.dhcp.t2_s, 400);
}

static void test_renew(void) {
    printf("dhcp: renewing, rebinding and losing the lease\n");
    struct sent m;
    struct reply r;

    /* Renewal at half the lease: straight to the server, from our address */
    fresh();
    acquire(600);
    advance(299000);
    CHECK_EQ(count_sent(), 0);
    advance(1500);
    CHECK_EQ(count_sent(), 1);
    last_sent(&m);
    CHECK_EQ(m.type, 3);
    CHECK(m.to_server_mac && !m.eth_broadcast);
    CHECK_EQ(m.ip_src, IP_LEASED);
    CHECK_EQ(m.ip_dst, IP_SERVER);
    CHECK_EQ(m.ciaddr, IP_LEASED);
    CHECK(!m.has_req && !m.has_sid);        /* not allowed in a renewal */
    CHECK(m.cksum_ok && m.ended && !m.bad_options);
    CHECK_EQ(g_net.dhcp.state, DHCP_RENEWING);

    /* The server extends the lease: nothing changes for the application */
    r = reply_for(&m, 5); r.lease = 1000; r.router = IP4(192, 168, 50, 254);
    deliver(&r);
    CHECK_EQ(g_net.dhcp.state, DHCP_BOUND);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_net.gateway, IP4(192, 168, 50, 254));    /* but new settings are taken */
    CHECK_EQ(g_net.dhcp.lease_s, 1000);
    CHECK_EQ(g_net.dhcp.renewals, 1);
    CHECK_EQ(g_bound_events, 1);
    CHECK_EQ(g_lost_events, 0);
    capture_reset(&g_cap);
    advance(499000);
    CHECK_EQ(count_sent(), 0);              /* the clock started again */
    advance(1500);
    CHECK_EQ(count_sent(), 1);

    /* Many renewals in a row */
    fresh();
    acquire(120);
    for (int i = 0; i < 50; i++) {
        capture_reset(&g_cap);
        advance(61000);
        if (!last_sent(&m)) break;
        r = reply_for(&m, 5); r.lease = 120;
        deliver(&r);
    }
    CHECK_EQ(g_net.dhcp.renewals, 50);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_bound_events, 1);

    /* The server is silent. Renewal is repeated, at 7/8 of the lease the
     * request goes to everybody, and at the end the address is given up. */
    fresh();
    acquire(600);
    int unicast = 0, broadcast = 0, discover = 0;
    uint32_t first_broadcast_s = 0, lost_s = 0;
    for (uint32_t s = 1; s <= 640; s++) {
        capture_reset(&g_cap);
        advance(1000);
        for (int i = 0; i < g_cap.count; i++) {
            if (!parse_sent(i, &m)) continue;
            if (m.type == 3 && !m.eth_broadcast) unicast++;
            if (m.type == 3 && m.eth_broadcast) {
                if (!broadcast) first_broadcast_s = s;
                broadcast++;
                CHECK_EQ(m.ciaddr, IP_LEASED);
                CHECK_EQ(m.ip_src, IP_LEASED);
                CHECK_EQ(m.ip_dst, IP4_BROADCAST);
                CHECK(!m.has_req && !m.has_sid);
            }
            if (m.type == 1) discover++;
        }
        if (g_lost_events && !lost_s) lost_s = s;
        if (s == 590) CHECK_EQ(g_net.ip, IP_LEASED);   /* still usable until the end */
    }
    CHECK(unicast >= 2 && unicast <= 5);
    CHECK(broadcast >= 1 && broadcast <= 3);
    CHECK(first_broadcast_s >= 525 && first_broadcast_s <= 527);
    CHECK(lost_s >= 600 && lost_s <= 602);
    CHECK_EQ(g_lost_events, 1);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_net.netmask, IP4_ANY);
    CHECK_EQ(g_net.gateway, IP4_ANY);
    CHECK_EQ(dhcp_bound(&g_net), 0);
    CHECK(discover >= 1);                   /* and it looks for a server again */

    /* The server is gone altogether (no answer to ARP either): the
     * renewals cannot even be sent, the broadcasts can, the end is the same */
    fresh();
    acquire(600);
    g_server_arp = 0;
    unicast = broadcast = 0;
    for (uint32_t sec = 1; sec <= 605; sec++) {
        capture_reset(&g_cap);
        advance(1000);
        for (int i = 0; i < g_cap.count; i++) {
            if (!parse_sent(i, &m)) continue;
            if (m.type == 3 && !m.eth_broadcast) unicast++;
            if (m.type == 3 && m.eth_broadcast) broadcast++;
        }
    }
    CHECK_EQ(unicast, 0);
    CHECK(broadcast >= 1);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_lost_events, 1);

    /* ... which can then give it a (different) address */
    fresh();
    acquire(600);
    advance(601000);
    CHECK_EQ(g_net.ip, IP4_ANY);
    capture_reset(&g_cap);
    advance(70000);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    r = reply_for(&m, 2); r.yiaddr = IP4(192, 168, 50, 77); deliver(&r);
    last_sent(&m);
    r = reply_for(&m, 5); r.yiaddr = IP4(192, 168, 50, 77); deliver(&r);
    CHECK_EQ(g_net.ip, IP4(192, 168, 50, 77));
    CHECK_EQ(g_bound_events, 2);

    /* An answer while rebinding, from any server, keeps the address */
    fresh();
    acquire(600);
    advance(560000);
    CHECK_EQ(g_net.dhcp.state, DHCP_REBINDING);
    last_sent(&m);
    r = reply_for(&m, 5); r.server = IP4(192, 168, 50, 9);
    deliver(&r);
    CHECK_EQ(g_net.dhcp.state, DHCP_BOUND);
    CHECK_EQ(g_net.dhcp.server, IP4(192, 168, 50, 9));
    CHECK_EQ(g_lost_events, 0);

    /* The server refuses the renewal: the address goes at once */
    fresh();
    acquire(600);
    advance(301000);
    last_sent(&m);
    capture_reset(&g_cap);
    r = reply_for(&m, 6);
    deliver(&r);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_lost_events, 1);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    CHECK_EQ(m.ip_src, IP4_ANY);

    /* An ACK for a different address during renewal is not taken */
    fresh();
    acquire(600);
    advance(301000);
    last_sent(&m);
    r = reply_for(&m, 5); r.yiaddr = IP4(192, 168, 50, 200);
    deliver(&r);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_net.dhcp.state, DHCP_RENEWING);

    /* A lease for ever is never renewed */
    fresh();
    acquire(0xFFFFFFFFu);
    CHECK_EQ(g_net.ip, IP_LEASED);
    for (int i = 0; i < 200; i++) advance(3600000);     /* more than eight days */
    CHECK_EQ(count_sent(), 0);
    CHECK_EQ(g_net.dhcp.state, DHCP_BOUND);

    /* A long lease: a day, renewed after twelve hours */
    fresh();
    acquire(86400);
    for (int i = 0; i < 43190; i++) { g_now += 1000; net_poll(&g_net, g_now); }
    CHECK_EQ(count_sent(), 0);
    advance(12000);
    CHECK_EQ(count_sent(), 1);

    /* The millisecond clock wrapping round in the middle of a lease */
    fresh_at(0xFFFFFFFFu - 100000u);
    acquire(600);
    advance(299000);
    CHECK_EQ(count_sent(), 0);
    advance(1500);
    CHECK_EQ(count_sent(), 1);
    CHECK(g_now < 0x80000000u);             /* it did wrap */
    last_sent(&m);
    r = reply_for(&m, 5);
    deliver(&r);
    CHECK_EQ(g_net.dhcp.renewals, 1);

    /* The clock jumping far ahead (a long pause in polling) */
    fresh();
    acquire(600);
    g_now += 3000000;
    net_poll(&g_net, g_now);
    net_poll(&g_net, g_now);
    net_poll(&g_net, g_now);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_lost_events, 1);

    /* Starting again while bound (the link came back): the address is
     * dropped and asked for anew */
    fresh();
    acquire(600);
    CHECK_EQ(dhcp_start(&g_net, on_dhcp), 0);
    CHECK_EQ(g_net.ip, IP4_ANY);
    CHECK_EQ(g_lost_events, 1);
    last_sent(&m);
    CHECK_EQ(m.type, 1);
    r = reply_for(&m, 2); deliver(&r);
    last_sent(&m);
    r = reply_for(&m, 5); deliver(&r);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(g_bound_events, 2);
    {   /* and it still uses a single UDP socket */
        int used = 0;
        for (int i = 0; i < NET_UDP_SOCKETS; i++) used += g_net.udp[i].port != 0;
        CHECK_EQ(used, 1);
    }

    /* Stopping: the address stays, nothing more is sent, the socket is free */
    capture_reset(&g_cap);
    dhcp_stop(&g_net);
    advance(700000);
    CHECK_EQ(count_sent(), 0);
    CHECK_EQ(g_net.ip, IP_LEASED);
    CHECK_EQ(dhcp_bound(&g_net), 0);
    {
        int used = 0;
        for (int i = 0; i < NET_UDP_SOCKETS; i++) used += g_net.udp[i].port != 0;
        CHECK_EQ(used, 0);
    }
}

/* What must hold whatever a server sends */
static int sane(void) {
    const struct dhcp_client *d = &g_net.dhcp;
    uint32_t inv = ~g_net.netmask;
    if (d->state > DHCP_REBINDING) return 0;
    if (g_net.ip != IP4_ANY) {
        uint32_t top = g_net.ip >> 24;
        if (top == 0 || top == 127 || top >= 224) return 0;
        if (g_net.netmask == 0 || (inv & (inv + 1)) != 0) return 0;
        if (g_net.gateway != IP4_ANY && ((g_net.gateway ^ g_net.ip) & g_net.netmask) != 0) return 0;
        if (d->lease_s != 0xFFFFFFFFu && !(d->t1_s < d->t2_s && d->t2_s < d->lease_s) && d->lease_s > 8) return 0;
    } else if (dhcp_bound(&g_net)) {
        return 0;
    }
    return 1;
}

static void test_hostile(void) {
    printf("dhcp: malformed and hostile replies\n");
    struct sent m;
    uint8_t b[700];
    unsigned insane = 0, bound = 0;
    unsigned states[DHCP_REBINDING + 1] = {0};
    const int rounds = 300000;

    srand(20261222);
    fresh();
    dhcp_start(&g_net, on_dhcp);
    for (int i = 0; i < rounds; i++) {
        /* A reply to whatever the client asked last, then damaged */
        if (!last_sent(&m)) m.xid = g_net.dhcp.xid;
        m.xid = g_net.dhcp.xid;
        struct reply r = reply_for(&m, (uint8_t)(rand() % 8));
        if (rand() % 3 == 0) r.yiaddr = (ip4_t)rand() * 3u;
        r.lease = (uint32_t)rand() % 300;
        if (rand() % 8 == 0) r.lease = (uint32_t)rand() % 5 ? (uint32_t)rand() : 0xFFFFFFFFu;
        if (rand() % 4 == 0) { r.has_t1 = r.has_t2 = 1; r.t1 = (uint32_t)rand(); r.t2 = (uint32_t)rand(); }
        if (rand() % 4 == 0) r.mask = (ip4_t)rand() * 5u;
        if (rand() % 4 == 0) r.router = (ip4_t)rand() * 7u;
        if (g_net.ip != IP4_ANY && rand() % 2) r.yiaddr = g_net.ip;
        else if (g_net.dhcp.offered && rand() % 2) r.yiaddr = g_net.dhcp.offered;
        if (g_net.dhcp.server && rand() % 2) r.server = g_net.dhcp.server;
        uint16_t len = build_reply(b, &r);

        int damage = rand() % 4;
        for (int k = 0; k < damage; k++) {
            int at = 236 + rand() % (len - 236);        /* in the options */
            b[at] = (uint8_t)rand();
        }
        if (rand() % 10 == 0) {
            for (int k = 240; k < len; k++) b[k] = (uint8_t)rand();     /* all options random */
        }
        if (rand() % 6 == 0) len = (uint16_t)(rand() % (len + 1));      /* cut short */
        if (rand() % 20 == 0) len = (uint16_t)(len + rand() % 300);     /* or longer, with rubbish */
        if (len > sizeof(b)) len = sizeof(b);

        capture_reset(&g_cap);
        deliver_bootp(b, len, rand() % 2 ? IP4_BROADCAST : (g_net.ip ? g_net.ip : r.yiaddr));
        if (rand() % 3 == 0) {
            g_now += (uint32_t)(rand() % 40) * 1000u * (rand() % 50 == 0 ? 1000u : 1u);
            net_poll(&g_net, g_now);
            server_arp();
        }
        if (rand() % 5000 == 0) dhcp_start(&g_net, on_dhcp);
        if (!sane()) insane++;
        if (g_net.ip != IP4_ANY) bound++;
        states[g_net.dhcp.state <= DHCP_REBINDING ? g_net.dhcp.state : 0]++;
        for (int k = 0; k < g_cap.count; k++) {
            struct sent s;
            if (parse_sent(k, &s) && (s.bad_options || !s.ended || !s.cksum_ok)) insane++;
        }
    }
    CHECK_EQ(insane, 0);
    CHECK(bound > 0 && bound < (unsigned)rounds);   /* it was bound some of the time */
    CHECK(g_bound_events >= g_lost_events);
    for (int st = DHCP_SELECTING; st <= DHCP_REBINDING; st++) CHECK(states[st] > 100);
    printf("  %d damaged replies: selecting %u, requesting %u, bound %u, renewing %u, rebinding %u;"
           " address gained %d times, lost %d\n", rounds, states[DHCP_SELECTING],
           states[DHCP_REQUESTING], states[DHCP_BOUND], states[DHCP_RENEWING],
           states[DHCP_REBINDING], g_bound_events, g_lost_events);

    /* Pure noise on the DHCP port in every state */
    fresh();
    dhcp_start(&g_net, on_dhcp);
    for (int i = 0; i < 100000; i++) {
        uint16_t len = (uint16_t)(rand() % sizeof(b));
        for (int k = 0; k < len; k++) b[k] = (uint8_t)rand();
        if (len >= 8 && rand() % 2) wr32(b + 4, g_net.dhcp.xid);
        if (len >= 240 && rand() % 2) { b[0] = 2; b[1] = 1; b[2] = 6; memcpy(b + 28, MAC_US.b, 6); wr32(b + 236, 0x63825363u); }
        deliver_bootp(b, len, IP4_BROADCAST);
        if (!sane()) insane++;
        if (i == 50000) acquire(600);
    }
    CHECK_EQ(insane, 0);
}

int main(void) {
    test_acquire();
    test_retransmit();
    test_ignored();
    test_renew();
    test_hostile();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
