/*
 * Host tests for TCP: the state machine, the defences against forged
 * segments and connection floods, malformed input, and two stacks talking
 * over a line that loses, duplicates and reorders frames.
 *
 * Built with AddressSanitizer and UndefinedBehaviorSanitizer (make test).
 */
#include "test_util.h"

static const mac_t MAC_US = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_PEER = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};
static const mac_t MAC_ZERO = {{0, 0, 0, 0, 0, 0}};

#define IP_US       IP4(192, 168, 50, 2)
#define IP_PEER     IP4(192, 168, 50, 1)
#define IP_MASK     IP4(255, 255, 255, 0)
#define PORT        7

#define FIN 0x01
#define SYN 0x02
#define RST 0x04
#define PSH 0x08
#define ACK 0x10

static struct net g_net;
static struct capture g_cap;
static uint32_t g_now;

/* ---- the application under test: records events, optionally echoes ---- */
static struct {
    int connected, data, sent, peer_closed, closed;
    struct tcp_sock *sock;
    uint8_t rx[8192];
    size_t rx_len;
    int echo;
} g_app;

static void app_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    uint8_t buf[512];
    switch (ev) {
        case TCP_EV_CONNECTED:
            g_app.connected++;
            g_app.sock = s;
            break;
        case TCP_EV_DATA:
            g_app.data++;
            for (;;) {
                uint16_t got = tcp_recv(n, s, buf, sizeof(buf));
                if (!got) break;
                if (g_app.rx_len + got <= sizeof(g_app.rx)) {
                    memcpy(g_app.rx + g_app.rx_len, buf, got);
                    g_app.rx_len += got;
                }
                if (g_app.echo) {
                    tcp_send(n, s, buf, got);
                }
            }
            break;
        case TCP_EV_SENT:
            g_app.sent++;
            break;
        case TCP_EV_PEER_CLOSED:
            g_app.peer_closed++;
            break;
        case TCP_EV_CLOSED:
            g_app.closed++;
            g_app.sock = NULL;
            break;
    }
}

static void fresh(void) {
    uint8_t f[NET_FRAME_MAX];
    g_now = 1000;
    capture_reset(&g_cap);
    memset(&g_app, 0, sizeof(g_app));
    net_init(&g_net, &MAC_US, capture_tx, &g_cap);
    net_set_ip4(&g_net, IP_US, IP_MASK, IP4_ANY);
    net_add_entropy(&g_net, 0xC0FFEE11u);
    net_poll(&g_net, g_now);
    tcp_listen(&g_net, PORT, app_event, NULL);
    /* the stack learns the peer's MAC address */
    uint16_t n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g_net, f, n);
    capture_reset(&g_cap);
}

/* ---- building and reading segments ---- */

static void send_tcp_opt(ip4_t src, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                         uint8_t flags, uint16_t wnd, const uint8_t *opt, uint8_t optlen,
                         const uint8_t *data, uint16_t dlen, int bad_cksum) {
    uint8_t seg[NET_FRAME_MAX], f[NET_FRAME_MAX];
    uint16_t hdr = (uint16_t)(20 + optlen);
    wr16(seg, sport);
    wr16(seg + 2, dport);
    wr32(seg + 4, seq);
    wr32(seg + 8, ack);
    seg[12] = (uint8_t)((hdr / 4) << 4);
    seg[13] = flags;
    wr16(seg + 14, wnd);
    wr16(seg + 16, 0);
    wr16(seg + 18, 0);
    if (optlen) memcpy(seg + 20, opt, optlen);
    if (dlen) memcpy(seg + hdr, data, dlen);
    uint16_t total = (uint16_t)(hdr + dlen);
    uint16_t ck = ref_l4_cksum(src, IP_US, IP_PROTO_TCP, seg, total);
    wr16(seg + 16, bad_cksum ? (uint16_t)(ck ^ 0x5555) : ck);
    uint16_t n = build_ip4(f, &MAC_US, &MAC_PEER, src, IP_US, IP_PROTO_TCP, seg, total);
    net_input(&g_net, f, n);
}

static void send_tcp(uint16_t sport, uint32_t seq, uint32_t ack, uint8_t flags,
                     const void *data, uint16_t dlen) {
    send_tcp_opt(IP_PEER, sport, PORT, seq, ack, flags, 8192, NULL, 0, data, dlen, 0);
}

struct seg {
    uint16_t sport, dport, wnd, dlen, hdr;
    uint32_t seq, ack;
    uint8_t flags;
    const uint8_t *data;
    int cksum_ok;
};

/* The i-th captured frame as a TCP segment; 0 if it is not one */
static int cap_seg(int i, struct seg *s) {
    if (i >= g_cap.count) return 0;
    const uint8_t *f = g_cap.frame[i];
    if (rd16(f + 12) != ETH_TYPE_IP4 || cap_ip(f)[9] != IP_PROTO_TCP) return 0;
    const uint8_t *t = cap_l4(f);
    uint16_t total = (uint16_t)(rd16(cap_ip(f) + 2) - 20);
    s->sport = rd16(t);
    s->dport = rd16(t + 2);
    s->seq = rd32(t + 4);
    s->ack = rd32(t + 8);
    s->hdr = (uint16_t)((t[12] >> 4) * 4);
    s->flags = t[13];
    s->wnd = rd16(t + 14);
    s->data = t + s->hdr;
    s->dlen = (uint16_t)(total - s->hdr);
    s->cksum_ok = ref_l4_cksum(rd32(cap_ip(f) + 12), rd32(cap_ip(f) + 16), IP_PROTO_TCP, t, total) == 0;
    return 1;
}

