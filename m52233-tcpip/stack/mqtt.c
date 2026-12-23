/*
 * MQTT client, protocol version 3.1.1 (OASIS standard, 2014).
 *
 * Connects to a broker, logs in, and stays connected, trying again with a
 * growing pause when the connection fails. Publishes with QoS 0 or 1,
 * subscribes, and hands arriving messages to the application.
 *
 * Whatever the broker sends is checked before it is used: lengths against
 * the packet and against the buffers, packet types against what a broker
 * may send, and what does not fit the protocol ends the connection (which
 * is then set up afresh).
 *
 * Not implemented: QoS 2, persistent sessions (every connection starts
 * clean, so subscriptions have to be made again), more than one
 * unconfirmed QoS 1 message at a time, TLS, MQTT 5.
 */
#include <string.h>
#include "net.h"

#if NET_WITH_MQTT

#if NET_MQTT_RX_MAX < 32 || NET_MQTT_RX_MAX > 60000 || NET_MQTT_TX_MAX < 64 || NET_MQTT_TX_MAX > 1400
#error "NET_MQTT_RX_MAX must be 32 to 60000 and NET_MQTT_TX_MAX 64 to 1400"
#endif

#define MQTT_PORT           1883

/* Packet types (the upper four bits of the first byte) */
#define MQTT_CONNECT        0x10
#define MQTT_CONNACK        0x20
#define MQTT_PUBLISH        0x30
#define MQTT_PUBACK         0x40
#define MQTT_SUBSCRIBE      0x82    /* with the flag bits the standard requires */
#define MQTT_SUBACK         0x90
#define MQTT_UNSUBSCRIBE    0xA2
#define MQTT_UNSUBACK       0xB0
#define MQTT_PINGREQ        0xC0
#define MQTT_PINGRESP       0xD0
#define MQTT_DISCONNECT     0xE0

#define PUBLISH_DUP         0x08
#define PUBLISH_RETAIN      0x01

enum {
    MQ_OFF = 0,
    MQ_WAITING,         /* until timer_ms, then try (again) */
    MQ_RESOLVING,       /* looking the broker's name up */
    MQ_CONNECTING,      /* TCP connection being opened */
    MQ_LOGIN,           /* CONNECT sent, waiting for the broker's answer */
    MQ_UP
};

enum { RX_TYPE = 0, RX_LENGTH, RX_BODY, RX_SKIP };

static void mqtt_attempt(struct net *n);

static uint16_t text_len(const char *s) {
    uint16_t len = 0;
    if (s) {
        while (s[len] && len < 0xFFFF) {
            len++;
        }
    }
    return len;
}

/* ------------------------------------------------------------------ */
/* Connection up and down                                              */
/* ------------------------------------------------------------------ */

/* The attempt failed or the connection is gone: wait, then try again */
static void mqtt_down(struct net *n) {
    struct mqtt_client *m = &n->mqtt;
    int was_up = m->state == MQ_UP;

    m->sock = NULL;
    m->rx_stage = RX_TYPE;
    m->ping_waiting = 0;

    uint32_t pause = 1000u << (m->retries > 6 ? 6 : m->retries);
    if (pause > NET_MQTT_RETRY_MAX_MS) {
        pause = NET_MQTT_RETRY_MAX_MS;
    }
    if (m->retries < 255) {
        m->retries++;
    }
    m->state = MQ_WAITING;
    m->timer_ms = n->now_ms + pause;

    if (was_up) {
        m->disconnects++;
        if (m->on_event) {
            m->on_event(n, 0);
        }
    }
}

/* Drop the connection at once */
static void mqtt_drop(struct net *n) {
    struct mqtt_client *m = &n->mqtt;
    struct tcp_sock *s = m->sock;

    m->sock = NULL;                     /* its events are no longer ours */
    if (s) {
        tcp_abort(n, s);
    }
    mqtt_down(n);
}

static void mqtt_protocol_error(struct net *n) {
    n->mqtt.protocol_errors++;
    mqtt_drop(n);
}

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

/* The "remaining length" of a packet, 1 to 4 bytes. Returns how many. */
static uint8_t put_length(uint8_t *p, uint32_t len) {
    uint8_t count = 0;
    do {
        uint8_t byte = (uint8_t)(len & 0x7F);
        len >>= 7;
        if (len) {
            byte |= 0x80;
        }
        p[count++] = byte;
    } while (len);
    return count;
}

static uint8_t *put_text(uint8_t *p, const char *s, uint16_t len) {
    wr16(p, len);
    if (len) {
        memcpy(p + 2, s, len);
    }
    return p + 2 + len;
}

