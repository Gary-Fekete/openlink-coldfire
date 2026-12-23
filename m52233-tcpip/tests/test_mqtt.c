/*
 * Host tests for the MQTT client. Two instances of the stack are joined by
 * a simulated wire: one is the device with the client, the other plays the
 * broker, scripted by the test (it also answers DNS for the broker's name).
 *
 * Built with AddressSanitizer and UndefinedBehaviorSanitizer (make test).
 */
#include "test_util.h"

static const mac_t MAC_DEV = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_BRK = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};
#define IP_DEV  IP4(192, 168, 50, 2)
#define IP_BRK  IP4(192, 168, 50, 1)
#define IP_MASK IP4(255, 255, 255, 0)

/* ------------------------------------------------------------------ */
/* The wire                                                            */
/* ------------------------------------------------------------------ */

#define WIRE_MAX 128
struct inbox {
    uint8_t frame[WIRE_MAX][NET_FRAME_MAX];
    uint16_t len[WIRE_MAX];
    int head, count;
};

static struct net g_dev, g_brk;
static struct inbox g_to_dev, g_to_brk;
static uint32_t g_now;
static int g_cut;       /* 1: the wire is cut, frames vanish */

static int wire_tx(void *drv, const uint8_t *frame, uint16_t len) {
    struct inbox *box = drv;
    if (g_cut || box->count == WIRE_MAX) {
        return 0;
    }
    int at = (box->head + box->count) % WIRE_MAX;
    memcpy(box->frame[at], frame, len);
    box->len[at] = len;
    box->count++;
    return 0;
}

static void wire_settle(void) {
    for (int rounds = 0; rounds < 100000 && (g_to_dev.count || g_to_brk.count); rounds++) {
        struct inbox *boxes[2] = {&g_to_dev, &g_to_brk};
        struct net *nets[2] = {&g_dev, &g_brk};
        for (int b = 0; b < 2; b++) {
            if (boxes[b]->count) {
                int at = boxes[b]->head;
                boxes[b]->head = (boxes[b]->head + 1) % WIRE_MAX;
                boxes[b]->count--;
                net_input(nets[b], boxes[b]->frame[at], boxes[b]->len[at]);
            }
        }
    }
}

static void step(uint32_t ms) {
    wire_settle();
    g_now += ms;
    net_poll(&g_dev, g_now);
    net_poll(&g_brk, g_now);
    wire_settle();
}

static void run(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t++) {
        step(1);
    }
}

/* ------------------------------------------------------------------ */
/* The scripted broker                                                 */
/* ------------------------------------------------------------------ */

#define PKT_MAX 512
struct pkt {
    uint8_t first;              /* type and flags */
    uint32_t len;
    uint8_t body[300];
};

static struct {
    struct tcp_sock *sock;
    int accepted, closed, goodbyes;
    uint8_t in[4096];
    size_t in_len;
    struct pkt pkts[PKT_MAX];
    int npkts;
    /* behaviour */
    int connack;                /* return code to answer the log-in with; -1: say nothing */
    int answer;                 /* 1: confirm subscriptions, messages and pings */
    int suback_fail;
    int segments;               /* TCP segments with data received */
} g_b;

static void broker_send(const void *data, size_t len) {
    if (g_b.sock) {
        tcp_send(&g_brk, g_b.sock, data, (uint16_t)len);
    }
}

/* Take complete packets out of what has arrived, note them, answer them */
static void broker_parse(void) {
    for (;;) {
        if (g_b.in_len < 2) return;
        uint32_t len = 0;
        size_t i = 1;
        int shift = 0;
        for (;; i++) {
            if (i >= g_b.in_len) return;
            len |= (uint32_t)(g_b.in[i] & 0x7F) << shift;
            shift += 7;
            if (!(g_b.in[i] & 0x80)) { i++; break; }
            if (shift > 21) return;
        }
        if (g_b.in_len < i + len) return;

        struct pkt *p = &g_b.pkts[g_b.npkts % PKT_MAX];
        g_b.npkts++;
        p->first = g_b.in[0];
        p->len = len;
        memcpy(p->body, g_b.in + i, len > sizeof(p->body) ? sizeof(p->body) : len);
        memmove(g_b.in, g_b.in + i + len, g_b.in_len - i - len);
        g_b.in_len -= i + len;

        uint8_t type = p->first & 0xF0;
        if (type == 0x10 && g_b.connack >= 0) {
            uint8_t ack[4] = {0x20, 2, 0, (uint8_t)g_b.connack};
            broker_send(ack, 4);
            if (g_b.connack != 0) {
                tcp_close(&g_brk, g_b.sock);
            }
        } else if (type == 0xE0) {
            g_b.goodbyes++;
        } else if (g_b.answer && type == 0x80) {
            uint8_t ack[5] = {0x90, 3, p->body[0], p->body[1], g_b.suback_fail ? 0x80 : p->body[len - 1]};
            broker_send(ack, 5);
        } else if (g_b.answer && type == 0xA0) {
            uint8_t ack[4] = {0xB0, 2, p->body[0], p->body[1]};
            broker_send(ack, 4);
        } else if (g_b.answer && type == 0x30 && (p->first & 0x06) == 0x02) {
            uint32_t tl = (uint32_t)(p->body[0] << 8 | p->body[1]);
            uint8_t ack[4] = {0x40, 2, p->body[2 + tl], p->body[3 + tl]};
            broker_send(ack, 4);
        } else if (g_b.answer && type == 0xC0) {
            uint8_t ack[2] = {0xD0, 0};
            broker_send(ack, 2);
        }
    }
}

