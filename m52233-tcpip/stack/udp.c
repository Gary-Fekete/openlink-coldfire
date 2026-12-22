/*
 * UDP (RFC 768).
 */
#include <string.h>
#include "net.h"

/* Offsets inside the UDP header */
#define UDP_SPORT   0
#define UDP_DPORT   2
#define UDP_LEN     4
#define UDP_CKSUM   6

struct udp_sock *udp_bind(struct net *n, uint16_t port, udp_recv_fn recv, void *user) {
    struct udp_sock *slot = NULL;

    if (port == 0) {
        return NULL;
    }
    for (int i = 0; i < NET_UDP_SOCKETS; i++) {
        if (n->udp[i].port == port) {
            return NULL;  /* already bound */
        }
        if (n->udp[i].port == 0 && !slot) {
            slot = &n->udp[i];
        }
    }
    if (slot) {
        slot->port = port;
        slot->recv = recv;
        slot->user = user;
    }
    return slot;
}

void udp_close(struct udp_sock *s) {
    if (s) {
        s->port = 0;
        s->recv = NULL;
        s->user = NULL;
    }
}

void udp_input(struct net *n, ip4_t src, ip4_t dst, const uint8_t *ip_hdr,
               uint16_t ip_len, const uint8_t *seg, uint16_t len) {
    if (len < UDP_HDR_LEN) {
        n->stats.rx_dropped++;
        return;
    }

    uint16_t ulen = rd16(seg + UDP_LEN);
    if (ulen < UDP_HDR_LEN || ulen > len) {
        n->stats.rx_dropped++;
        return;
    }

    /* A checksum of zero means the sender did not compute one */
    if (rd16(seg + UDP_CKSUM) != 0) {
        uint32_t sum = net_sum_pseudo(src, dst, IP_PROTO_UDP, ulen);
        if (net_sum_fold(net_sum(seg, ulen, sum)) != 0) {
            n->stats.rx_cksum_errors++;
            return;
        }
    }

    uint16_t dport = rd16(seg + UDP_DPORT);
    if (dport != 0) {
        for (int i = 0; i < NET_UDP_SOCKETS; i++) {
            struct udp_sock *s = &n->udp[i];
            if (s->port == dport) {
                n->stats.udp_rx++;
                if (s->recv) {
                    s->recv(n, s, src, rd16(seg + UDP_SPORT), seg + UDP_HDR_LEN,
                            (uint16_t)(ulen - UDP_HDR_LEN));
                }
                return;
            }
        }
    }

    /* Nobody listens there. Say so, unless the datagram was a broadcast. */
    n->stats.udp_no_port++;
    if (n->ip != IP4_ANY && dst == n->ip) {
        icmp_port_unreachable(n, ip_hdr, ip_len);
    }
}

int udp_send(struct net *n, struct udp_sock *s, ip4_t dst, uint16_t dport,
             const uint8_t *data, uint16_t len) {
    return udp_send_from(n, s, n->ip, dst, dport, data, len);
}

int udp_send_from(struct net *n, struct udp_sock *s, ip4_t src, ip4_t dst, uint16_t dport,
                  const uint8_t *data, uint16_t len) {
    if (!s || s->port == 0 || len > NET_UDP_PAYLOAD_MAX) {
        return -1;
    }

    uint8_t *seg = ip4_payload(n);
    uint16_t ulen = (uint16_t)(UDP_HDR_LEN + len);

    wr16(seg + UDP_SPORT, s->port);
    wr16(seg + UDP_DPORT, dport);
    wr16(seg + UDP_LEN, ulen);
    wr16(seg + UDP_CKSUM, 0);
    if (len) {
        memmove(seg + UDP_HDR_LEN, data, len);
    }

    uint32_t sum = net_sum_pseudo(src, dst, IP_PROTO_UDP, ulen);
    uint16_t cksum = net_sum_fold(net_sum(seg, ulen, sum));
    if (cksum == 0) {
        cksum = 0xFFFF;  /* zero is reserved for "no checksum" */
    }
    wr16(seg + UDP_CKSUM, cksum);

    if (ip4_send_from(n, src, dst, IP_PROTO_UDP, ulen) != 0) {
        return -1;
    }
    n->stats.udp_tx++;
    return 0;
}
