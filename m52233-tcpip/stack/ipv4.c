/*
 * IPv4 (RFC 791), without options, fragmentation or reassembly, and
 * ICMP echo and port-unreachable (RFC 792).
 */
#include <string.h>
#include "net.h"

/* Offsets inside the IPv4 header */
#define IP_VHL      0
#define IP_TOS      1
#define IP_LEN      2
#define IP_ID       4
#define IP_FRAG     6
#define IP_TTL      8
#define IP_PROTO    9
#define IP_CKSUM    10
#define IP_SRC      12
#define IP_DST      16

#define IP_FLAG_DF      0x4000
#define IP_FRAG_MASK    0x3FFF  /* "more fragments" flag and fragment offset */

#define ICMP_ECHO_REPLY     0
#define ICMP_UNREACHABLE    3
#define ICMP_ECHO_REQUEST   8
#define ICMP_CODE_PORT      3
#define ICMP_HDR_LEN        8

static int ip4_is_multicast(ip4_t a) {
    return (a & 0xF0000000u) == 0xE0000000u;
}

int ip4_is_broadcast(const struct net *n, ip4_t dst) {
    if (dst == IP4_BROADCAST) {
        return 1;
    }
    /* The directed broadcast address of our own subnet */
    if (n->ip != IP4_ANY && n->netmask != 0 && n->netmask != IP4_BROADCAST &&
        dst == (n->ip | ~n->netmask)) {
        return 1;
    }
    return 0;
}

void ip4_input(struct net *n, const uint8_t *frame, uint16_t len) {
    const uint8_t *h = frame + ETH_HDR_LEN;
    uint16_t avail = (uint16_t)(len - ETH_HDR_LEN);

    if (avail < IP4_HDR_LEN || (h[IP_VHL] >> 4) != 4) {
        n->stats.rx_dropped++;
        return;
    }

    uint16_t ihl = (uint16_t)((h[IP_VHL] & 0x0F) * 4);
    uint16_t total = rd16(h + IP_LEN);

    /* The frame may be longer than the packet (Ethernet padding), never shorter */
    if (ihl < IP4_HDR_LEN || ihl > avail || total < ihl || total > avail) {
        n->stats.rx_dropped++;
        return;
    }
    if (net_sum_fold(net_sum(h, ihl, 0)) != 0) {
        n->stats.rx_cksum_errors++;
        return;
    }
    /* Fragments are not reassembled */
    if (rd16(h + IP_FRAG) & IP_FRAG_MASK) {
        n->stats.rx_dropped++;
        return;
    }

    ip4_t src = rd32(h + IP_SRC);
    ip4_t dst = rd32(h + IP_DST);

    /* Before an address is configured, take anything the Ethernet layer
     * let through (that is how a DHCP reply arrives). Afterwards, only
     * our address and broadcasts. */
    if (n->ip != IP4_ANY && dst != n->ip && !ip4_is_broadcast(n, dst)) {
        n->stats.rx_dropped++;
        return;
    }
    /* A source that cannot be replied to, or our own address */
    if (src == IP4_BROADCAST || ip4_is_multicast(src) ||
        (n->ip != IP4_ANY && src == n->ip)) {
        n->stats.rx_dropped++;
        return;
    }

    n->stats.ip_rx++;

    const uint8_t *seg = h + ihl;
    uint16_t seg_len = (uint16_t)(total - ihl);

    switch (h[IP_PROTO]) {
        case IP_PROTO_ICMP:
            icmp_input(n, src, dst, seg, seg_len);
            break;
        case IP_PROTO_UDP:
            udp_input(n, src, dst, h, total, seg, seg_len);
            break;
        case IP_PROTO_TCP:
            tcp_input(n, src, dst, seg, seg_len);
            break;
        default:
            n->stats.rx_dropped++;
            break;
    }
}

int ip4_send(struct net *n, ip4_t dst, uint8_t proto, uint16_t payload_len) {
    return ip4_send_from(n, n->ip, dst, proto, payload_len);
}