static void broker_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    switch (ev) {
        case TCP_EV_CONNECTED:
            g_b.sock = s;
            g_b.accepted++;
            g_b.in_len = 0;
            break;
        case TCP_EV_DATA:
            if (s == g_b.sock) {
                g_b.segments++;
                g_b.in_len += tcp_recv(n, s, g_b.in + g_b.in_len, (uint16_t)(sizeof(g_b.in) - g_b.in_len));
                broker_parse();
            }
            break;
        case TCP_EV_PEER_CLOSED:
            tcp_close(n, s);
            break;
        case TCP_EV_CLOSED:
            if (s == g_b.sock) {
                g_b.sock = NULL;
                g_b.closed++;
            }
            break;
        default:
            break;
    }
}

/* The broker machine also answers DNS: broker.lan is itself */
static int g_dns_queries;
static void dns_event(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                      const uint8_t *q, uint16_t len) {
    uint8_t r[300];
    static const uint8_t name[] = "\x06" "broker\x03lan";
    g_dns_queries++;
    if (len < 12 + 4 || len > 200) return;
    memcpy(r, q, len);
    int ours = len == 12 + sizeof(name) + 4 && memcmp(q + 12, name, sizeof(name)) == 0;
    wr16(r + 2, ours ? 0x8180 : 0x8183);
    uint16_t rlen = len;
    if (ours) {
        static const uint8_t rr[] = {0xC0, 12, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};
        wr16(r + 6, 1);
        memcpy(r + rlen, rr, sizeof(rr));
        wr32(r + rlen + sizeof(rr), IP_BRK);
        rlen = (uint16_t)(rlen + sizeof(rr) + 4);
    }
    udp_send(n, s, src, sport, r, rlen);
}

/* The latest packet of a type the broker received (NULL if none) */
static const struct pkt *last_pkt(uint8_t type) {
    for (int i = g_b.npkts - 1; i >= 0 && i > g_b.npkts - PKT_MAX; i--) {
        if ((g_b.pkts[i % PKT_MAX].first & 0xF0) == type) return &g_b.pkts[i % PKT_MAX];
    }
    return NULL;
}

static int count_pkts(uint8_t type) {
    int c = 0;
    for (int i = 0; i < g_b.npkts && i < PKT_MAX; i++) c += (g_b.pkts[i].first & 0xF0) == type;
    return c;
}

/* ------------------------------------------------------------------ */
/* The device's application                                            */
/* ------------------------------------------------------------------ */

static int g_ups, g_downs, g_messages;
static char g_topic[NET_MQTT_RX_MAX + 1];
static uint8_t g_payload[NET_MQTT_RX_MAX + 1];
static uint16_t g_payload_len;
static const char *g_subscribe;     /* subscribed to whenever the connection comes up */
static const char *g_reply_topic;   /* published on from inside the message callback */

static void on_event(struct net *n, int connected) {
    if (connected) {
        g_ups++;
        if (g_subscribe) {
            CHECK_EQ(mqtt_subscribe(n, g_subscribe, 1), 0);
        }
    } else {
        g_downs++;
    }
}

static void on_message(struct net *n, const char *topic, const uint8_t *payload, uint16_t len) {
    g_messages++;
    size_t tl = strlen(topic);
    CHECK(tl < sizeof(g_topic) && len < sizeof(g_payload));
    if (tl < sizeof(g_topic) && len < sizeof(g_payload)) {
        memcpy(g_topic, topic, tl + 1);
        memcpy(g_payload, payload, len);
        g_payload_len = len;
    }
    if (g_reply_topic) {
        mqtt_publish(n, g_reply_topic, payload, len, 0, 0);
    }
}

static struct mqtt_config g_cfg;

static void fresh(void) {
    memset(&g_to_dev, 0, sizeof(g_to_dev));
    memset(&g_to_brk, 0, sizeof(g_to_brk));
    memset(&g_b, 0, sizeof(g_b));
    g_b.answer = 1;
    g_now = 1000;
    g_cut = 0;
    g_ups = g_downs = g_messages = 0;
    g_dns_queries = 0;
    g_subscribe = NULL;
    g_reply_topic = NULL;
    g_payload_len = 0;
    g_topic[0] = 0;
    net_init(&g_dev, &MAC_DEV, wire_tx, &g_to_brk);
    net_init(&g_brk, &MAC_BRK, wire_tx, &g_to_dev);
    net_set_ip4(&g_dev, IP_DEV, IP_MASK, IP4_ANY);
    net_set_ip4(&g_brk, IP_BRK, IP_MASK, IP4_ANY);
    net_add_entropy(&g_dev, 0xD0E50001u);
    net_poll(&g_dev, g_now);
    net_poll(&g_brk, g_now);
    dns_set_server(&g_dev, IP_BRK);
    CHECK_EQ(tcp_listen(&g_brk, 1883, broker_event, NULL), 0);
    CHECK(udp_bind(&g_brk, 53, dns_event, NULL) != NULL);
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.host = "192.168.50.1";
    g_cfg.client_id = "coldfire-1";
    g_cfg.keepalive_s = 30;
}

/* Start the client with the current configuration and wait for it to be logged in */
static void up(void) {
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    for (int ms = 0; ms < 3000 && !mqtt_connected(&g_dev); ms++) step(1);
    CHECK(mqtt_connected(&g_dev));
}

static int dev_sockets(void) {
    int used = 0;
    for (int i = 0; i < NET_TCP_SOCKETS; i++) used += g_dev.tcp[i].state != 0;
    return used;
}