/* Add bytes to the packet being put together. The caller has made sure
 * there is room. mqtt_flush() sends the packet, in one piece. */
static void mqtt_send(struct net *n, const void *data, uint16_t len) {
    if (len) {
        tcp_queue(n, n->mqtt.sock, data, len);
    }
}

static void mqtt_flush(struct net *n) {
    tcp_flush(n, n->mqtt.sock);
    n->mqtt.sent_ms = n->now_ms;
}

/* A packet of type, with the 16-bit value id after the fixed header */
static int mqtt_send_short(struct net *n, uint8_t type, int with_id, uint16_t id) {
    uint8_t pkt[4];

    if (tcp_tx_space(n->mqtt.sock) < sizeof(pkt)) {
        return -1;
    }
    pkt[0] = type;
    pkt[1] = with_id ? 2 : 0;
    wr16(pkt + 2, id);
    mqtt_send(n, pkt, with_id ? 4 : 2);
    mqtt_flush(n);
    return 0;
}

static uint16_t mqtt_new_id(struct mqtt_client *m) {
    if (++m->next_id == 0) {
        m->next_id = 1;                 /* zero is not a valid identifier */
    }
    return m->next_id;
}

/* The size of the CONNECT packet for this configuration, after its fixed header */
static uint32_t connect_size(const struct mqtt_config *c) {
    uint32_t size = 10u + 2u + text_len(c->client_id);
    if (c->will_topic) {
        size += 2u + text_len(c->will_topic) + 2u + text_len(c->will_message);
    }
    if (c->user) {
        size += 2u + text_len(c->user);
    }
    if (c->password) {
        size += 2u + text_len(c->password);
    }
    return size;
}

/* Log in (the size was checked when the client was started) */
static void mqtt_send_connect(struct net *n) {
    struct mqtt_client *m = &n->mqtt;
    const struct mqtt_config *c = &m->cfg;
    uint8_t head[5 + 10];
    uint8_t text[2];
    uint8_t flags = 0x02;               /* a clean session */

    if (c->will_topic) {
        flags |= 0x04 | (c->will_retain ? 0x20 : 0);
    }
    if (c->user) {
        flags |= 0x80;
    }
    if (c->password) {
        flags |= 0x40;
    }

    uint8_t at = 0;
    head[at++] = MQTT_CONNECT;
    at = (uint8_t)(at + put_length(head + at, connect_size(c)));
    memcpy(head + at, "\0\4MQTT\4", 7);
    at = (uint8_t)(at + 7);
    head[at++] = flags;
    wr16(head + at, c->keepalive_s);
    at = (uint8_t)(at + 2);
    mqtt_send(n, head, at);

    const char *parts[5] = {c->client_id, c->will_topic, c->will_topic ? (c->will_message ? c->will_message : "") : NULL,
                            c->user, c->password};
    for (int i = 0; i < 5; i++) {
        if (parts[i] || i == 0) {
            uint16_t len = text_len(parts[i]);
            wr16(text, len);
            mqtt_send(n, text, 2);
            mqtt_send(n, parts[i], len);
        }
    }
    mqtt_flush(n);
}

/* ------------------------------------------------------------------ */
/* Receiving                                                           */
/* ------------------------------------------------------------------ */