/* Complete a handshake from the peer's port; returns the stack's first
 * sequence number for data. The peer's next sequence number is 1001. */
static uint32_t open_conn(uint16_t sport) {
    struct seg s;
    capture_reset(&g_cap);
    send_tcp(sport, 1000, 0, SYN, NULL, 0);
    if (!cap_seg(0, &s) || s.flags != (SYN | ACK)) return 0;
    uint32_t iss = s.seq;
    send_tcp(sport, 1001, iss + 1, ACK, NULL, 0);
    capture_reset(&g_cap);
    return iss + 1;
}

/* ------------------------------------------------------------------ */

static void test_lifecycle(void) {
    printf("tcp: open, exchange, close\n");
    struct seg s;
    fresh();

    /* SYN -> SYN+ACK with our MSS */
    send_tcp(40000, 1000, 0, SYN, NULL, 0);
    CHECK_EQ(g_cap.count, 1);
    CHECK(cap_seg(0, &s));
    CHECK_EQ(s.flags, SYN | ACK);
    CHECK_EQ(s.ack, 1001);
    CHECK_EQ(s.sport, PORT);
    CHECK_EQ(s.dport, 40000);
    CHECK(s.cksum_ok);
    CHECK_EQ(s.hdr, 24);
    CHECK_EQ(s.data[-4], 2);
    CHECK_EQ(rd16(s.data - 2), NET_TCP_RXBUF < 1460 ? NET_TCP_RXBUF : 1460);
    CHECK_EQ(g_app.connected, 0);       /* not told until the handshake completes */
    uint32_t snd = s.seq + 1;

    send_tcp(40000, 1001, snd, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 1);

    /* Data in: delivered and acknowledged */
    capture_reset(&g_cap);
    send_tcp(40000, 1001, snd, ACK | PSH, "hello", 5);
    CHECK_EQ(g_app.rx_len, 5);
    CHECK(memcmp(g_app.rx, "hello", 5) == 0);
    CHECK(cap_seg(0, &s));
    CHECK_EQ(s.flags, ACK);
    CHECK_EQ(s.ack, 1006);
    CHECK_EQ(s.dlen, 0);

    /* Data out: one segment, acknowledged, application told */
    capture_reset(&g_cap);
    CHECK_EQ(tcp_send(&g_net, g_app.sock, (const uint8_t *)"world!", 6), 6);
    CHECK(cap_seg(0, &s));
    CHECK_EQ(s.flags, ACK | PSH);
    CHECK_EQ(s.seq, snd);
    CHECK_EQ(s.dlen, 6);
    CHECK(memcmp(s.data, "world!", 6) == 0);
    CHECK(s.cksum_ok);
    send_tcp(40000, 1006, snd + 6, ACK, NULL, 0);
    CHECK_EQ(g_app.sent, 1);
    CHECK_EQ(tcp_tx_space(g_app.sock), NET_TCP_TXBUF);

    /* The same data again (a retransmission) is acknowledged, not delivered twice */
    capture_reset(&g_cap);
    send_tcp(40000, 1001, snd + 6, ACK | PSH, "hello", 5);
    CHECK_EQ(g_app.rx_len, 5);
    CHECK(cap_seg(0, &s) && s.ack == 1006);

    /* Peer closes; we close; last ACK frees the socket */
    capture_reset(&g_cap);
    send_tcp(40000, 1006, snd + 6, ACK | FIN, NULL, 0);
    CHECK_EQ(g_app.peer_closed, 1);
    CHECK(cap_seg(0, &s) && s.ack == 1007);
    capture_reset(&g_cap);
    struct tcp_sock *sock = g_app.sock;
    tcp_close(&g_net, sock);
    CHECK(cap_seg(0, &s));
    CHECK_EQ(s.flags, ACK | FIN);
    CHECK_EQ(s.seq, snd + 6);
    CHECK_EQ(g_app.closed, 0);
    send_tcp(40000, 1007, snd + 7, ACK, NULL, 0);
    CHECK_EQ(g_app.closed, 1);
    CHECK_EQ(sock->state, 0);

    /* We close first. The application is told the connection is over as
     * soon as the peer has closed too; the socket itself lingers, to
     * acknowledge the peer's FIN again should it be repeated. */
    fresh();
    snd = open_conn(40010);
    sock = g_app.sock;
    capture_reset(&g_cap);
    tcp_close(&g_net, sock);
    CHECK(cap_seg(0, &s) && s.flags == (ACK | FIN) && s.seq == snd);
    send_tcp(40010, 1001, snd + 1, ACK, NULL, 0);           /* our FIN is acknowledged */
    CHECK_EQ(g_app.closed, 0);
    capture_reset(&g_cap);
    send_tcp(40010, 1001, snd + 1, ACK | FIN, NULL, 0);     /* the peer closes */
    CHECK_EQ(g_app.peer_closed, 1);
    CHECK_EQ(g_app.closed, 1);                              /* told at once */
    CHECK(cap_seg(0, &s) && s.flags == ACK && s.ack == 1002);
    CHECK(sock->state != 0);                                /* lingering */
    capture_reset(&g_cap);
    send_tcp(40010, 1001, snd + 1, ACK | FIN, NULL, 0);     /* the FIN again: acknowledged again */
    CHECK(cap_seg(0, &s) && s.flags == ACK && s.ack == 1002);
    CHECK_EQ(g_app.closed, 1);                              /* and not reported twice */
    CHECK_EQ(g_app.peer_closed, 1);
    g_now += NET_TCP_TIME_WAIT_MS + 100;
    net_poll(&g_net, g_now);
    CHECK_EQ(sock->state, 0);                               /* released without another event */
    CHECK_EQ(g_app.closed, 1);

    /* Lingering sockets do not keep new connections out: with every socket
     * lingering, the next client still gets in */
    fresh();
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        uint16_t port = (uint16_t)(40020 + i);
        snd = open_conn(port);
        tcp_close(&g_net, g_app.sock);
        send_tcp(port, 1001, snd + 1, ACK | FIN, NULL, 0);
    }
    CHECK_EQ(g_app.closed, NET_TCP_SOCKETS);
    {
        int lingering = 0;
        for (int i = 0; i < NET_TCP_SOCKETS; i++) lingering += g_net.tcp[i].state != 0;
        CHECK_EQ(lingering, NET_TCP_SOCKETS);
    }
    snd = open_conn(40050);
    CHECK(snd != 0);
    CHECK_EQ(g_app.connected, NET_TCP_SOCKETS + 1);
    CHECK_EQ(g_app.closed, NET_TCP_SOCKETS);                /* no second report for the old one */
    send_tcp(40050, 1001, snd, ACK | PSH, "hi", 2);
    CHECK_EQ(g_app.rx_len, 2);

    /* Unacknowledged data is retransmitted, with a growing interval, then given up */
    fresh();
    snd = open_conn(40001);
    tcp_send(&g_net, g_app.sock, (const uint8_t *)"abc", 3);
    capture_reset(&g_cap);
    int resent = 0;
    for (int ms = 0; ms < 400000 && g_app.closed == 0; ms += 50) {
        g_now += 50;
        net_poll(&g_net, g_now);
    }
    for (int i = 0; i < g_cap.count; i++) {
        if (cap_seg(i, &s) && s.dlen == 3 && s.seq == snd) resent++;
    }
    CHECK_EQ(resent, NET_TCP_MAX_RETRIES);
    CHECK_EQ(g_app.closed, 1);
    CHECK(cap_seg(g_cap.count - 1, &s) && (s.flags & RST));

    /* A segment with a wrong checksum is ignored entirely */
    fresh();
    send_tcp_opt(IP_PEER, 40002, PORT, 1000, 0, SYN, 8192, NULL, 0, NULL, 0, 1);
    CHECK_EQ(g_cap.count, 0);
    CHECK_EQ(g_net.stats.rx_cksum_errors, 1);
}