/* A PUBLISH from the broker */
static size_t make_publish(uint8_t *out, const char *topic, const void *payload, size_t len, int qos, uint16_t id) {
    size_t tl = strlen(topic), body = 2 + tl + (qos ? 2 : 0) + len, at = 0;
    out[at++] = (uint8_t)(0x30 | (qos << 1));
    if (body > 127) { out[at++] = (uint8_t)(0x80 | (body & 0x7F)); out[at++] = (uint8_t)(body >> 7); }
    else out[at++] = (uint8_t)body;
    out[at++] = (uint8_t)(tl >> 8); out[at++] = (uint8_t)tl;
    memcpy(out + at, topic, tl); at += tl;
    if (qos) { out[at++] = (uint8_t)(id >> 8); out[at++] = (uint8_t)id; }
    memcpy(out + at, payload, len);
    return at + len;
}

static void broker_publish(const char *topic, const char *text, int qos, uint16_t id) {
    uint8_t pkt[600];
    size_t len = make_publish(pkt, topic, text, strlen(text), qos, id);
    broker_send(pkt, len);
}

/* ------------------------------------------------------------------ */

static void test_connect(void) {
    printf("mqtt: connecting and logging in\n");
    const struct pkt *p;

    fresh();
    CHECK_EQ(mqtt_connected(&g_dev), 0);
    up();
    CHECK_EQ(g_ups, 1);
    CHECK_EQ(g_downs, 0);
    CHECK_EQ(g_b.accepted, 1);
    CHECK_EQ(g_dev.mqtt.connects, 1);
    /* the log-in, byte for byte: protocol "MQTT" level 4, a clean session,
     * keep-alive 30 s, then the client id */
    p = last_pkt(0x10);
    CHECK(p != NULL);
    static const uint8_t expect[] = {0, 4, 'M', 'Q', 'T', 'T', 4, 0x02, 0, 30,
                                     0, 10, 'c', 'o', 'l', 'd', 'f', 'i', 'r', 'e', '-', '1'};
    CHECK_EQ(p->first, 0x10);
    CHECK_EQ(p->len, sizeof(expect));
    CHECK(memcmp(p->body, expect, sizeof(expect)) == 0);
    CHECK_EQ(g_b.segments, 1);              /* and it went out in one piece */
    CHECK_EQ(dev_sockets(), 1);

    /* Starting twice is refused; stopping says goodbye and frees the socket */
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), -1);
    mqtt_stop(&g_dev);
    CHECK_EQ(mqtt_connected(&g_dev), 0);
    CHECK_EQ(g_downs, 1);
    run(200);
    CHECK_EQ(g_b.goodbyes, 1);
    CHECK_EQ(g_b.closed, 1);
    run(NET_TCP_TIME_WAIT_MS + 200);
    CHECK_EQ(dev_sockets(), 0);
    mqtt_stop(&g_dev);                      /* twice does no harm */
    CHECK_EQ(g_downs, 1);
    run(5000);
    CHECK_EQ(g_b.accepted, 1);              /* and it stays stopped */

    /* User name, password and a last will */
    fresh();
    g_cfg.user = "board";
    g_cfg.password = "pw:1";
    g_cfg.will_topic = "dev/state";
    g_cfg.will_message = "gone";
    g_cfg.will_retain = 1;
    g_cfg.keepalive_s = 600;
    g_cfg.port = 1883;
    up();
    p = last_pkt(0x10);
    static const uint8_t expect2[] = {0, 4, 'M', 'Q', 'T', 'T', 4, 0x80 | 0x40 | 0x20 | 0x04 | 0x02, 2, 88,
                                      0, 10, 'c', 'o', 'l', 'd', 'f', 'i', 'r', 'e', '-', '1',
                                      0, 9, 'd', 'e', 'v', '/', 's', 't', 'a', 't', 'e',
                                      0, 4, 'g', 'o', 'n', 'e',
                                      0, 5, 'b', 'o', 'a', 'r', 'd',
                                      0, 4, 'p', 'w', ':', '1'};
    CHECK_EQ(p->len, sizeof(expect2));
    CHECK(memcmp(p->body, expect2, sizeof(expect2)) == 0);

    /* A user name without a password; a will without a message */
    fresh();
    g_cfg.user = "only";
    g_cfg.will_topic = "w";
    up();
    p = last_pkt(0x10);
    CHECK_EQ(p->body[7], 0x80 | 0x04 | 0x02);
    CHECK_EQ(p->len, 10 + 12 + 3 + 2 + 6);

    /* The broker by name: looked up first */
    fresh();
    g_cfg.host = "Broker.LAN";
    up();
    CHECK_EQ(g_dns_queries, 1);
    CHECK_EQ(g_b.accepted, 1);
    /* a name nobody knows: it keeps trying, with growing pauses */
    fresh();
    g_cfg.host = "nobody.lan";
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    run(20000);
    CHECK_EQ(g_b.accepted, 0);
    CHECK(g_dns_queries >= 3 && g_dns_queries <= 6);
    CHECK_EQ(g_ups, 0);
    CHECK_EQ(dev_sockets(), 0);

    /* Configurations that cannot work are refused */
    fresh();
    struct mqtt_config bad = g_cfg;
    bad.host = NULL;
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    bad = g_cfg; bad.host = "";
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    bad = g_cfg; bad.client_id = NULL;
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    bad = g_cfg; bad.client_id = "";
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    bad = g_cfg; bad.password = "secret";               /* a password needs a user name */
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    bad = g_cfg; bad.will_topic = "";
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    static char longtext[NET_MQTT_TX_MAX + 10];
    memset(longtext, 'x', sizeof(longtext) - 1);
    bad = g_cfg; bad.user = longtext;                   /* a log-in too long to send */
    CHECK_EQ(mqtt_start(&g_dev, &bad, on_event, on_message), -1);
    CHECK_EQ(mqtt_start(&g_dev, NULL, on_event, on_message), -1);
    run(3000);
    CHECK_EQ(g_b.accepted, 0);
    /* no callbacks at all is allowed */
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, NULL, NULL), 0);
    run(500);
    CHECK(mqtt_connected(&g_dev));
    broker_publish("any", "thing", 0, 0);
    run(100);
    CHECK(mqtt_connected(&g_dev));

    /* Before the device has an address there is nothing to connect from:
     * it waits, and connects once it has one */
    fresh();
    net_set_ip4(&g_dev, IP4_ANY, IP4_ANY, IP4_ANY);
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    run(3500);
    CHECK_EQ(g_b.accepted, 0);
    net_set_ip4(&g_dev, IP_DEV, IP_MASK, IP4_ANY);
    run(5000);
    CHECK(mqtt_connected(&g_dev));
}

