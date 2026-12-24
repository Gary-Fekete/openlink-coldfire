/*
 * Coverage-guided fuzzing of the TLS server (and, behind it, of the web
 * server's request parser), with clang's libFuzzer and the sanitizers:
 *
 *     make fuzz-tls                 five minutes on every processor
 *     make fuzz-tls FUZZ_SECONDS=3600
 *
 * The fuzzer does not only throw bytes at the port. The harness is a
 * small TCP client that knows the server's secrets (this file includes
 * tls.c and reads the connection's keys), so the fuzzer's bytes can also
 * be put inside correctly encrypted records and reach the code behind
 * the encryption, where a stranger's bytes never get.
 *
 * An input is a script. Its first byte chooses where to start:
 *     0  a new TCP connection, nothing sent yet
 *     1  the handshake done up to the point where the client's Finished
 *        is awaited
 *     2  the connection open
 * and the rest is a series of steps (see step() below): bytes sent as they
 * are, bytes sent inside an encrypted record of a chosen type, the right
 * ClientHello or Finished, time passing, the client closing.
 *
 * Besides what the sanitizers catch, the harness stops with an error if
 *   - the connection becomes open without the right Finished having been
 *     sent, or the web handler is called on a connection that is not open
 *     (either would be a way past the handshake);
 *   - a length or position the code keeps about its buffers leaves the
 *     buffer it belongs to (the sanitizers do not see one field of a
 *     structure overflowing into the next).
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "net.h"
#include "test_util.h"
#include "fuzz_tls_hello.h"

#include "../stack/tls.c"       /* to reach the connection's state and keys */

static const mac_t MAC_US = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_PEER = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};
static const mac_t MAC_ZERO = {{0, 0, 0, 0, 0, 0}};
#define IP_US       IP4(192, 168, 50, 2)
#define IP_PEER     IP4(192, 168, 50, 1)
#define IP_MASK     IP4(255, 255, 255, 0)
#define CPORT       40000
#define FIN 0x01
#define SYN 0x02
#define RST 0x04
#define PSH 0x08
#define ACK 0x10

/* Everything that changes during a run, so that it can be saved and put back */
static struct {
    struct net net;
    struct tls_server tls;
    uint32_t now;
    uint32_t cseq, cack;        /* the client's next sequence number; the server's, as far as seen */
    uint8_t good_fin;           /* the right Finished has been sent */
    uint8_t dead;               /* the server reset the connection or it was closed */
} g, g_snap[3];

static struct capture g_cap;
static uint8_t g_cert[300];
static const uint8_t KEY[32] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 1, 2, 3, 4, 5, 6, 7, 8,
                                9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24};
static const uint8_t SEED[32] = {42};
static struct tls_identity g_id;

static void die(const char *why) {
    fprintf(stderr, "HARNESS CHECK FAILED: %s\n", why);
    abort();
}

static struct tls_conn *conn(void) {
    return &g.tls.conn[0];
}

static void web(struct net *n, struct http_conn *c, const struct http_request *req) {
    static char big[3000];
    if (conn()->state != TS_OPEN) {
        die("the web handler was called on a connection that is not open");
    }
    if (http_path_is(req, "/big")) {
        memset(big, 'x', sizeof(big));
        http_reply(n, c, 200, "text/plain", big, sizeof(big));
    } else {
        http_reply(n, c, 200, "text/plain", "ok\n", 3);
    }
}

static void send_tcp(uint8_t flags, const uint8_t *data, uint16_t dlen) {
    uint8_t seg[NET_FRAME_MAX], f[NET_FRAME_MAX];
    wr16(seg, CPORT);
    wr16(seg + 2, 443);
    wr32(seg + 4, g.cseq);
    wr32(seg + 8, g.cack);
    seg[12] = 5 << 4;
    seg[13] = flags;
    wr16(seg + 14, 16384);
    wr16(seg + 16, 0);
    wr16(seg + 18, 0);
    if (dlen) {
        memcpy(seg + 20, data, dlen);
    }
    wr16(seg + 16, ref_l4_cksum(IP_PEER, IP_US, IP_PROTO_TCP, seg, (uint16_t)(20 + dlen)));
    uint16_t n = build_ip4(f, &MAC_US, &MAC_PEER, IP_PEER, IP_US, IP_PROTO_TCP, seg, (uint16_t)(20 + dlen));
    net_input(&g.net, f, n);
    g.cseq += dlen + ((flags & (SYN | FIN)) ? 1u : 0u);
}

