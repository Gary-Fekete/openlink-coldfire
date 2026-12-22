/*
 * ARP for IPv4 over Ethernet (RFC 826).
 */
#include <string.h>
#include "net.h"

#define ARP_LEN         28      /* ARP packet for Ethernet + IPv4 */
#define ARP_OP_REQUEST  1
#define ARP_OP_REPLY    2

/* Offsets inside the ARP packet */
#define ARP_HTYPE   0
#define ARP_PTYPE   2
#define ARP_HLEN    4
#define ARP_PLEN    5
#define ARP_OPER    6
#define ARP_SHA     8
#define ARP_SPA     14
#define ARP_THA     18
#define ARP_TPA     24

/* 1 if time a is at or after time b, for a clock that wraps around */
static int time_reached(uint32_t a, uint32_t b) {
    return (int32_t)(a - b) >= 0;
}

static struct arp_entry *arp_find(struct net *n, ip4_t ip) {
    for (int i = 0; i < NET_ARP_ENTRIES; i++) {
        if (n->arp[i].state != ARP_FREE && n->arp[i].ip == ip) {
            return &n->arp[i];
        }
    }
    return NULL;
}

/* A free entry, or failing that the one that expires soonest */
static struct arp_entry *arp_alloc(struct net *n) {
    struct arp_entry *victim = &n->arp[0];

    for (int i = 0; i < NET_ARP_ENTRIES; i++) {
        struct arp_entry *e = &n->arp[i];
        if (e->state == ARP_FREE) {
            return e;
        }
        if ((int32_t)(e->expires_ms - victim->expires_ms) < 0) {
            victim = e;
        }
    }
    return victim;
}

/* The frame that was waiting for hop can go out now */
static void arp_flush_pending(struct net *n, ip4_t hop, const mac_t *mac) {
    if (n->pending_len == 0 || n->pending_hop != hop) {
        return;
    }
    eth_fill(n, n->pending, mac, ETH_TYPE_IP4);
    eth_send(n, n->pending, n->pending_len);
    n->pending_len = 0;
}

static void arp_store(struct net *n, struct arp_entry *e, ip4_t ip, const uint8_t *mac) {
    e->ip = ip;
    memcpy(e->mac.b, mac, 6);
    e->state = ARP_RESOLVED;
    e->expires_ms = n->now_ms + NET_ARP_TTL_MS;
    arp_flush_pending(n, ip, &e->mac);
}

static void arp_send(struct net *n, uint16_t oper, const mac_t *eth_dst,
                     const uint8_t *tha, ip4_t tpa) {
    uint8_t *f = n->txbuf;
    uint8_t *a = f + ETH_HDR_LEN;

    eth_fill(n, f, eth_dst, ETH_TYPE_ARP);
    wr16(a + ARP_HTYPE, 1);             /* Ethernet */
    wr16(a + ARP_PTYPE, ETH_TYPE_IP4);
    a[ARP_HLEN] = 6;
    a[ARP_PLEN] = 4;
    wr16(a + ARP_OPER, oper);
    memcpy(a + ARP_SHA, n->mac.b, 6);
    wr32(a + ARP_SPA, n->ip);
    memcpy(a + ARP_THA, tha, 6);
    wr32(a + ARP_TPA, tpa);

    eth_send(n, f, ETH_HDR_LEN + ARP_LEN);
}

void arp_input(struct net *n, const uint8_t *frame, uint16_t len) {
    const uint8_t *a = frame + ETH_HDR_LEN;

    if (len < ETH_HDR_LEN + ARP_LEN ||
        rd16(a + ARP_HTYPE) != 1 || rd16(a + ARP_PTYPE) != ETH_TYPE_IP4 ||
        a[ARP_HLEN] != 6 || a[ARP_PLEN] != 4) {
        n->stats.rx_dropped++;
        return;
    }

    uint16_t oper = rd16(a + ARP_OPER);
    const uint8_t *sha = a + ARP_SHA;
    ip4_t spa = rd32(a + ARP_SPA);
    ip4_t tpa = rd32(a + ARP_TPA);

    if (oper != ARP_OP_REQUEST && oper != ARP_OP_REPLY) {
        n->stats.rx_dropped++;
        return;
    }
    if (oper == ARP_OP_REQUEST) {
        n->stats.arp_requests_rx++;
    } else {
        n->stats.arp_replies_rx++;
    }

    /* A sender hardware address with the group bit set is never valid,
     * and our own frames coming back are of no interest */
    if ((sha[0] & 0x01) || memcmp(sha, n->mac.b, 6) == 0) {
        return;
    }

    /* RFC 826: refresh an entry we already have for the sender; create
     * one only if the packet is addressed to us. A sender address of
     * 0.0.0.0 (an address probe) is never stored. */
    int for_us = (n->ip != IP4_ANY && tpa == n->ip);

    if (spa != IP4_ANY) {
        struct arp_entry *e = arp_find(n, spa);
        if (e) {
            arp_store(n, e, spa, sha);
        } else if (for_us) {
            arp_store(n, arp_alloc(n), spa, sha);
        }
    }

    if (for_us && oper == ARP_OP_REQUEST) {
        mac_t requester;
        memcpy(requester.b, sha, 6);
        arp_send(n, ARP_OP_REPLY, &requester, sha, spa);
        n->stats.arp_replies_tx++;
    }
}

const mac_t *arp_lookup(struct net *n, ip4_t hop) {
    struct arp_entry *e = arp_find(n, hop);

    if (e && e->state == ARP_RESOLVED) {
        return &e->mac;
    }
    return NULL;
}

void arp_request(struct net *n, ip4_t hop) {
    static const uint8_t zero_mac[6] = {0, 0, 0, 0, 0, 0};
    struct arp_entry *e = arp_find(n, hop);

    if (e && e->state == ARP_PENDING) {
        return;  /* a request is already out; arp_poll() times it out */
    }
    if (!e) {
        e = arp_alloc(n);
    }
    e->ip = hop;
    e->state = ARP_PENDING;
    e->expires_ms = n->now_ms + NET_ARP_PENDING_MS;

    arp_send(n, ARP_OP_REQUEST, &NET_MAC_BROADCAST, zero_mac, hop);
    n->stats.arp_requests_tx++;
}

void net_announce(struct net *n) {
    static const uint8_t zero_mac[6] = {0, 0, 0, 0, 0, 0};

    if (n->ip == IP4_ANY) {
        return;
    }
    /* A request for our own address: nobody answers, everybody notes it */
    arp_send(n, ARP_OP_REQUEST, &NET_MAC_BROADCAST, zero_mac, n->ip);
    n->stats.arp_requests_tx++;
}

void arp_poll(struct net *n) {
    for (int i = 0; i < NET_ARP_ENTRIES; i++) {
        struct arp_entry *e = &n->arp[i];

        if (e->state == ARP_FREE || !time_reached(n->now_ms, e->expires_ms)) {
            continue;
        }
        /* An unanswered request takes the frame that waited for it along */
        if (e->state == ARP_PENDING && n->pending_len != 0 && n->pending_hop == e->ip) {
            n->pending_len = 0;
            n->stats.arp_unresolved++;
        }
        e->state = ARP_FREE;
    }
}