static void test_messages(void) {
    printf("mqtt: publishing and subscribing\n");
    const struct pkt *p;
    uint8_t pkt[700];

    fresh();
    up();
    int segs = g_b.segments;

    /* Publish, QoS 0 */
    CHECK_EQ(mqtt_publish(&g_dev, "dev/temp", "21.5", 4, 0, 0), 0);
    run(50);
    p = last_pkt(0x30);
    CHECK_EQ(p->first, 0x30);
    static const uint8_t pub0[] = {0, 8, 'd', 'e', 'v', '/', 't', 'e', 'm', 'p', '2', '1', '.', '5'};
    CHECK_EQ(p->len, sizeof(pub0));
    CHECK(memcmp(p->body, pub0, sizeof(pub0)) == 0);
    CHECK_EQ(g_b.segments, segs + 1);       /* one segment */
    /* retained, and with nothing in it */
    CHECK_EQ(mqtt_publish(&g_dev, "dev/state", NULL, 0, 0, 1), 0);
    run(50);
    p = last_pkt(0x30);
    CHECK_EQ(p->first, 0x31);
    CHECK_EQ(p->len, 2 + 9);
    /* as long as fits the TCP buffer in one go */
    static uint8_t big[1200];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (uint8_t)(i * 3);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/blob", big, sizeof(big), 0, 0), 0);
    run(100);
    p = last_pkt(0x30);
    CHECK_EQ(p->len, 2 + 8 + sizeof(big));
    CHECK_EQ(mqtt_publish(&g_dev, "dev/blob", big, 1460, 0, 0), -1);     /* too long */
    CHECK_EQ(g_dev.mqtt.published, 3);

    /* Publish, QoS 1: kept until the broker confirms it */
    g_b.answer = 0;
    CHECK_EQ(mqtt_publish(&g_dev, "dev/alarm", "fire", 4, 1, 0), 0);
    run(50);
    p = last_pkt(0x30);
    CHECK_EQ(p->first, 0x32);
    CHECK_EQ(p->len, 2 + 9 + 2 + 4);
    uint16_t id = (uint16_t)(p->body[11] << 8 | p->body[12]);
    CHECK(id != 0);
    CHECK(memcmp(p->body + 13, "fire", 4) == 0);
    CHECK(g_dev.mqtt.inflight_len != 0);
    /* meanwhile no second one, but QoS 0 still goes */
    CHECK_EQ(mqtt_publish(&g_dev, "dev/alarm", "more", 4, 1, 0), -1);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/temp", "22", 2, 0, 0), 0);
    /* a confirmation for something else changes nothing */
    uint8_t ack[4] = {0x40, 2, (uint8_t)((id + 1) >> 8), (uint8_t)(id + 1)};
    broker_send(ack, 4);
    run(50);
    CHECK(g_dev.mqtt.inflight_len != 0);
    ack[2] = (uint8_t)(id >> 8); ack[3] = (uint8_t)id;
    broker_send(ack, 4);
    run(50);
    CHECK_EQ(g_dev.mqtt.inflight_len, 0);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/alarm", "more", 4, 1, 1), 0);
    run(50);
    p = last_pkt(0x30);
    CHECK_EQ(p->first, 0x33);               /* QoS 1, retained */
    CHECK((uint16_t)(p->body[11] << 8 | p->body[12]) != id);    /* a new identifier */
    /* too long to keep a copy of */
    broker_send(ack, 4);
    ack[2] = p->body[11]; ack[3] = p->body[12];
    broker_send(ack, 4);
    run(50);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/blob", big, NET_MQTT_TX_MAX, 1, 0), -1);
    CHECK_EQ(mqtt_publish(&g_dev, "t", big, NET_MQTT_TX_MAX - 10, 1, 0), 0);
    g_b.answer = 1;

    /* What cannot be published */
    CHECK_EQ(mqtt_publish(&g_dev, "", "x", 1, 0, 0), -1);
    CHECK_EQ(mqtt_publish(&g_dev, NULL, "x", 1, 0, 0), -1);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/+/temp", "x", 1, 0, 0), -1);     /* wildcards are for subscribing */
    CHECK_EQ(mqtt_publish(&g_dev, "dev/#", "x", 1, 0, 0), -1);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/temp", "x", 1, 2, 0), -1);       /* no QoS 2 */
    CHECK_EQ(mqtt_publish(&g_dev, "dev/temp", NULL, 5, 0, 0), -1);

    /* Subscribe */
    fresh();
    up();
    CHECK_EQ(mqtt_subscribe(&g_dev, "dev/led", 1), 0);
    run(50);
    p = last_pkt(0x80);
    CHECK_EQ(p->first, 0x82);
    CHECK_EQ(p->len, 2 + 2 + 7 + 1);
    CHECK(memcmp(p->body + 2, "\0\7dev/led\1", 10) == 0);
    CHECK((p->body[0] << 8 | p->body[1]) != 0);
    CHECK_EQ(mqtt_subscribe(&g_dev, "sensors/+/temp", 0), 0);
    CHECK_EQ(mqtt_subscribe(&g_dev, "all/#", 0), 0);
    CHECK_EQ(mqtt_subscribe(&g_dev, "", 0), -1);
    CHECK_EQ(mqtt_subscribe(&g_dev, "dev/led", 2), -1);
    run(50);
    CHECK_EQ(count_pkts(0x80), 3);
    CHECK_EQ(g_dev.mqtt.subscribe_failed, 0);
    /* the broker saying no is counted */
    g_b.suback_fail = 1;
    CHECK_EQ(mqtt_subscribe(&g_dev, "secret/#", 0), 0);
    run(50);
    CHECK_EQ(g_dev.mqtt.subscribe_failed, 1);
    g_b.suback_fail = 0;
    CHECK_EQ(mqtt_unsubscribe(&g_dev, "all/#"), 0);
    run(50);
    p = last_pkt(0xA0);
    CHECK_EQ(p->first, 0xA2);
    CHECK_EQ(p->len, 2 + 2 + 5);
    CHECK(mqtt_connected(&g_dev));

    /* Messages arriving: QoS 0 */
    broker_publish("dev/led", "1", 0, 0);
    run(50);
    CHECK_EQ(g_messages, 1);
    CHECK(strcmp(g_topic, "dev/led") == 0);
    CHECK(g_payload_len == 1 && g_payload[0] == '1');
    CHECK_EQ(count_pkts(0x40), 0);          /* nothing to confirm */
    /* QoS 1: confirmed with the same identifier */
    broker_publish("dev/led", "off", 1, 0x1234);
    run(50);
    CHECK_EQ(g_messages, 2);
    CHECK(g_payload_len == 3 && memcmp(g_payload, "off", 3) == 0);
    p = last_pkt(0x40);
    CHECK(p && p->len == 2 && p->body[0] == 0x12 && p->body[1] == 0x34);
    /* an empty message */
    broker_publish("dev/led", "", 0, 0);
    run(50);
    CHECK_EQ(g_messages, 3);
    CHECK_EQ(g_payload_len, 0);
    /* the longest that fits, and binary */
    {
        uint8_t data[NET_MQTT_RX_MAX];
        for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(255 - i);
        size_t room = NET_MQTT_RX_MAX - 2 - 1;
        size_t len = make_publish(pkt, "t", data, room, 0, 0);
        broker_send(pkt, len);
        run(50);
        CHECK_EQ(g_messages, 4);
        CHECK(strcmp(g_topic, "t") == 0);
        CHECK(g_payload_len == room && memcmp(g_payload, data, room) == 0);
        /* one byte more is skipped, and what follows it is still read */
        len = make_publish(pkt, "t", data, room + 1, 0, 0);
        broker_send(pkt, len);
        broker_publish("dev/led", "after", 0, 0);
        run(50);
        CHECK_EQ(g_messages, 5);
        CHECK(g_payload_len == 5 && memcmp(g_payload, "after", 5) == 0);
        CHECK_EQ(g_dev.mqtt.skipped, 1);
        /* a much longer one, in several segments */
        static uint8_t huge[3000];
        size_t hl = 0;
        huge[hl++] = 0x30; huge[hl++] = 0x80 | (2900 & 0x7F); huge[hl++] = 2900 >> 7;
        huge[hl++] = 0; huge[hl++] = 1; huge[hl++] = 't';
        hl = 3 + 2900;
        for (size_t at = 0; at < hl; at += 900) {
            broker_send(huge + at, hl - at > 900 ? 900 : hl - at);
            run(20);
        }
        broker_publish("dev/led", "again", 0, 0);
        run(100);
        CHECK_EQ(g_messages, 6);
        CHECK(memcmp(g_payload, "again", 5) == 0);
        CHECK_EQ(g_dev.mqtt.skipped, 2);
        CHECK(mqtt_connected(&g_dev));
    }
    /* several messages in one segment */
    {
        size_t len = make_publish(pkt, "a", "1", 1, 0, 0);
        len += make_publish(pkt + len, "b", "22", 2, 1, 7);
        len += make_publish(pkt + len, "c", "333", 3, 0, 0);
        int before = g_messages;
        broker_send(pkt, len);
        run(50);
        CHECK_EQ(g_messages, before + 3);
        CHECK(strcmp(g_topic, "c") == 0 && g_payload_len == 3);
    }
    /* a message dribbling in a byte at a time */
    {
        size_t len = make_publish(pkt, "slow/topic", "payload", 7, 1, 9);
        int before = g_messages;
        for (size_t i = 0; i < len; i++) {
            broker_send(pkt + i, 1);
            run(3);
            CHECK_EQ(g_messages, before + (i == len - 1));
        }
        CHECK(strcmp(g_topic, "slow/topic") == 0 && memcmp(g_payload, "payload", 7) == 0);
    }
    /* publishing from inside the message callback */
    g_reply_topic = "dev/echo";
    broker_publish("dev/led", "ping", 0, 0);
    run(50);
    g_reply_topic = NULL;
    p = last_pkt(0x30);
    CHECK(p && p->len == 2 + 8 + 4 && memcmp(p->body + 2, "dev/echopin", 11) == 0);

    /* Not connected: nothing can be sent */
    mqtt_stop(&g_dev);
    CHECK_EQ(mqtt_publish(&g_dev, "dev/temp", "x", 1, 0, 0), -1);
    CHECK_EQ(mqtt_subscribe(&g_dev, "dev/led", 0), -1);
    CHECK_EQ(mqtt_unsubscribe(&g_dev, "dev/led"), -1);
}