/* What the server sent: note how far its data goes, and acknowledge it.
 * Returns 1 if it sent anything. */
static int drain(void) {
    int any = g_cap.count != 0, data = 0;

    for (int i = 0; i < g_cap.count; i++) {
        const uint8_t *f = g_cap.frame[i];
        if (rd16(f + 12) != ETH_TYPE_IP4 || cap_ip(f)[9] != IP_PROTO_TCP) {
            continue;
        }
        const uint8_t *t = cap_l4(f);
        uint16_t total = (uint16_t)(rd16(cap_ip(f) + 2) - 20);
        uint16_t hdr = (uint16_t)((t[12] >> 4) * 4);
        uint32_t end = rd32(t + 4) + (uint32_t)(total - hdr) + ((t[13] & (SYN | FIN)) ? 1u : 0u);
        if (t[13] & RST) {
            g.dead = 1;
        }
        if ((int32_t)(end - g.cack) > 0) {
            g.cack = end;
            data = 1;
        }
    }
    capture_reset(&g_cap);
    if (data && !g.dead) {
        send_tcp(ACK, NULL, 0);
    }
    return any;
}

/* The lengths and positions the TLS code keeps must stay inside its buffers */
static void check(void) {
    const struct tls_conn *t = conn();

    if (t->state > TS_OPEN) die("unknown state");
    if (t->state == TS_OPEN && !g.good_fin) die("the connection is open without the right Finished");
    if (t->rx_hdr_n > 5) die("rx_hdr_n");
    /* decrypted data not yet fetched: rx_len bytes from position rx_off */
    if ((uint32_t)t->rx_off + t->rx_len > NET_TLS_RX_MAX) die("rx_off + rx_len");
    if (t->tx_len > sizeof(t->tx) || t->tx_sent > t->tx_len) die("tx_len / tx_sent");
    if (t->state == TS_WAIT_FIN || t->state == TS_OPEN) {
        if (t->rx_hdr_n == 5 && (t->rx_need > NET_TLS_RX_MAX || t->rx_have > t->rx_need)) die("rx_need / rx_have");
    }
}

/* Let the stack work until it has nothing more to do or say */
static void pump(void) {
    int quiet = 0;

    for (int i = 0; i < 4000 && quiet < 3; i++) {
        net_poll(&g.net, g.now);
        tls_poll(&g.net, &g.tls);
        int said = drain();
        check();
        quiet = (said || tls_busy(&g.tls)) ? 0 : quiet + 1;
        g.now += 1;
    }
}

static void send_data(const uint8_t *data, size_t len) {
    while (len && !g.dead) {
        uint16_t part = len > 1000 ? 1000 : (uint16_t)len;
        send_tcp(ACK | PSH, data, part);
        data += part;
        len -= part;
        drain();
    }
}

/* data inside a record encrypted as the server expects the next one to be */
static void send_record(uint8_t type, const uint8_t *data, size_t len) {
    static uint8_t rec[5 + 1500 + 1 + 16];
    uint8_t nonce[12];
    struct tls_conn *t = conn();

    if (len > 1500) {
        len = 1500;
    }
    rec[0] = REC_APPDATA;
    rec[1] = 3;
    rec[2] = 3;
    wr16(rec + 3, (uint16_t)(len + 1 + 16));
    if (len) {
        memcpy(rec + 5, data, len);
    }
    rec[5 + len] = type;
    record_nonce(nonce, t->rd_iv, t->rd_seq);
    aead_seal(t->rd_key, nonce, rec, 5, rec + 5, rec + 5, len + 1, rec + 5 + len + 1);
    send_data(rec, 5 + len + 1 + 16);
}

static void send_finished(void) {
    uint8_t fin[36];
    struct tls_conn *t = conn();

    if (t->state != TS_WAIT_FIN) {
        return;
    }
    fin[0] = HS_FINISHED;
    fin[1] = 0;
    fin[2] = 0;
    fin[3] = 32;
    memcpy(fin + 4, t->expect_fin, 32);
    g.good_fin = 1;
    send_record(REC_HANDSHAKE, fin, sizeof(fin));
}