/* ------------------------------------------------------------------ */

static void test_forgery(void) {
    printf("tcp: forged segments\n");
    struct seg s;

    /* RST: obeyed only at exactly the expected sequence number */
    fresh();
    uint32_t snd = open_conn(40000);
    send_tcp(40000, 1001 + 100, snd, RST, NULL, 0);         /* inside the window, not exact */
    CHECK_EQ(g_app.closed, 0);
    CHECK(cap_seg(0, &s) && s.flags == ACK && s.ack == 1001);   /* challenge */
    capture_reset(&g_cap);
    send_tcp(40000, 1001 + 100000, snd, RST, NULL, 0);      /* outside the window */
    CHECK_EQ(g_app.closed, 0);
    CHECK_EQ(g_cap.count, 0);
    send_tcp(40000, 1001, snd, RST, NULL, 0);               /* exact */
    CHECK_EQ(g_app.closed, 1);

    /* SYN on an open connection: answered, not obeyed */
    fresh();
    snd = open_conn(40000);
    send_tcp(40000, 1001 + 50, 0, SYN, NULL, 0);
    CHECK_EQ(g_app.closed, 0);
    CHECK(cap_seg(0, &s) && s.flags == ACK && s.ack == 1001);
    CHECK(tcp_is_open(g_app.sock));

    /* Data with an acknowledgement number that is far off is not accepted */
    fresh();
    snd = open_conn(40000);
    send_tcp(40000, 1001, snd - 200000, ACK | PSH, "EVIL", 4);
    CHECK_EQ(g_app.rx_len, 0);
    send_tcp(40000, 1001, snd + 5000, ACK | PSH, "EVIL", 4);    /* acknowledges unsent data */
    CHECK_EQ(g_app.rx_len, 0);
    /* Data outside the receive window is not accepted */
    send_tcp(40000, 1001 + 50000, snd, ACK | PSH, "EVIL", 4);
    CHECK_EQ(g_app.rx_len, 0);
    send_tcp(40000, 1001 - 50000, snd, ACK | PSH, "EVIL", 4);
    CHECK_EQ(g_app.rx_len, 0);
    /* Data ahead of the expected byte (a gap) is not accepted either */
    send_tcp(40000, 1001 + 10, snd, ACK | PSH, "LATER", 5);
    CHECK_EQ(g_app.rx_len, 0);
    /* ... and the connection still works */
    send_tcp(40000, 1001, snd, ACK | PSH, "good", 4);
    CHECK_EQ(g_app.rx_len, 4);
    CHECK(memcmp(g_app.rx, "good", 4) == 0);

    /* A segment from another address or port does not touch the connection */
    send_tcp_opt(IP4(192, 168, 50, 66), 40000, PORT, 1005, snd, ACK | PSH, 8192, NULL, 0,
                 (const uint8_t *)"EVIL", 4, 0);
    send_tcp(40001, 1005, snd, ACK | PSH, "EVIL", 4);
    CHECK_EQ(g_app.rx_len, 4);

    /* Sequence numbers: different per connection, and dependent on the secret key */
    uint32_t iss[4];
    for (int k = 0; k < 2; k++) {
        capture_reset(&g_cap);
        memset(&g_app, 0, sizeof(g_app));
        net_init(&g_net, &MAC_US, capture_tx, &g_cap);
        net_set_ip4(&g_net, IP_US, IP_MASK, IP4_ANY);
        net_add_entropy(&g_net, k ? 0x12345678u : 0x9ABCDEF0u);
        net_poll(&g_net, 1000);
        tcp_listen(&g_net, PORT, app_event, NULL);
        uint8_t f[NET_FRAME_MAX];
        uint16_t n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
        net_input(&g_net, f, n);
        capture_reset(&g_cap);
        send_tcp(40000, 1000, 0, SYN, NULL, 0);
        send_tcp(40001, 1000, 0, SYN, NULL, 0);
        CHECK(cap_seg(0, &s));
        iss[k * 2] = s.seq;
        CHECK(cap_seg(1, &s));
        iss[k * 2 + 1] = s.seq;
    }
    CHECK(iss[0] != iss[1]);
    CHECK(iss[1] - iss[0] != 64021u);       /* not just a counter step apart */
    CHECK(iss[0] != iss[2]);                /* same connection, different key */
    CHECK(iss[1] - iss[0] != iss[3] - iss[2]);
}