static void test_keepalive_and_reconnect(void) {
    printf("mqtt: keeping alive, and coming back\n");
    const struct pkt *p;

    /* Idle for half the keep-alive time: a ping; answered: all is well */
    fresh();
    g_cfg.keepalive_s = 20;
    up();
    run(9500);
    CHECK_EQ(count_pkts(0xC0), 0);
    run(1000);
    CHECK_EQ(count_pkts(0xC0), 1);
    p = last_pkt(0xC0);
    CHECK(p->first == 0xC0 && p->len == 0);
    run(60000);
    CHECK(count_pkts(0xC0) >= 5 && count_pkts(0xC0) <= 8);
    CHECK(mqtt_connected(&g_dev));
    CHECK_EQ(g_downs, 0);
    /* publishing counts as being alive: no ping while messages flow */
    int pings = count_pkts(0xC0);
    for (int i = 0; i < 30; i++) {
        CHECK_EQ(mqtt_publish(&g_dev, "dev/tick", "x", 1, 0, 0), 0);
        run(2000);
    }
    CHECK_EQ(count_pkts(0xC0), pings);

    /* Keep-alive 0: never a ping */
    fresh();
    g_cfg.keepalive_s = 0;
    up();
    run(120000);
    CHECK_EQ(count_pkts(0xC0), 0);
    CHECK(mqtt_connected(&g_dev));

    /* The ping goes unanswered: the connection is taken for dead and set up again */
    fresh();
    g_cfg.keepalive_s = 20;
    g_subscribe = "dev/led";
    up();
    CHECK_EQ(count_pkts(0x80), 1);          /* subscribed when it came up */
    g_b.answer = 0;
    /* the ping goes out after 10 s of silence; NET_MQTT_TIMEOUT_MS later the
     * connection is given up */
    run(10000 + NET_MQTT_TIMEOUT_MS - 1000);
    CHECK(mqtt_connected(&g_dev));
    CHECK_EQ(count_pkts(0xC0), 1);
    run(2000);
    CHECK_EQ(g_downs, 1);
    g_b.answer = 1;
    run(2000);
    CHECK(mqtt_connected(&g_dev));
    CHECK_EQ(g_ups, 2);
    CHECK_EQ(g_b.accepted, 2);
    CHECK_EQ(count_pkts(0x80), 2);          /* and subscribed again */

    /* The broker hangs up: down, then back after a second */
    uint32_t t0 = g_now;
    tcp_close(&g_brk, g_b.sock);
    run(200);
    CHECK_EQ(g_downs, 2);
    CHECK_EQ(mqtt_connected(&g_dev), 0);
    for (int ms = 0; ms < 5000 && !mqtt_connected(&g_dev); ms++) step(1);
    CHECK(mqtt_connected(&g_dev));
    CHECK(g_now - t0 >= 1000 && g_now - t0 < 1700);
    CHECK_EQ(g_ups, 3);
    /* The broker resets the connection */
    tcp_abort(&g_brk, g_b.sock);
    g_b.sock = NULL;
    run(100);
    CHECK_EQ(g_downs, 3);
    run(2000);
    CHECK_EQ(g_ups, 4);

    /* The wire is cut: found out by the ping, retried with growing pauses,
     * and back when the wire is */
    g_cut = 1;
    run(10500 + NET_MQTT_TIMEOUT_MS + 500);
    CHECK_EQ(g_downs, 4);
    run(120000);
    CHECK_EQ(g_ups, 4);
    CHECK(g_dev.mqtt.retries >= 3);
    CHECK(dev_sockets() <= 1);              /* attempts do not pile up */
    g_cut = 0;
    run(NET_MQTT_RETRY_MAX_MS + NET_MQTT_TIMEOUT_MS + 5000);
    CHECK(mqtt_connected(&g_dev));
    CHECK_EQ(g_ups, 5);
    CHECK_EQ(g_dev.mqtt.retries, 0);

    /* Nobody listening on the port: 1, 2, 4 ... seconds between attempts,
     * at most a minute */
    fresh();
    tcp_unlisten(&g_brk, 1883);
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    uint32_t last = g_now, gaps[10];
    int attempts = 0;
    uint32_t resets = g_brk.stats.tcp_resets_tx;
    while (attempts < 10 && g_now < 1000 + 600000) {
        step(1);
        if (g_brk.stats.tcp_resets_tx != resets) {
            resets = g_brk.stats.tcp_resets_tx;
            gaps[attempts++] = g_now - last;
            last = g_now;
        }
    }
    CHECK_EQ(attempts, 10);
    CHECK(gaps[1] >= 1000 && gaps[1] < 1100);
    CHECK(gaps[2] >= 2000 && gaps[2] < 2100);
    CHECK(gaps[3] >= 4000 && gaps[3] < 4100);
    CHECK(gaps[7] >= 60000 && gaps[7] < 60100);
    CHECK(gaps[9] >= 60000 && gaps[9] < 60100);
    CHECK_EQ(g_ups, 0);
    CHECK_EQ(g_downs, 0);                   /* never up, so never reported down */
    /* the port opens: connected at the next attempt */
    CHECK_EQ(tcp_listen(&g_brk, 1883, broker_event, NULL), 0);
    run(61000);
    CHECK(mqtt_connected(&g_dev));

    /* The broker refuses the log-in (wrong password): noted, tried again later */
    fresh();
    g_b.connack = 5;
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    run(8000);
    CHECK_EQ(mqtt_connected(&g_dev), 0);
    CHECK_EQ(g_ups, 0);
    CHECK(g_dev.mqtt.refused >= 3 && g_dev.mqtt.refused <= 4);
    CHECK_EQ(g_dev.mqtt.refusal, 5);
    CHECK_EQ(g_b.accepted, (int)g_dev.mqtt.refused);
    g_b.connack = 0;
    run(9000);
    CHECK(mqtt_connected(&g_dev));
    CHECK_EQ(g_dev.mqtt.refusal, 0);

    /* The broker takes the connection and says nothing: given up after the
     * time limit, tried again */
    fresh();
    g_b.connack = -1;
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    run(NET_MQTT_TIMEOUT_MS - 500);
    CHECK_EQ(g_b.accepted, 1);
    run(3000);
    CHECK_EQ(g_b.accepted, 2);
    CHECK_EQ(g_ups, 0);

    /* A QoS 1 message the broker never confirmed is sent again, marked as
     * a repeat, when the connection is back */
    fresh();
    up();
    g_b.answer = 0;
    CHECK_EQ(mqtt_publish(&g_dev, "dev/alarm", "fire", 4, 1, 0), 0);
    run(100);
    p = last_pkt(0x30);
    uint8_t id_hi = p->body[11], id_lo = p->body[12];
    tcp_abort(&g_brk, g_b.sock);
    g_b.sock = NULL;
    g_b.answer = 1;
    run(3000);
    CHECK(mqtt_connected(&g_dev));
    CHECK_EQ(count_pkts(0x30), 2);
    p = last_pkt(0x30);
    CHECK_EQ(p->first, 0x3A);               /* QoS 1 with the repeat flag */
    CHECK(p->body[11] == id_hi && p->body[12] == id_lo);
    CHECK(memcmp(p->body + 13, "fire", 4) == 0);
    CHECK_EQ(g_dev.mqtt.inflight_len, 0);   /* and this time it was confirmed */

    /* Every TCP socket in use when it wants to connect: it waits its turn */
    fresh();
    struct tcp_sock *held[NET_TCP_SOCKETS];
    tcp_listen(&g_brk, 9, broker_event, NULL);
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        held[i] = tcp_connect(&g_dev, IP_BRK, 9, NULL, NULL);
        run(1100);
    }
    CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
    run(5000);
    CHECK_EQ(mqtt_connected(&g_dev), 0);
    tcp_abort(&g_dev, held[0]);
    run(10000);
    if (!mqtt_connected(&g_dev)) {
        printf("  device: mqtt state %u retries %u; sockets:", g_dev.mqtt.state, g_dev.mqtt.retries);
        for (int i = 0; i < NET_TCP_SOCKETS; i++) printf(" %u", g_dev.tcp[i].state);
        printf("; broker sockets:");
        for (int i = 0; i < NET_TCP_SOCKETS; i++) printf(" %u(port %u)", g_brk.tcp[i].state, g_brk.tcp[i].lport);
        printf("; broker accepted %d\n", g_b.accepted);
    }
    CHECK(mqtt_connected(&g_dev));
}