/* A whole packet is in m->rx (rx_total bytes after the fixed header) */
static void mqtt_packet(struct net *n) {
    struct mqtt_client *m = &n->mqtt;
    uint8_t type = m->rx_type & 0xF0, flags = m->rx_type & 0x0F;
    uint32_t len = m->rx_total;
    uint8_t *p = m->rx;

    m->ping_waiting = 0;                /* the broker is alive */

    if (m->state == MQ_LOGIN) {
        /* The only thing a broker may send first is its answer to the log-in */
        if (type != MQTT_CONNACK || flags != 0 || len != 2 || (p[0] & 0xFE) != 0) {
            mqtt_protocol_error(n);
            return;
        }
        if (p[1] != 0) {
            /* Refused: wrong password, client id not accepted, ... */
            m->refused++;
            m->refusal = p[1];
            mqtt_drop(n);
            return;
        }
        m->state = MQ_UP;
        m->retries = 0;
        m->refusal = 0;
        m->connects++;
        if (m->inflight_len) {
            /* The message the broker never confirmed: again, marked as a repeat */
            if (tcp_tx_space(m->sock) >= m->inflight_len) {
                m->inflight[0] |= PUBLISH_DUP;
                mqtt_send(n, m->inflight, m->inflight_len);
                mqtt_flush(n);
            } else {
                m->inflight_len = 0;
            }
        }
        if (m->on_event) {
            m->on_event(n, 1);
        }
        return;
    }

    switch (type) {
        case MQTT_PUBLISH: {
            uint8_t qos = (uint8_t)((flags >> 1) & 3);
            if (qos > 1 || len < 2) {
                mqtt_protocol_error(n);     /* QoS 2 was never asked for */
                return;
            }
            uint32_t topic_len = rd16(p);
            uint32_t header = 2u + topic_len + (qos ? 2u : 0u);
            if (topic_len == 0 || header > len) {
                mqtt_protocol_error(n);
                return;
            }
            uint16_t id = qos ? rd16(p + 2 + topic_len) : 0;
            if (qos && id == 0) {
                mqtt_protocol_error(n);
                return;
            }
            for (uint32_t i = 0; i < topic_len; i++) {
                if (p[2 + i] == 0) {
                    mqtt_protocol_error(n); /* would cut the topic short unnoticed */
                    return;
                }
            }
            /* Move the topic down over its length field, which makes room
             * for a zero at its end without touching what follows */
            memmove(p, p + 2, topic_len);
            p[topic_len] = '\0';

            m->received++;
            if (qos && mqtt_send_short(n, MQTT_PUBACK, 1, id) != 0) {
                mqtt_protocol_error(n);     /* cannot confirm: start over */
                return;
            }
            if (m->on_message) {
                m->on_message(n, (const char *)p, p + header, (uint16_t)(len - header));
            }
            break;
        }

        case MQTT_PUBACK:
            if (flags != 0 || len != 2) {
                mqtt_protocol_error(n);
                return;
            }
            if (m->inflight_len && rd16(p) == m->inflight_id) {
                m->inflight_len = 0;        /* delivered */
            }
            break;

        case MQTT_SUBACK:
            if (flags != 0 || len < 3) {
                mqtt_protocol_error(n);
                return;
            }
            if (p[2] & 0x80) {
                m->subscribe_failed++;      /* the broker would not have it */
            }
            break;

        case MQTT_UNSUBACK:
            if (flags != 0 || len != 2) {
                mqtt_protocol_error(n);
            }
            break;

        case MQTT_PINGRESP:
            if (flags != 0 || len != 0) {
                mqtt_protocol_error(n);
            }
            break;

        default:
            /* Nothing else is for a client to receive */
            mqtt_protocol_error(n);
            break;
    }
}

/* Take what TCP has, packet by packet */
static void mqtt_receive(struct net *n) {
    struct mqtt_client *m = &n->mqtt;

    while (m->sock && (m->state == MQ_LOGIN || m->state == MQ_UP) && tcp_rx_available(m->sock)) {
        struct tcp_sock *s = m->sock;
        uint8_t byte;

        switch (m->rx_stage) {
            case RX_TYPE:
                tcp_recv(n, s, &m->rx_type, 1);
                m->rx_total = 0;
                m->rx_len_bytes = 0;
                m->rx_stage = RX_LENGTH;
                break;

            case RX_LENGTH:
                tcp_recv(n, s, &byte, 1);
                m->rx_total |= (uint32_t)(byte & 0x7F) << (7 * m->rx_len_bytes);
                m->rx_len_bytes++;
                if (byte & 0x80) {
                    if (m->rx_len_bytes == 4) {
                        mqtt_protocol_error(n);     /* a length never takes more than four bytes */
                    }
                    break;
                }
                m->rx_have = 0;
                if (m->rx_total == 0) {
                    m->rx_stage = RX_TYPE;
                    mqtt_packet(n);
                } else if (m->rx_total > NET_MQTT_RX_MAX) {
                    if ((m->rx_type & 0xF0) != MQTT_PUBLISH || m->state != MQ_UP) {
                        mqtt_protocol_error(n);     /* only a message can be that long */
                        break;
                    }
                    m->skipped++;                   /* too long for us: let it pass */
                    m->rx_stage = RX_SKIP;
                } else {
                    m->rx_stage = RX_BODY;
                }
                break;

            case RX_BODY:
                m->rx_have += tcp_recv(n, s, m->rx + m->rx_have, (uint16_t)(m->rx_total - m->rx_have));
                if (m->rx_have == m->rx_total) {
                    m->rx_stage = RX_TYPE;
                    mqtt_packet(n);
                }
                break;

            default: {  /* RX_SKIP */
                uint32_t left = m->rx_total - m->rx_have;
                m->rx_have += tcp_recv(n, s, m->rx, left > NET_MQTT_RX_MAX ? NET_MQTT_RX_MAX : (uint16_t)left);
                if (m->rx_have == m->rx_total) {
                    m->rx_stage = RX_TYPE;
                }
                break;
            }
        }
    }
}