/* ------------------------------------------------------------------ */

static void test_flood(void) {
    printf("tcp: connection flood and error-rate limit\n");
    struct seg s;

    /* Many SYNs from forged addresses: sockets are recycled, nothing breaks */
    fresh();
    for (int i = 0; i < 200; i++) {
        g_now += 1;
        net_poll(&g_net, g_now);
        send_tcp_opt(IP4(192, 168, 50, 100 + (i % 100)), (uint16_t)(1024 + i), PORT,
                     (uint32_t)i * 77u, 0, SYN, 8192, NULL, 0, NULL, 0, 0);
    }
    CHECK_EQ(g_app.connected, 0);
    CHECK_EQ(g_app.closed, 0);              /* the application never hears of them */
    CHECK_EQ(g_net.stats.tcp_cookies_sent, 200);
    {   /* ... and they cost no sockets at all */
        int used = 0;
        for (int i = 0; i < NET_TCP_SOCKETS; i++) used += g_net.tcp[i].state != 0;
        CHECK_EQ(used, 0);
    }

    /* A real client still gets in, even with the flood going on around it */
    capture_reset(&g_cap);
    send_tcp(40000, 1000, 0, SYN, NULL, 0);
    int found = 0;
    for (int i = 0; i < g_cap.count; i++) {
        if (cap_seg(i, &s) && s.dport == 40000 && s.flags == (SYN | ACK)) found = 1;
    }
    CHECK(found);
    uint32_t snd = s.seq + 1;
    for (int i = 0; i < NET_TCP_SOCKETS - 2; i++) {
        send_tcp_opt(IP4(192, 168, 50, 200), (uint16_t)(5000 + i), PORT, 1, 0, SYN, 8192,
                     NULL, 0, NULL, 0, 0);
    }
    send_tcp(40000, 1001, snd, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 1);

    /* An established connection is never evicted, however long the flood */
    for (int i = 0; i < 500; i++) {
        send_tcp_opt(IP4(192, 168, 50, 201), (uint16_t)(6000 + i), PORT, 1, 0, SYN, 8192,
                     NULL, 0, NULL, 0, 0);
    }
    CHECK(tcp_is_open(g_app.sock));
    send_tcp(40000, 1001, snd, ACK | PSH, "still here", 10);
    CHECK_EQ(g_app.rx_len, 10);

    /* When the flood stops, the unfinished handshakes time out by themselves */
    for (int ms = 0; ms < 20000; ms += 100) {
        g_now += 100;
        net_poll(&g_net, g_now);
    }
    int in_use = 0;
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        in_use += g_net.tcp[i].state != 0;
    }
    CHECK_EQ(in_use, 1);
    CHECK_EQ(g_app.closed, 0);

    /* An acknowledgement that does not carry a valid cookie opens nothing */
    fresh();
    send_tcp(40000, 1001, 0x12345678u, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 0);
    CHECK_EQ(g_net.stats.tcp_cookies_bad, 1);
    /* with no handshake pending it is a stray segment and is reset */
    CHECK(cap_seg(0, &s) && (s.flags & RST));
    /* ... nor does a genuine one from another address, port or first
     * sequence number, or with its segment-size bits altered */
    capture_reset(&g_cap);
    send_tcp(40000, 1000, 0, SYN, NULL, 0);
    CHECK(cap_seg(0, &s) && s.flags == (SYN | ACK));
    uint32_t cookie = s.seq;
    capture_reset(&g_cap);
    send_tcp(40001, 1001, cookie + 1, ACK, NULL, 0);
    send_tcp(40000, 1002, cookie + 1, ACK, NULL, 0);
    send_tcp_opt(IP4(192, 168, 50, 77), 40000, PORT, 1001, cookie + 1, ACK, 8192, NULL, 0, NULL, 0, 0);
    send_tcp(40000, 1001, (cookie ^ 1) + 1, ACK, NULL, 0);
    send_tcp(40000, 1001, (cookie ^ 4) + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 0);
    /* while a handshake may be pending, such segments are dropped in
     * silence (one of them could be a real client's overtaking segment) */
    CHECK_EQ(g_cap.count, 0);
    /* ... and it expires */
    g_now += 40000;
    net_poll(&g_net, g_now);
    send_tcp(40000, 1001, cookie + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 0);
    /* while a fresh one works, and carries the peer's segment size */
    capture_reset(&g_cap);
    {
        static const uint8_t mss800[4] = {2, 4, 0x03, 0x20};
        send_tcp_opt(IP_PEER, 40000, PORT, 1000, 0, SYN, 8192, mss800, 4, NULL, 0, 0);
    }
    CHECK(cap_seg(0, &s));
    send_tcp(40000, 1001, s.seq + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 1);
    CHECK_EQ(g_app.sock ? g_app.sock->mss : 0, 800);

    /* Entropy keeps arriving between a request and its completion, as it
     * does on the board with every frame: the cookie must still verify */
    fresh();
    capture_reset(&g_cap);
    send_tcp(40000, 1000, 0, SYN, NULL, 0);
    CHECK(cap_seg(0, &s));
    for (int i = 0; i < 50; i++) {
        net_add_entropy(&g_net, 0xA5A50000u + (uint32_t)i);
        g_now += 10;
        net_poll(&g_net, g_now);
    }
    send_tcp(40000, 1001, s.seq + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 1);

    /* ... also when the key is replaced in between (the previous key is kept) */
    fresh();
    g_now += NET_REKEY_MS - 5000;       /* the last key change is now 55 s old */
    net_poll(&g_net, g_now);
    capture_reset(&g_cap);
    send_tcp(40000, 1000, 0, SYN, NULL, 0);
    CHECK(cap_seg(0, &s));
    uint32_t key_before = g_net.secret[0];
    net_add_entropy(&g_net, 0x5EED5EEDu);
    g_now += 6000;                      /* 61 s: the key changes although a cookie is out */
    net_poll(&g_net, g_now);
    CHECK(g_net.secret[0] != key_before);
    send_tcp(40000, 1001, s.seq + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 1);
    /* a cookie from before two key changes is not accepted */
    fresh();
    send_tcp(40000, 1000, 0, SYN, NULL, 0);
    CHECK(cap_seg(0, &s));
    for (int i = 0; i < 2; i++) {
        net_add_entropy(&g_net, 77u + (uint32_t)i);
        g_net.rekey_ms = g_now - NET_REKEY_MS;      /* make a change due at once */
        net_poll(&g_net, g_now);
    }
    send_tcp(40000, 1001, s.seq + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, 0);

    /* More clients at once than there are sockets: the first ones get in,
     * the rest are kept waiting without being reset, and get in when a
     * socket frees up */
    fresh();
    uint32_t cookies[NET_TCP_SOCKETS + 3];
    for (int i = 0; i < NET_TCP_SOCKETS + 3; i++) {
        capture_reset(&g_cap);
        send_tcp((uint16_t)(43000 + i), 1000, 0, SYN, NULL, 0);
        CHECK(cap_seg(0, &s) && s.flags == (SYN | ACK));
        cookies[i] = s.seq;
    }
    capture_reset(&g_cap);
    for (int i = 0; i < NET_TCP_SOCKETS + 3; i++) {
        send_tcp((uint16_t)(43000 + i), 1001, cookies[i] + 1, ACK, NULL, 0);
    }
    CHECK_EQ(g_app.connected, NET_TCP_SOCKETS);
    CHECK_EQ(g_cap.count, 0);               /* nobody was reset */
    send_tcp(43000, 1001, cookies[0] + 1, RST, NULL, 0);    /* the first client goes away */
    CHECK_EQ(g_app.closed, 1);
    send_tcp((uint16_t)(43000 + NET_TCP_SOCKETS), 1001, cookies[NET_TCP_SOCKETS] + 1, ACK | PSH, "late", 4);
    CHECK_EQ(g_app.connected, NET_TCP_SOCKETS + 1);
    CHECK_EQ(g_app.rx_len, 4);              /* the data that came with it was taken too */

    /* Replies to unwanted packets are limited to NET_ERROR_RATE per second */
    fresh();
    for (int i = 0; i < 100; i++) {
        send_tcp_opt(IP_PEER, (uint16_t)(2000 + i), 9999, 1, 0, SYN, 8192, NULL, 0, NULL, 0, 0);
    }
    CHECK_EQ(g_cap.count, NET_ERROR_RATE);
    CHECK_EQ(g_net.stats.errors_suppressed, 100 - NET_ERROR_RATE);
    g_now += 1000;
    net_poll(&g_net, g_now);
    capture_reset(&g_cap);
    send_tcp_opt(IP_PEER, 3000, 9999, 1, 0, SYN, 8192, NULL, 0, NULL, 0, 0);
    CHECK_EQ(g_cap.count, 1);
    CHECK(cap_seg(0, &s) && (s.flags & RST));

    /* A reset is never answered */
    capture_reset(&g_cap);
    send_tcp_opt(IP_PEER, 3001, 9999, 1, 0, RST, 8192, NULL, 0, NULL, 0, 0);
    CHECK_EQ(g_cap.count, 0);
}

