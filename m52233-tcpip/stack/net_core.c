/*
 * Interface set-up, Ethernet framing and the Internet checksum.
 */
#include <string.h>
#include "net.h"

const mac_t NET_MAC_BROADCAST = {{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};

static void net_rekey(struct net *n);

void net_init(struct net *n, const mac_t *mac, net_tx_fn tx, void *drv) {
    memset(n, 0, sizeof(*n));
    n->mac = *mac;
    n->tx = tx;
    n->drv = drv;
    /* Start the IP identification at a value that differs between boards */
    n->ip_id = (uint16_t)(((uint16_t)mac->b[4] << 8) | mac->b[5]);
    n->tcp_isn = ((uint32_t)mac->b[2] << 24) | ((uint32_t)mac->b[3] << 16) | n->ip_id;
    /* A starting key from the MAC address only: predictable until the
     * port calls net_add_entropy() */
    n->secret[0] = 0x9E3779B9u ^ (((uint32_t)mac->b[0] << 24) | ((uint32_t)mac->b[1] << 16) |
                                  ((uint32_t)mac->b[2] << 8) | mac->b[3]);
    n->secret[1] = 0x7F4A7C15u ^ (((uint32_t)mac->b[4] << 8) | mac->b[5]);
    n->secret_old[0] = n->secret[0];
    n->secret_old[1] = n->secret[1];
    n->pool[0] = n->secret[1];
    n->pool[1] = n->secret[0];
    n->tcp_port = (uint16_t)(49152u + (n->ip_id & 0x0FFFu));
}

/* ------------------------------------------------------------------ */
/* Secret key, keyed hash, error rate limit                            */
/* ------------------------------------------------------------------ */

#define ROTL(x, b) (uint32_t)(((x) << (b)) | ((x) >> (32 - (b))))

/* One round of the HalfSipHash permutation */
#define SIPROUND \
    do { \
        v0 += v1; v1 = ROTL(v1, 5); v1 ^= v0; v0 = ROTL(v0, 16); \
        v2 += v3; v3 = ROTL(v3, 8); v3 ^= v2; \
        v0 += v3; v3 = ROTL(v3, 7); v3 ^= v0; \
        v2 += v1; v1 = ROTL(v1, 13); v1 ^= v2; v2 = ROTL(v2, 16); \
    } while (0)

/* A keyed hash built like HalfSipHash-2-4 (two rounds per word, four to
 * finish). Its output cannot be predicted without the key. */
static uint32_t keyed_hash(const uint32_t key[2], uint32_t a, uint32_t b, uint32_t c) {
    uint32_t v0 = key[0];
    uint32_t v1 = key[1];
    uint32_t v2 = 0x6c796765u ^ key[0];
    uint32_t v3 = 0x74656462u ^ key[1];
    const uint32_t words[4] = {a, b, c, 12u << 24};     /* 12 bytes of input */

    for (int i = 0; i < 4; i++) {
        v3 ^= words[i];
        SIPROUND;
        SIPROUND;
        v0 ^= words[i];
    }
    v2 ^= 0xff;
    SIPROUND;
    SIPROUND;
    SIPROUND;
    SIPROUND;
    return v1 ^ v3;
}

uint32_t net_keyed_hash(const struct net *n, int old, uint32_t a, uint32_t b, uint32_t c) {
    return keyed_hash(old ? n->secret_old : n->secret, a, b, c);
}

void net_add_entropy(struct net *n, uint32_t value) {
    /* Hash the new value with the pool into a new pool, so that every
     * contribution so far affects every bit */
    uint32_t p0 = keyed_hash(n->pool, value, 0x243F6A88u, n->now_ms);
    uint32_t p1 = keyed_hash(n->pool, value, 0x85A308D3u, p0);
    n->pool[0] = p0;
    n->pool[1] = p1;
    n->pool_dirty = 1;
}

/* Replace the key by one that includes the entropy gathered since the
 * last time. While a TCP handshake may be waiting on a cookie, do so at
 * most every NET_REKEY_MS: only one earlier key is kept for checking. */
static void net_rekey(struct net *n) {
    if (!n->pool_dirty) {
        return;
    }
    int cookie_pending = n->tcp_cookie_out &&
                         n->now_ms - n->tcp_cookie_ms < NET_TCP_COOKIE_LIFE_MS;
    if (cookie_pending && n->now_ms - n->rekey_ms < NET_REKEY_MS) {
        return;
    }

    uint32_t k0 = keyed_hash(n->pool, n->secret[0], n->secret[1], 0x13198A2Eu);
    uint32_t k1 = keyed_hash(n->pool, n->secret[1], k0, 0x03707344u);
    n->secret_old[0] = n->secret[0];
    n->secret_old[1] = n->secret[1];
    n->secret[0] = k0;
    n->secret[1] = k1;
    n->rekey_ms = n->now_ms;
    n->pool_dirty = 0;
}

int net_error_allowed(struct net *n) {
    if (n->now_ms - n->error_window_ms >= 1000u) {
        n->error_window_ms = n->now_ms;
        n->error_count = 0;
    }
    if (n->error_count >= NET_ERROR_RATE) {
        n->stats.errors_suppressed++;
        return 0;
    }
    n->error_count++;
    return 1;
}

void net_set_ip4(struct net *n, ip4_t ip, ip4_t netmask, ip4_t gateway) {
    n->ip = ip;
    n->netmask = netmask;
    n->gateway = gateway;
}

void net_poll(struct net *n, uint32_t now_ms) {
    n->now_ms = now_ms;
    net_rekey(n);
    arp_poll(n);
    tcp_poll(n);
    dhcp_poll(n);
    dns_poll(n);
    http_poll(n);
#if NET_WITH_MQTT
    mqtt_poll(n);
#endif
}

/* ------------------------------------------------------------------ */
/* Checksum                                                            */
/* ------------------------------------------------------------------ */

uint32_t net_sum(const uint8_t *data, size_t len, uint32_t sum) {
    while (len >= 2) {
        sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
        /* Fold now and then so that the total cannot overflow */
        if (sum & 0x80000000u) {
            sum = (sum & 0xFFFFu) + (sum >> 16);
        }
    }
    if (len) {
        sum += (uint32_t)data[0] << 8;
    }
    return sum;
}

uint16_t net_sum_fold(uint32_t sum) {
    while (sum >> 16) {
        sum = (sum & 0xFFFFu) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

uint32_t net_sum_pseudo(ip4_t src, ip4_t dst, uint8_t proto, uint16_t len) {
    uint32_t sum = 0;
    sum += src >> 16;
    sum += src & 0xFFFFu;
    sum += dst >> 16;
    sum += dst & 0xFFFFu;
    sum += proto;
    sum += len;
    return sum;
}

/* ------------------------------------------------------------------ */
/* Ethernet                                                            */
/* ------------------------------------------------------------------ */

void eth_fill(struct net *n, uint8_t *buf, const mac_t *dst, uint16_t type) {
    memcpy(buf, dst->b, 6);
    memcpy(buf + 6, n->mac.b, 6);
    wr16(buf + 12, type);
}

int eth_send(struct net *n, uint8_t *buf, uint16_t len) {
    if (len > NET_FRAME_MAX) {
        n->stats.tx_errors++;
        return -1;
    }
    /* Short frames are padded with zeros to the Ethernet minimum */
    if (len < ETH_MIN_LEN) {
        memset(buf + len, 0, (size_t)(ETH_MIN_LEN - len));
        len = ETH_MIN_LEN;
    }
    if (n->tx(n->drv, buf, len) != 0) {
        n->stats.tx_errors++;
        return -1;
    }
    n->stats.tx_frames++;
    return 0;
}

void net_input(struct net *n, const uint8_t *frame, uint16_t len) {
    n->stats.rx_frames++;

    if (len < ETH_HDR_LEN) {
        n->stats.rx_dropped++;
        return;
    }

    /* Accept frames for our address and broadcasts. Multicast is not used. */
    if (memcmp(frame, n->mac.b, 6) != 0 && memcmp(frame, NET_MAC_BROADCAST.b, 6) != 0) {
        n->stats.rx_dropped++;
        return;
    }

    switch (rd16(frame + 12)) {
        case ETH_TYPE_ARP:
            arp_input(n, frame, len);
            break;
        case ETH_TYPE_IP4:
            ip4_input(n, frame, len);
            break;
        default:
            n->stats.rx_dropped++;
            break;
    }
}