static void test_hostile_broker(void) {
    printf("mqtt: a broker that misbehaves\n");

    /* Each of these ends the connection (which is then set up afresh) */
    static const struct { const char *what; uint8_t bytes[12]; size_t len; } bad[] = {
        {"a length of five bytes", {0x30, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}, 6},
        {"a message with QoS 2", {0x34, 5, 0, 1, 't', 0, 1}, 7},
        {"a message with QoS 3", {0x36, 5, 0, 1, 't', 0, 1}, 7},
        {"a topic longer than the packet", {0x30, 4, 0, 9, 't', 'x'}, 6},
        {"an empty topic", {0x30, 3, 0, 0, 'x'}, 5},
        {"a topic with a zero byte", {0x30, 5, 0, 3, 'a', 0, 'b'}, 7},
        {"a message too short for a topic", {0x30, 1, 0}, 3},
        {"QoS 1 without room for the identifier", {0x32, 3, 0, 1, 't'}, 5},
        {"QoS 1 with identifier zero", {0x32, 5, 0, 1, 't', 0, 0}, 7},
        {"a second answer to the log-in", {0x20, 2, 0, 0}, 4},
        {"a log-in (clients send that)", {0x10, 2, 0, 0}, 4},
        {"a subscription request", {0x82, 5, 0, 1, 0, 1, 't'}, 7},
        {"a ping request", {0xC0, 0}, 2},
        {"a goodbye", {0xE0, 0}, 2},
        {"packet type 0", {0x00, 0}, 2},
        {"packet type 15", {0xF0, 0}, 2},
        {"a confirmation of the wrong length", {0x40, 3, 0, 1, 0}, 5},
        {"a confirmation with flags", {0x41, 2, 0, 1}, 4},
        {"a subscription answer too short", {0x90, 2, 0, 1}, 4},
        {"an unsubscription answer too long", {0xB0, 3, 0, 1, 0}, 5},
        {"a ping answer with content", {0xD0, 1, 0}, 3},
        {"a second-stage QoS 2 packet", {0x50, 2, 0, 1}, 4},
        {"a very long packet that is no message", {0x90, 0xFF, 0x7F}, 3},
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        fresh();
        up();
        int messages = g_messages;
        broker_send(bad[i].bytes, bad[i].len);
        run(100);
        if (mqtt_connected(&g_dev) || g_downs != 1) printf("  %s\n", bad[i].what);
        CHECK_EQ(mqtt_connected(&g_dev), 0);
        CHECK_EQ(g_downs, 1);
        CHECK_EQ(g_dev.mqtt.protocol_errors, 1);
        CHECK_EQ(g_messages, messages);     /* nothing was handed to the application */
        run(2500);
        CHECK(mqtt_connected(&g_dev));      /* and it comes back */
        CHECK_EQ(g_ups, 2);
    }

    /* Anything but a proper answer to the log-in ends the attempt */
    static const struct { uint8_t bytes[8]; size_t len; } first[] = {
        {{0x30, 3, 0, 1, 't'}, 5},          /* a message before the answer */
        {{0xD0, 0}, 2},
        {{0x20, 1, 0}, 3},                  /* an answer of the wrong length */
        {{0x20, 3, 0, 0, 0}, 5},
        {{0x21, 2, 0, 0}, 4},               /* with flags */
        {{0x20, 2, 0x02, 0}, 4},            /* with reserved bits set */
        {{0x30, 0xFF, 0x7F}, 3},            /* something very long */
    };
    for (unsigned i = 0; i < sizeof(first) / sizeof(first[0]); i++) {
        fresh();
        g_b.connack = -1;
        CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
        run(300);
        CHECK_EQ(g_b.accepted, 1);
        broker_send(first[i].bytes, first[i].len);
        run(200);
        CHECK_EQ(g_ups, 0);
        CHECK_EQ(g_dev.mqtt.protocol_errors, 1);
        CHECK_EQ(g_b.closed, 1);
    }
    /* every refusal code is a refusal */
    for (int rc = 1; rc < 256; rc += 17) {
        fresh();
        g_b.connack = rc;
        CHECK_EQ(mqtt_start(&g_dev, &g_cfg, on_event, on_message), 0);
        run(500);
        CHECK_EQ(g_ups, 0);
        CHECK_EQ(g_dev.mqtt.refusal, rc);
    }

    /* Damaged and random streams from the broker */
    static const uint8_t seeds[][24] = {
        {0x30, 9, 0, 3, 'a', '/', 'b', 'h', 'e', 'l', 'l'},
        {0x32, 11, 0, 3, 'a', '/', 'b', 0, 5, 'h', 'e', 'l', 'l'},
        {0x90, 3, 0, 1, 0},
        {0x40, 2, 0, 1},
        {0xD0, 0},
        {0xB0, 2, 0, 1},
    };
    static const size_t seed_len[] = {11, 13, 5, 4, 2, 4};
    int rounds = 150000, drops = 0, msgs = 0;
    srand(20261222);
    fresh();
    g_cfg.keepalive_s = 0;
    up();
    for (int i = 0; i < rounds; i++) {
        uint8_t buf[400];
        size_t len = 0;
        int pieces = 1 + rand() % 3;
        for (int k = 0; k < pieces; k++) {
            if (rand() % 12 == 0) {
                size_t l = (size_t)(rand() % 60);
                for (size_t j = 0; j < l; j++) buf[len + j] = (uint8_t)rand();
                len += l;
            } else {
                int which = rand() % 6;
                memcpy(buf + len, seeds[which], seed_len[which]);
                if (rand() % 4 == 0) buf[len + (size_t)rand() % seed_len[which]] = (uint8_t)rand();
                if (rand() % 30 == 0) buf[len + 1] = (uint8_t)rand();
                len += seed_len[which];
            }
        }
        if (i % 25 == 24 && mqtt_connected(&g_dev) && g_dev.mqtt.rx_stage != 0) {
            /* stuck in the middle of a packet whose damaged length promised
             * more than came: start with a fresh connection */
            tcp_abort(&g_brk, g_b.sock);
            g_b.sock = NULL;
            step(1);
        }
        if (!mqtt_connected(&g_dev)) {
            /* bring it back without waiting out the pause */
            g_dev.mqtt.retries = 0;
            for (int ms = 0; ms < 3000 && !mqtt_connected(&g_dev); ms++) step(1);
            if (!mqtt_connected(&g_dev)) { CHECK(mqtt_connected(&g_dev)); break; }
            drops++;
        }
        int before = g_messages;
        broker_send(buf, len);
        step(1);
        step(1);
        msgs += g_messages - before;
        /* what must hold whatever arrives: a known state, and while a packet's
         * content is being taken, no more of it than its length */
        if (g_dev.mqtt.state > 5 || dev_sockets() > NET_TCP_SOCKETS ||
            (g_dev.mqtt.rx_stage >= 2 && (g_dev.mqtt.rx_have > g_dev.mqtt.rx_total ||
                                         (g_dev.mqtt.rx_stage == 2 && g_dev.mqtt.rx_total > NET_MQTT_RX_MAX)))) {
            CHECK(0);
            break;
        }
    }
    CHECK(drops > 1000);
    CHECK(msgs > 5000);
    CHECK_EQ(g_ups, drops + 1);
    printf("  %d damaged or random streams: %d messages delivered, connection ended and set up again %d times\n",
           rounds, msgs, drops);
}

int main(void) {
    (void)capture_tx;       /* test_util.h's capturing driver is not used here */
    test_connect();
    test_messages();
    test_keepalive_and_reconnect();
    test_hostile_broker();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