int ip4_send_from(struct net *n, ip4_t src, ip4_t dst, uint8_t proto, uint16_t payload_len) {
    uint8_t *f = n->txbuf;
    uint8_t *h = f + ETH_HDR_LEN;

    if (payload_len > NET_IP_PAYLOAD_MAX) {
        return -1;
    }

    uint16_t total = (uint16_t)(IP4_HDR_LEN + payload_len);

    h[IP_VHL] = 0x45;
    h[IP_TOS] = 0;
    wr16(h + IP_LEN, total);
    wr16(h + IP_ID, n->ip_id++);
    wr16(h + IP_FRAG, IP_FLAG_DF);
    h[IP_TTL] = NET_IP_TTL;
    h[IP_PROTO] = proto;
    wr16(h + IP_CKSUM, 0);
    wr32(h + IP_SRC, src);
    wr32(h + IP_DST, dst);
    wr16(h + IP_CKSUM, net_sum_fold(net_sum(h, IP4_HDR_LEN, 0)));

    uint16_t frame_len = (uint16_t)(ETH_HDR_LEN + total);

    if (ip4_is_broadcast(n, dst)) {
        eth_fill(n, f, &NET_MAC_BROADCAST, ETH_TYPE_IP4);
        n->stats.ip_tx++;
        return eth_send(n, f, frame_len);
    }

    /* Without an address only broadcasts can be sent */
    if (n->ip == IP4_ANY || dst == IP4_ANY || ip4_is_multicast(dst)) {
        return -1;
    }

    /* Next hop: the destination itself if it is on our subnet, else the router */
    ip4_t hop;
    if (((dst ^ n->ip) & n->netmask) == 0) {
        hop = dst;
    } else if (n->gateway != IP4_ANY) {
        hop = n->gateway;
    } else {
        return -1;  /* no route */
    }

    n->stats.ip_tx++;

    const mac_t *mac = arp_lookup(n, hop);
    if (mac) {
        eth_fill(n, f, mac, ETH_TYPE_IP4);
        return eth_send(n, f, frame_len);
    }

    /* Hold this frame (replacing any older one) and ask for the address */
    if (n->pending_len != 0) {
        n->stats.arp_unresolved++;
    }
    memcpy(n->pending, f, frame_len);
    n->pending_len = frame_len;
    n->pending_hop = hop;
    arp_request(n, hop);
    return 0;
}

/* ------------------------------------------------------------------ */
/* ICMP                                                                */
/* ------------------------------------------------------------------ */

void icmp_input(struct net *n, ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len) {
    if (len < ICMP_HDR_LEN) {
        n->stats.rx_dropped++;
        return;
    }
    if (net_sum_fold(net_sum(seg, len, 0)) != 0) {
        n->stats.rx_cksum_errors++;
        return;
    }

    /* Answer echo requests sent to our own address, not to a broadcast */
    if (seg[0] != ICMP_ECHO_REQUEST || seg[1] != 0 || n->ip == IP4_ANY || dst != n->ip) {
        return;
    }
    if (len > NET_IP_PAYLOAD_MAX) {
        n->stats.rx_dropped++;
        return;
    }

    uint8_t *out = ip4_payload(n);
    memcpy(out, seg, len);
    out[0] = ICMP_ECHO_REPLY;
    wr16(out + 2, 0);
    wr16(out + 2, net_sum_fold(net_sum(out, len, 0)));

    n->stats.icmp_echo_rx++;
    ip4_send(n, src, IP_PROTO_ICMP, len);
}

void icmp_port_unreachable(struct net *n, const uint8_t *ip_hdr, uint16_t ip_len) {
    uint16_t ihl = (uint16_t)((ip_hdr[IP_VHL] & 0x0F) * 4);
    ip4_t src = rd32(ip_hdr + IP_SRC);

    if (src == IP4_ANY || n->ip == IP4_ANY || !net_error_allowed(n)) {
        return;
    }

    /* The offending header and the first 8 bytes of its payload are quoted */
    uint16_t quote = (uint16_t)(ihl + 8);
    if (quote > ip_len) {
        quote = ip_len;
    }

    uint8_t *out = ip4_payload(n);
    out[0] = ICMP_UNREACHABLE;
    out[1] = ICMP_CODE_PORT;
    wr16(out + 2, 0);
    wr32(out + 4, 0);
    memcpy(out + ICMP_HDR_LEN, ip_hdr, quote);
    wr16(out + 2, net_sum_fold(net_sum(out, (size_t)(ICMP_HDR_LEN + quote), 0)));

    ip4_send(n, src, IP_PROTO_ICMP, (uint16_t)(ICMP_HDR_LEN + quote));
}