/* ------------------------------------------------------------------ */

static uint32_t g_rng = 2463534242u;
static uint32_t rng(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 17;
    g_rng ^= g_rng << 5;
    return g_rng;
}

static int invariants_hold(const struct net *n) {
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        const struct tcp_sock *s = &n->tcp[i];
        if (s->rx_len > NET_TCP_RXBUF || s->tx_len > NET_TCP_TXBUF || s->state > 9) {
            return 0;
        }
        if (s->state != 0 && (uint32_t)(s->snd_nxt - s->snd_una) > (uint32_t)s->tx_len + 1u) {
            return 0;   /* more in flight than there is data plus a FIN */
        }
    }
    return 1;
}

static void test_malformed(void) {
    printf("tcp: malformed and random segments\n");
    struct seg s;

    /* Odd option fields in a SYN */
    static const uint8_t opts[][8] = {
        {2, 0, 0, 0},               /* length 0 */
        {2, 1, 0, 0},               /* length 1 */
        {2, 4, 0, 0},               /* MSS 0 */
        {2, 4, 0xFF, 0xFF},         /* MSS 65535 */
        {2, 8, 1, 2},               /* length runs past the header */
        {1, 1, 1, 1},               /* only padding */
        {0, 2, 4, 5},               /* end of options first */
        {99, 3, 0, 2},              /* unknown option, then a truncated one */
        {2, 3, 5, 0},               /* MSS option of the wrong length */
    };
    for (unsigned i = 0; i < sizeof(opts) / sizeof(opts[0]); i++) {
        fresh();
        send_tcp_opt(IP_PEER, 40000, PORT, 1000, 0, SYN, 8192, opts[i], 4, NULL, 0, 0);
        CHECK(cap_seg(0, &s) && s.flags == (SYN | ACK));
        send_tcp(40000, 1001, s.seq + 1, ACK, NULL, 0);
        CHECK_EQ(g_app.connected, 1);
        CHECK(g_net.tcp[0].mss >= 64 && g_net.tcp[0].mss <= 1460);
    }

    /* Header length fields that lie */
    fresh();
    {
        uint8_t seg[40], f[NET_FRAME_MAX];
        for (int off = 0; off < 16; off++) {
            memset(seg, 0, sizeof(seg));
            wr16(seg, 40000);
            wr16(seg + 2, PORT);
            wr32(seg + 4, 1000);
            seg[12] = (uint8_t)(off << 4);
            seg[13] = SYN;
            wr16(seg + 14, 100);
            wr16(seg + 16, ref_l4_cksum(IP_PEER, IP_US, IP_PROTO_TCP, seg, 24));
            uint16_t n = build_ip4(f, &MAC_US, &MAC_PEER, IP_PEER, IP_US, IP_PROTO_TCP, seg, 24);
            net_input(&g_net, f, n);
            CHECK(invariants_hold(&g_net));
        }
    }

    /* An open, echoing connection attacked with altered and random segments
     * that carry a valid checksum, so that they reach the state machine */
    fresh();
    g_app.echo = 1;
    uint32_t snd = open_conn(40000);
    const int rounds = 300000;
    int ok = 1;
    for (int i = 0; i < rounds && ok; i++) {
        uint8_t data[64];
        uint16_t dlen = (uint16_t)(rng() % 3 ? rng() % sizeof(data) : 0);
        for (uint16_t k = 0; k < dlen; k++) data[k] = (uint8_t)rng();

        uint32_t seq = 1001, ack = snd;
        struct tcp_sock *t = g_app.sock;
        if (t) {
            seq = t->rcv_nxt;
            ack = t->snd_nxt;
        }
        switch (rng() % 6) {
            case 0: seq += (rng() % 4096) - 2048; break;
            case 1: seq = rng(); break;
            case 2: ack += (rng() % 4096) - 2048; break;
            case 3: ack = rng(); break;
            default: break;
        }
        uint8_t flags = (uint8_t)(rng() % 8 ? ACK : rng());
        uint8_t opt[4] = {(uint8_t)rng(), (uint8_t)rng(), (uint8_t)rng(), (uint8_t)rng()};
        uint16_t sport = (uint16_t)(rng() % 16 ? 40000 : 40000 + rng() % 4);

        capture_reset(&g_cap);
        send_tcp_opt(IP_PEER, sport, PORT, seq, ack, flags, (uint16_t)rng(),
                     opt, (uint8_t)(rng() % 4 ? 0 : 4), data, dlen, rng() % 50 == 0);
        if (rng() % 64 == 0) {
            g_now += rng() % 3000;
            net_poll(&g_net, g_now);
        }
        ok = invariants_hold(&g_net) && g_cap.count <= 4;

        /* When the attack has killed the connection, open a fresh one */
        if (!g_app.sock) {
            fresh();
            g_app.echo = 1;
            snd = open_conn(40000);
        }
    }
    CHECK(ok);
    printf("  %d segments against an open connection: no fault, invariants held\n", rounds);
}