static void mqtt_tcp_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    struct mqtt_client *m = &n->mqtt;

    if (s != m->sock || m->state == MQ_OFF) {
        return;                         /* a connection we have let go of */
    }
    switch (ev) {
        case TCP_EV_CONNECTED:
            m->rx_stage = RX_TYPE;
            m->state = MQ_LOGIN;
            m->timer_ms = n->now_ms + NET_MQTT_TIMEOUT_MS;
            mqtt_send_connect(n);
            break;

        case TCP_EV_DATA:
            mqtt_receive(n);
            break;

        case TCP_EV_PEER_CLOSED:
            /* The broker hung up */
            m->sock = NULL;
            tcp_close(n, s);
            mqtt_down(n);
            break;

        case TCP_EV_CLOSED:
            /* Refused, timed out or reset */
            mqtt_down(n);
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Connecting                                                          */
/* ------------------------------------------------------------------ */

static void mqtt_resolved(struct net *n, const char *name, ip4_t addr, void *user) {
    struct mqtt_client *m = &n->mqtt;
    (void)name;
    (void)user;

    if (m->state != MQ_RESOLVING) {
        return;                         /* stopped meanwhile */
    }
    if (addr == IP4_ANY) {
        mqtt_down(n);
        return;
    }
    m->sock = tcp_connect(n, addr, m->cfg.port ? m->cfg.port : MQTT_PORT, mqtt_tcp_event, NULL);
    if (!m->sock) {
        mqtt_down(n);                   /* no socket free, or no address yet */
        return;
    }
    m->state = MQ_CONNECTING;
    m->timer_ms = n->now_ms + NET_MQTT_TIMEOUT_MS;
}

static void mqtt_attempt(struct net *n) {
    struct mqtt_client *m = &n->mqtt;

    m->state = MQ_RESOLVING;
    if (n->ip == IP4_ANY || dns_resolve(n, m->cfg.host, mqtt_resolved, NULL) != 0) {
        /* No address of our own yet, or the look-up could not be started */
        if (m->state == MQ_RESOLVING) {
            mqtt_down(n);
        }
    }
}

void mqtt_poll(struct net *n) {
    struct mqtt_client *m = &n->mqtt;
    int due = (int32_t)(n->now_ms - m->timer_ms) >= 0;

    switch (m->state) {
        case MQ_WAITING:
            if (due) {
                mqtt_attempt(n);
            }
            break;

        case MQ_CONNECTING:
        case MQ_LOGIN:
            if (due) {
                mqtt_drop(n);           /* the broker does not answer */
            }
            break;

        case MQ_UP:
            if (m->ping_waiting) {
                if (n->now_ms - m->ping_ms >= NET_MQTT_TIMEOUT_MS) {
                    mqtt_drop(n);       /* no answer to the ping: the connection is dead */
                }
            } else if (m->cfg.keepalive_s &&
                       n->now_ms - m->sent_ms >= (uint32_t)m->cfg.keepalive_s * 500u) {
                /* Idle for half the agreed time: show that we are alive */
                if (mqtt_send_short(n, MQTT_PINGREQ, 0, 0) == 0) {
                    m->ping_waiting = 1;
                    m->ping_ms = n->now_ms;
                }
            }
            break;

        default:
            break;                      /* off, or the resolver will call back */
    }
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */
/* ------------------------------------------------------------------ */

int mqtt_start(struct net *n, const struct mqtt_config *cfg, mqtt_event_fn on_event,
               mqtt_message_fn on_message) {
    struct mqtt_client *m = &n->mqtt;

    if (m->state != MQ_OFF || !cfg || !cfg->host || !cfg->host[0] || !cfg->client_id ||
        !cfg->client_id[0] || (cfg->password && !cfg->user) ||
        (cfg->will_topic && !cfg->will_topic[0]) ||
        connect_size(cfg) + 5u > NET_MQTT_TX_MAX) {
        return -1;
    }

    memset(m, 0, sizeof(*m));
    m->cfg = *cfg;
    m->on_event = on_event;
    m->on_message = on_message;
    m->state = MQ_WAITING;
    m->timer_ms = n->now_ms;            /* the first attempt at the next poll */
    return 0;
}

void mqtt_stop(struct net *n) {
    struct mqtt_client *m = &n->mqtt;
    struct tcp_sock *s = m->sock;
    int was_up = m->state == MQ_UP;

    if (m->state == MQ_OFF) {
        return;
    }
    m->sock = NULL;
    if (s) {
        if (was_up) {
            /* A goodbye, so that the broker does not publish our will */
            static const uint8_t bye[2] = {MQTT_DISCONNECT, 0};
            tcp_send(n, s, bye, sizeof(bye));
            tcp_close(n, s);
        } else {
            tcp_abort(n, s);
        }
    }
    m->state = MQ_OFF;
    m->inflight_len = 0;
    if (was_up) {
        m->disconnects++;
        if (m->on_event) {
            m->on_event(n, 0);
        }
    }
}

int mqtt_connected(const struct net *n) {
    return n->mqtt.state == MQ_UP;
}

/* A topic to publish on: not empty, no wildcards */
static int topic_ok(const char *topic, int filter) {
    if (!topic || !topic[0]) {
        return 0;
    }
    if (!filter) {
        for (const char *p = topic; *p; p++) {
            if (*p == '+' || *p == '#') {
                return 0;
            }
        }
    }
    return 1;
}

int mqtt_publish(struct net *n, const char *topic, const void *payload, uint16_t len,
                 int qos, int retain) {
    struct mqtt_client *m = &n->mqtt;
    uint8_t head[5 + 2];

    if (m->state != MQ_UP || !topic_ok(topic, 0) || qos < 0 || qos > 1 || (len && !payload)) {
        return -1;
    }
    uint16_t topic_len = text_len(topic);
    uint32_t body = 2u + topic_len + (qos ? 2u : 0u) + len;
    uint32_t total = 1u + 4u + body;    /* at most; the length field may be shorter */

    if (total > tcp_tx_space(m->sock)) {
        return -1;
    }

    if (qos == 0) {
        uint8_t at = 0;
        head[at++] = (uint8_t)(MQTT_PUBLISH | (retain ? PUBLISH_RETAIN : 0));
        at = (uint8_t)(at + put_length(head + at, body));
        wr16(head + at, topic_len);
        at = (uint8_t)(at + 2);
        mqtt_send(n, head, at);
        mqtt_send(n, topic, topic_len);
        mqtt_send(n, payload, len);
    } else {
        /* Kept whole until the broker confirms it */
        if (m->inflight_len || total > NET_MQTT_TX_MAX) {
            return -1;
        }
        uint8_t *p = m->inflight;
        *p++ = (uint8_t)(MQTT_PUBLISH | 0x02 | (retain ? PUBLISH_RETAIN : 0));
        p += put_length(p, body);
        p = put_text(p, topic, topic_len);
        m->inflight_id = mqtt_new_id(m);
        wr16(p, m->inflight_id);
        p += 2;
        if (len) {
            memcpy(p, payload, len);
        }
        m->inflight_len = (uint16_t)(p + len - m->inflight);
        mqtt_send(n, m->inflight, m->inflight_len);
    }
    mqtt_flush(n);
    m->published++;
    return 0;
}

/* SUBSCRIBE and UNSUBSCRIBE differ only in the type and the QoS byte */
static int mqtt_sub_request(struct net *n, uint8_t type, const char *topic, int qos) {
    struct mqtt_client *m = &n->mqtt;
    uint8_t head[5 + 4];

    if (m->state != MQ_UP || !topic_ok(topic, 1) || qos < 0 || qos > 1) {
        return -1;
    }
    uint16_t topic_len = text_len(topic);
    uint32_t body = 2u + 2u + topic_len + (type == MQTT_SUBSCRIBE ? 1u : 0u);
    if (body + 5u > tcp_tx_space(m->sock) || body + 5u > NET_MQTT_TX_MAX) {
        return -1;
    }

    uint8_t at = 0;
    head[at++] = type;
    at = (uint8_t)(at + put_length(head + at, body));
    wr16(head + at, mqtt_new_id(m));
    wr16(head + at + 2, topic_len);
    at = (uint8_t)(at + 4);
    mqtt_send(n, head, at);
    mqtt_send(n, topic, topic_len);
    if (type == MQTT_SUBSCRIBE) {
        uint8_t q = (uint8_t)qos;
        mqtt_send(n, &q, 1);
    }
    mqtt_flush(n);
    return 0;
}

int mqtt_subscribe(struct net *n, const char *topic, int qos) {
    return mqtt_sub_request(n, MQTT_SUBSCRIBE, topic, qos);
}

int mqtt_unsubscribe(struct net *n, const char *topic) {
    return mqtt_sub_request(n, MQTT_UNSUBSCRIBE, topic, 0);
}

#endif /* NET_WITH_MQTT */