static void setup(void) {
    uint8_t f[NET_FRAME_MAX];

    for (size_t i = 0; i < sizeof(g_cert); i++) {
        g_cert[i] = (uint8_t)(i * 7);
    }
    g_id.cert = g_cert;
    g_id.cert_len = sizeof(g_cert);
    g_id.key = KEY;
    g_id.seed = SEED;
    g_id.seed_len = sizeof(SEED);

    /* 0: a server that has its key pair ready, and a new TCP connection */
    memset(&g, 0, sizeof(g));
    g.now = 1000;
    capture_reset(&g_cap);
    net_init(&g.net, &MAC_US, capture_tx, &g_cap);
    net_set_ip4(&g.net, IP_US, IP_MASK, IP4_ANY);
    net_add_entropy(&g.net, 0xC0FFEE11u);
    net_poll(&g.net, g.now);
    if (https_start(&g.net, &g.tls, 443, &g_id, web) != 0) {
        die("https_start");
    }
    http_set_password(&g.net, "admin", "secret");
    uint16_t n = build_arp(f, &MAC_BCAST, &MAC_PEER, 1, &MAC_PEER, IP_PEER, &MAC_ZERO, IP_US);
    net_input(&g.net, f, n);
    capture_reset(&g_cap);
    pump();
    g.cseq = 5000;
    g.cack = 0;
    send_tcp(SYN, NULL, 0);
    if (g_cap.count < 1) {
        die("no answer to the SYN");
    }
    g.cack = rd32(cap_l4(g_cap.frame[0]) + 4) + 1;
    capture_reset(&g_cap);
    send_tcp(ACK, NULL, 0);
    pump();
    g_snap[0] = g;

    /* 1: the ClientHello answered, the client's Finished awaited */
    send_data(FUZZ_HELLO, sizeof(FUZZ_HELLO));
    pump();
    if (conn()->state != TS_WAIT_FIN) {
        die("the handshake did not get to the point of waiting for Finished");
    }
    g_snap[1] = g;

    /* 2: the connection open */
    send_finished();
    pump();
    if (conn()->state != TS_OPEN) {
        die("the handshake did not complete");
    }
    g_snap[2] = g;
}

/* One step of the script; returns how many bytes of it were used */
static size_t step(const uint8_t *in, size_t len) {
    uint8_t op = in[0] & 7;
    size_t used = 1, n;

    switch (op) {
    case 0:     /* a few bytes as they are */
    case 1:     /* many bytes as they are */
        if (len < 2) {
            return len;
        }
        n = op == 0 ? (size_t)in[1] + 1 : (size_t)in[1] * 6;
        if (n > len - 2) {
            n = len - 2;
        }
        send_data(in + 2, n);
        used = 2 + n;
        break;
    case 2:     /* the ClientHello */
        send_data(FUZZ_HELLO, sizeof(FUZZ_HELLO));
        break;
    case 3:     /* bytes inside an encrypted record: content type, length, bytes */
        if (len < 4) {
            return len;
        }
        n = (size_t)in[2] | ((size_t)(in[3] & 7) << 8);
        if (n > len - 4) {
            n = len - 4;
        }
        send_record(in[1], in + 4, n);
        used = 4 + n;
        break;
    case 4:     /* the right Finished */
        send_finished();
        break;
    case 5:     /* time passes: up to 51 seconds */
        if (len < 2) {
            return len;
        }
        g.now += ((uint32_t)in[1] + 1) * 200u;
        used = 2;
        break;
    case 6: {   /* the "change cipher spec" record clients send for old middleboxes */
        static const uint8_t ccs[6] = {REC_CCS, 3, 3, 0, 1, 1};
        send_data(ccs, sizeof(ccs));
        break;
    }
    default:    /* the client closes, or resets */
        if (!g.dead) {
            send_tcp(len > 1 && (in[1] & 1) ? (uint8_t)(RST | ACK) : (uint8_t)(FIN | ACK), NULL, 0);
            g.dead = len > 1 && (in[1] & 1);
        }
        used = len > 1 ? 2 : 1;
        break;
    }
    pump();
    return used;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static int ready;

    if (!ready) {
        setup();
        ready = 1;
    }
    if (size < 1) {
        return 0;
    }
    g = g_snap[data[0] % 3];
    capture_reset(&g_cap);
    data++;
    size--;
    for (int steps = 0; size && steps < 40; steps++) {
        size_t used = step(data, size);
        data += used;
        size -= used;
    }
    check();
    return 0;
}