/* ------------------------------------------------------------------ */
/* Two stacks over a line that loses, duplicates and delays frames     */
/* ------------------------------------------------------------------ */

#define LINE_SLOTS 256

struct line_frame {
    uint8_t data[NET_FRAME_MAX];
    uint16_t len;
    uint32_t due;       /* time of delivery; 0 = slot free */
};

struct station {
    struct net net;
    struct station *other;
    struct line_frame inbox[LINE_SLOTS];
    /* application */
    struct tcp_sock *sock;
    int connected, closed, peer_closed;
    const uint8_t *tx_data;
    size_t tx_len, tx_pos;
    uint8_t *rx_data;
    size_t rx_len, rx_cap;
    int echo;
};

static uint32_t g_line_now;
static int g_quiet;     /* suppress the per-run summary line */
static int g_loss_pct, g_dup_pct, g_delay_max;
static long g_line_sent, g_line_lost;

static void line_put(struct station *to, const uint8_t *frame, uint16_t len) {
    for (int i = 0; i < LINE_SLOTS; i++) {
        if (to->inbox[i].due == 0) {
            memcpy(to->inbox[i].data, frame, len);
            to->inbox[i].len = len;
            to->inbox[i].due = g_line_now + 1 + (g_delay_max ? rng() % (uint32_t)g_delay_max : 0);
            return;
        }
    }
    g_line_lost++;      /* inbox full: counts as loss */
}

static int line_tx(void *drv, const uint8_t *frame, uint16_t len) {
    struct station *me = drv;
    g_line_sent++;
    if ((int)(rng() % 100) < g_loss_pct) {
        g_line_lost++;
        return 0;
    }
    line_put(me->other, frame, len);
    if ((int)(rng() % 100) < g_dup_pct) {
        line_put(me->other, frame, len);
    }
    return 0;
}

static void station_pump(struct net *n, struct station *st) {
    uint8_t buf[700];
    if (!st->sock) return;
    for (;;) {
        uint16_t got = tcp_recv(n, st->sock, buf, st->echo ? tcp_tx_space(st->sock) < sizeof(buf)
                                                           ? tcp_tx_space(st->sock) : sizeof(buf)
                                                           : sizeof(buf));
        if (!got) break;
        if (st->echo) {
            tcp_send(n, st->sock, buf, got);
        } else if (st->rx_len + got <= st->rx_cap) {
            memcpy(st->rx_data + st->rx_len, buf, got);
            st->rx_len += got;
        }
    }
    while (st->tx_pos < st->tx_len) {
        size_t left = st->tx_len - st->tx_pos;
        uint16_t took = tcp_send(n, st->sock, st->tx_data + st->tx_pos,
                                 (uint16_t)(left > 1000 ? 1000 : left));
        if (!took) break;
        st->tx_pos += took;
    }
}

static void station_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    struct station *st = s->user;
    switch (ev) {
        case TCP_EV_CONNECTED:
            st->connected++;
            st->sock = s;
            station_pump(n, st);
            break;
        case TCP_EV_DATA:
        case TCP_EV_SENT:
            station_pump(n, st);
            if (st->echo && st->peer_closed && tcp_rx_available(s) == 0) {
                tcp_close(n, s);
            }
            break;
        case TCP_EV_PEER_CLOSED:
            st->peer_closed++;
            station_pump(n, st);
            if (st->echo && tcp_rx_available(s) == 0) {
                tcp_close(n, s);
            }
            break;
        case TCP_EV_CLOSED:
            st->closed++;
            st->sock = NULL;
            break;
    }
}

static void run_line(int loss, int dup, int delay, size_t bytes, const char *label) {
    static struct station a, b;
    static const mac_t mac_a = {{0x02, 0, 0, 0, 0, 0x0A}}, mac_b = {{0x02, 0, 0, 0, 0, 0x0B}};
    uint8_t *sent = malloc(bytes), *back = malloc(bytes);

    for (size_t i = 0; i < bytes; i++) sent[i] = (uint8_t)rng();
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.other = &b;
    b.other = &a;
    g_loss_pct = loss;
    g_dup_pct = dup;
    g_delay_max = delay;
    g_line_now = 1;
    g_line_sent = g_line_lost = 0;

    net_init(&a.net, &mac_a, line_tx, &a);
    net_init(&b.net, &mac_b, line_tx, &b);
    net_set_ip4(&a.net, IP4(10, 0, 0, 1), IP4(255, 255, 255, 0), IP4_ANY);
    net_set_ip4(&b.net, IP4(10, 0, 0, 2), IP4(255, 255, 255, 0), IP4_ANY);
    net_add_entropy(&a.net, rng());
    net_add_entropy(&b.net, rng());
    b.echo = 1;
    tcp_listen(&b.net, 7, station_event, &b);
    a.tx_data = sent;
    a.tx_len = bytes;
    a.rx_data = back;
    a.rx_cap = bytes;

    int closing = 0;
    uint32_t finished_at = 0;
    for (; g_line_now < 3600000u; g_line_now++) {
        net_poll(&a.net, g_line_now);
        net_poll(&b.net, g_line_now);

        /* A keeps trying to connect until it succeeds (the SYN may be lost for good) */
        if (!a.sock && !a.connected && g_line_now % 500 == 1) {
            a.closed = 0;
            a.sock = tcp_connect(&a.net, IP4(10, 0, 0, 2), 7, station_event, &a);
        }

        struct station *ends[2] = {&a, &b};
        for (int e = 0; e < 2; e++) {
            for (int i = 0; i < LINE_SLOTS; i++) {
                struct line_frame *fr = &ends[e]->inbox[i];
                if (fr->due != 0 && fr->due <= g_line_now) {
                    fr->due = 0;
                    net_input(&ends[e]->net, fr->data, fr->len);
                }
            }
        }
        if (a.sock && a.connected) station_pump(&a.net, &a);

        if (!closing && a.connected && a.rx_len == bytes && a.sock) {
            tcp_close(&a.net, a.sock);
            closing = 1;
        }
        if (closing && a.closed && b.closed) {
            finished_at = g_line_now;
            break;
        }
    }

    int intact = a.rx_len == bytes && memcmp(sent, back, bytes) == 0;
    if (!finished_at) {
        /* Stalled: show where both ends stand */
        struct station *ends[2] = {&a, &b};
        for (int e = 0; e < 2; e++) {
            struct station *st = ends[e];
            printf("  stalled %c: connected %d closed %d peer_closed %d, app sent %zu received %zu, resets %u\n",
                   e ? 'B' : 'A', st->connected, st->closed, st->peer_closed, st->tx_pos, st->rx_len,
                   (unsigned)st->net.stats.tcp_resets_tx);
            for (int i = 0; i < NET_TCP_SOCKETS; i++) {
                const struct tcp_sock *t = &st->net.tcp[i];
                if (t->state == 0) continue;
                printf("    sock %d: state %d flags 0x%02x una %u nxt +%u max +%u tx_len %u snd_wnd %u | "
                       "rcv_nxt %u rx_len %u adv %u | retries %u rto %u timer in %d ms\n",
                       i, t->state, t->flags, (unsigned)t->snd_una, (unsigned)(t->snd_nxt - t->snd_una),
                       (unsigned)(t->snd_max - t->snd_una), t->tx_len, (unsigned)t->snd_wnd,
                       (unsigned)t->rcv_nxt, t->rx_len, t->rcv_adv, t->retries, (unsigned)t->rto_ms,
                       (int)(t->timer_ms - g_line_now));
            }
        }
    }
    CHECK(intact);
    CHECK(finished_at != 0);
    CHECK(invariants_hold(&a.net) && invariants_hold(&b.net));
    /* the sockets are released once their lingering time is over */
    for (uint32_t ms = 0; ms < NET_TCP_TIME_WAIT_MS + 500; ms += 10) {
        g_line_now += 10;
        net_poll(&a.net, g_line_now);
        net_poll(&b.net, g_line_now);
    }
    int free_socks = 1;
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        if (a.net.tcp[i].state != 0 || b.net.tcp[i].state != 0) free_socks = 0;
    }
    CHECK(free_socks);
    if (!g_quiet)
    printf("  %-34s %zu bytes %s, %ld frames sent, %ld lost, %u retransmissions, %u.%u s simulated\n",
           label, bytes, intact ? "intact" : "CORRUPT OR INCOMPLETE", g_line_sent, g_line_lost,
           (unsigned)(a.net.stats.tcp_retransmits + b.net.stats.tcp_retransmits),
           (unsigned)(finished_at / 1000), (unsigned)(finished_at % 1000 / 100));
    free(sent);
    free(back);
}

static void test_lossy_line(void) {
    printf("tcp: two stacks, echo over an unreliable line\n");
    run_line(0, 0, 0, 50000, "perfect line:");
    run_line(0, 0, 20, 50000, "reordering only:");
    run_line(5, 0, 0, 50000, "5% loss:");
    run_line(0, 20, 5, 50000, "20% duplicates, some reordering:");
    run_line(10, 5, 10, 50000, "10% loss, duplicates, reordering:");
    run_line(30, 10, 10, 20000, "30% loss, duplicates, reordering:");

    /* The same harsh line twenty more times, each with different luck */
    int failed_runs = 0;
    g_quiet = 1;
    for (int i = 0; i < 20; i++) {
        int before = g_failures;
        run_line(15, 10, 15, 12000, "");
        failed_runs += g_failures != before;
    }
    g_quiet = 0;
    printf("  20 more runs at 15%% loss with duplicates and reordering: %d failed\n", failed_runs);
}

#if NET_TCP_IDLE_TIMEOUT_MS > 0
static void test_idle(void) {
    printf("tcp: idle timeout (%u s)\n", (unsigned)(NET_TCP_IDLE_TIMEOUT_MS / 1000u));
    struct seg s;

    /* A silent peer loses its connection after the timeout, with a reset */
    fresh();
    uint32_t snd = open_conn(40000);
    g_now += NET_TCP_IDLE_TIMEOUT_MS - 100;
    net_poll(&g_net, g_now);
    CHECK_EQ(g_app.closed, 0);
    g_now += 200;
    net_poll(&g_net, g_now);
    CHECK_EQ(g_app.closed, 1);
    CHECK(cap_seg(0, &s) && (s.flags & RST) && s.seq == snd);
    CHECK_EQ(g_net.stats.tcp_idle_closed, 1);
    CHECK_EQ(g_net.tcp[0].state, 0);

    /* A peer that keeps talking keeps its connection */
    fresh();
    snd = open_conn(40000);
    uint32_t seq = 1001;
    for (int i = 0; i < 10; i++) {
        g_now += NET_TCP_IDLE_TIMEOUT_MS / 2;
        net_poll(&g_net, g_now);
        send_tcp(40000, seq, snd, ACK | PSH, "x", 1);
        seq++;
    }
    CHECK_EQ(g_app.closed, 0);
    CHECK_EQ(g_app.rx_len, 10);

    /* Three silent peers cannot lock a fourth out for longer than the timeout */
    fresh();
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        open_conn((uint16_t)(41000 + i));
    }
    CHECK_EQ(g_app.connected, NET_TCP_SOCKETS);
    capture_reset(&g_cap);
    send_tcp(42000, 1000, 0, SYN, NULL, 0);
    CHECK(cap_seg(0, &s) && s.flags == (SYN | ACK));
    send_tcp(42000, 1001, s.seq + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, NET_TCP_SOCKETS);     /* no room yet */
    g_now += NET_TCP_IDLE_TIMEOUT_MS + 1;
    net_poll(&g_net, g_now);
    CHECK_EQ(g_app.closed, NET_TCP_SOCKETS);
    capture_reset(&g_cap);
    send_tcp(42000, 1000, 0, SYN, NULL, 0);
    CHECK(cap_seg(0, &s) && s.flags == (SYN | ACK));
    send_tcp(42000, 1001, s.seq + 1, ACK, NULL, 0);
    CHECK_EQ(g_app.connected, NET_TCP_SOCKETS + 1);
}
#endif

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
#if NET_TCP_IDLE_TIMEOUT_MS > 0
    test_idle();
    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
#endif
    test_lifecycle();
    test_forgery();
    test_flood();
    test_malformed();
    test_lossy_line();
    printf("\n%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
