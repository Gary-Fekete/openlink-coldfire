/*
 * TCP (RFC 793 as amended by RFC 1122, 5961 and 6298).
 *
 * What is implemented: the full connection state machine for active and
 * passive opens (the latter with SYN cookies, so that connection requests
 * cost no memory), graceful close from either side and resets; cumulative
 * acknowledgement; retransmission with a measured, exponentially backed
 * off timeout; fast retransmit on three duplicate acknowledgements;
 * zero-window probing; the MSS option.
 *
 * What is left out, to fit a small microcontroller: out-of-order segments
 * are not kept (they are acknowledged at the expected sequence number and
 * the peer retransmits), and there is no congestion window, selective
 * acknowledgement, window scaling, timestamps, urgent data or delayed
 * acknowledgement. With a send buffer of about one segment the missing
 * congestion window makes no difference.
 */
#include <string.h>
#include "net.h"

/* Connection states */
enum {
    TCP_CLOSED = 0,
    TCP_SYN_SENT,
    TCP_SYN_RCVD,
    TCP_ESTABLISHED,
    TCP_FIN_WAIT_1,     /* we closed; our FIN is not yet acknowledged */
    TCP_FIN_WAIT_2,     /* our FIN is acknowledged; waiting for the peer's */
    TCP_CLOSE_WAIT,     /* the peer closed; we have not */
    TCP_CLOSING,        /* both closed at once; our FIN is not yet acknowledged */
    TCP_LAST_ACK,       /* the peer closed, then we did; waiting for the last ACK */
    TCP_TIME_WAIT       /* closed; lingering to answer a retransmitted FIN */
};

/* tcp_sock.flags */
#define TF_ACK_NOW      0x01    /* an acknowledgement is owed */
#define TF_FIN_QUEUED   0x02    /* the application closed: FIN follows the data */
#define TF_FIN_SENT     0x04    /* FIN is in flight (counted in snd_nxt) */
#define TF_TIMER        0x08    /* timer_ms is armed */
#define TF_RTT          0x10    /* a round-trip measurement is running */
#define TF_PROBE        0x20    /* send one byte into a closed window */
#define TF_RX_SHUT      0x40    /* the application closed: discard received data */
#define TF_APP          0x80    /* the application has been told about this socket */

/* Header layout */
#define TCP_HDR_LEN     20
#define TCP_SPORT       0
#define TCP_DPORT       2
#define TCP_SEQ         4
#define TCP_ACK         8
#define TCP_OFF         12
#define TCP_FLAGS       13
#define TCP_WIN         14
#define TCP_CKSUM       16

#define TH_FIN  0x01
#define TH_SYN  0x02
#define TH_RST  0x04
#define TH_PSH  0x08
#define TH_ACK  0x10

#define TCP_MSS_DEFAULT 536     /* when the peer sends no MSS option */
#define TCP_MSS_MAX     (NET_IP_PAYLOAD_MAX - TCP_HDR_LEN)

/* Sequence number comparison, valid across wrap-around */
#define SEQ_LT(a, b)    ((int32_t)((uint32_t)(a) - (uint32_t)(b)) < 0)
#define SEQ_LEQ(a, b)   ((int32_t)((uint32_t)(a) - (uint32_t)(b)) <= 0)
#define SEQ_GT(a, b)    ((int32_t)((uint32_t)(a) - (uint32_t)(b)) > 0)
#define SEQ_GEQ(a, b)   ((int32_t)((uint32_t)(a) - (uint32_t)(b)) >= 0)

static void tcp_output(struct net *n, struct tcp_sock *s);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static uint16_t rx_window(const struct tcp_sock *s) {
    return (uint16_t)(NET_TCP_RXBUF - s->rx_len);
}

/* The largest segment we are willing to receive */
static uint16_t our_mss(void) {
    return (uint16_t)(NET_TCP_RXBUF < TCP_MSS_MAX ? NET_TCP_RXBUF : TCP_MSS_MAX);
}

static void timer_arm(struct net *n, struct tcp_sock *s, uint32_t ms) {
    s->timer_ms = n->now_ms + ms;
    s->flags |= TF_TIMER;
}

static void timer_stop(struct tcp_sock *s) {
    s->flags &= (uint8_t)~TF_TIMER;
}

/*
 * Initial sequence number, RFC 6528: a clock, plus a keyed hash of the
 * connection's addresses and ports. Someone who cannot see the traffic
 * cannot predict it without the secret key, so cannot forge segments
 * into a connection or complete a handshake with a spoofed address.
 */
static uint32_t new_isn(struct net *n, ip4_t rip, uint16_t rport, uint16_t lport) {
    n->tcp_isn += 64021u;
    uint32_t clock = n->tcp_isn + (n->now_ms << 8);
    return clock + net_keyed_hash(n, 0, rip, n->ip, ((uint32_t)rport << 16) | lport);
}

static void notify(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    if (s->event) {
        s->event(n, s, ev);
    }
}

/* Release the socket. The application is told, unless it asked for this
 * itself or never heard of the connection (an unfinished handshake). */
static void tcp_free(struct net *n, struct tcp_sock *s, int tell) {
    tcp_event_fn event = s->event;
    int known = (s->flags & TF_APP) != 0;

    s->state = TCP_CLOSED;
    s->flags = 0;
    s->tx_len = 0;
    s->rx_len = 0;
    if (tell && known && event) {
        event(n, s, TCP_EV_CLOSED);
    }
}

/* ------------------------------------------------------------------ */
/* Sending segments                                                    */
/* ------------------------------------------------------------------ */

static void tcp_emit(struct net *n, ip4_t dst, uint16_t sport, uint16_t dport,
                     uint32_t seq, uint32_t ack, uint8_t flags, uint16_t window,
                     uint16_t mss_option, const uint8_t *data, uint16_t len) {
    uint8_t *seg = ip4_payload(n);
    uint16_t hdr = (uint16_t)(mss_option ? TCP_HDR_LEN + 4 : TCP_HDR_LEN);

    wr16(seg + TCP_SPORT, sport);
    wr16(seg + TCP_DPORT, dport);
    wr32(seg + TCP_SEQ, seq);
    wr32(seg + TCP_ACK, ack);
    seg[TCP_OFF] = (uint8_t)((hdr / 4) << 4);
    seg[TCP_FLAGS] = flags;
    wr16(seg + TCP_WIN, window);
    wr16(seg + TCP_CKSUM, 0);
    wr16(seg + 18, 0);  /* urgent pointer */
    if (mss_option) {
        seg[20] = 2;    /* option: maximum segment size */
        seg[21] = 4;
        wr16(seg + 22, mss_option);
    }
    if (len) {
        memcpy(seg + hdr, data, len);
    }

    uint16_t total = (uint16_t)(hdr + len);
    uint32_t sum = net_sum_pseudo(n->ip, dst, IP_PROTO_TCP, total);
    wr16(seg + TCP_CKSUM, net_sum_fold(net_sum(seg, total, sum)));

    n->stats.tcp_tx++;
    ip4_send(n, dst, IP_PROTO_TCP, total);
}

/* One segment of a connection; always carries the current acknowledgement */
static void tcp_send_seg(struct net *n, struct tcp_sock *s, uint32_t seq, uint8_t flags,
                         const uint8_t *data, uint16_t len) {
    uint16_t window = rx_window(s);
    uint8_t all = flags;

    /* Everything but the very first SYN acknowledges what we have received */
    if (s->state != TCP_SYN_SENT) {
        all |= TH_ACK;
    }
    s->rcv_adv = window;
    s->flags &= (uint8_t)~TF_ACK_NOW;
    tcp_emit(n, s->rip, s->lport, s->rport, seq, s->rcv_nxt, all, window,
             (flags & TH_SYN) ? our_mss() : 0, data, len);
}

/*
 * Reset an existing connection from our side. The peer obeys a reset only
 * at exactly the sequence number it expects next (RFC 5961). That is
 * snd_max if it has taken everything we sent, and snd_una if it has taken
 * none of what is in flight, as with a byte sent to probe a closed window;
 * so a reset is sent at both. Anything in between is inside the peer's
 * window: it then asks, and the answer to that is a reset it accepts.
 */
static void tcp_send_reset(struct net *n, struct tcp_sock *s) {
    n->stats.tcp_resets_tx++;
    tcp_emit(n, s->rip, s->lport, s->rport, s->snd_max, s->rcv_nxt, TH_RST | TH_ACK, 0, 0, NULL, 0);
    if (s->snd_una != s->snd_max) {
        tcp_emit(n, s->rip, s->lport, s->rport, s->snd_una, s->rcv_nxt, TH_RST | TH_ACK, 0, 0, NULL, 0);
    }
}

/* Answer a segment that belongs to no connection */
static void tcp_reset_reply(struct net *n, ip4_t src, const uint8_t *seg, uint16_t seg_len_seq) {
    uint8_t flags = seg[TCP_FLAGS];

    if (flags & TH_RST) {
        return;  /* never answer a reset with a reset */
    }
    if (!net_error_allowed(n)) {
        return;
    }
    n->stats.tcp_resets_tx++;
    if (flags & TH_ACK) {
        tcp_emit(n, src, rd16(seg + TCP_DPORT), rd16(seg + TCP_SPORT),
                 rd32(seg + TCP_ACK), 0, TH_RST, 0, 0, NULL, 0);
    } else {
        tcp_emit(n, src, rd16(seg + TCP_DPORT), rd16(seg + TCP_SPORT),
                 0, rd32(seg + TCP_SEQ) + seg_len_seq, TH_RST | TH_ACK, 0, 0, NULL, 0);
    }
}

/*
 * Send whatever the window allows, the FIN when its turn comes, or a bare
 * acknowledgement if one is owed.
 */
static void tcp_output(struct net *n, struct tcp_sock *s) {
    int sent_any = 0;

    if (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT ||
        s->state == TCP_FIN_WAIT_1 || s->state == TCP_CLOSING ||
        s->state == TCP_LAST_ACK) {
        for (;;) {
            uint32_t outstanding = s->snd_nxt - s->snd_una;
            uint16_t fin_out = (s->flags & TF_FIN_SENT) ? 1 : 0;
            uint16_t data_out = (uint16_t)(outstanding - fin_out);
            uint16_t unsent = (uint16_t)(s->tx_len - data_out);
            uint32_t usable = s->snd_wnd > outstanding ? s->snd_wnd - outstanding : 0;

            if (usable == 0 && (s->flags & TF_PROBE) && outstanding == 0 && unsent) {
                usable = 1;  /* window probe */
            }

            uint16_t seglen = unsent;
            if (seglen > s->mss) seglen = s->mss;
            if (seglen > usable) seglen = (uint16_t)usable;

            /* The FIN goes with, or right after, the last byte of data */
            int fin = (s->flags & TF_FIN_QUEUED) && !fin_out && seglen == unsent;

            if (seglen == 0 && !fin) {
                break;
            }

            uint8_t flags = 0;
            if (seglen && seglen == unsent) flags |= TH_PSH;
            if (fin) flags |= TH_FIN;

            /* Time the round trip of new data only (Karn's rule) */
            if (!(s->flags & TF_RTT) && SEQ_GEQ(s->snd_nxt, s->snd_max)) {
                s->flags |= TF_RTT;
                s->rtt_seq = s->snd_nxt + seglen + (fin ? 1u : 0u);
                s->rtt_start_ms = n->now_ms;
            }

            tcp_send_seg(n, s, s->snd_nxt, flags, s->txbuf + data_out, seglen);

            s->snd_nxt += seglen + (fin ? 1u : 0u);
            if (fin) {
                s->flags |= TF_FIN_SENT;
            }
            if (SEQ_GT(s->snd_nxt, s->snd_max)) {
                s->snd_max = s->snd_nxt;
            }
            if (!(s->flags & TF_TIMER)) {
                timer_arm(n, s, s->rto_ms);
            }
            s->flags &= (uint8_t)~TF_PROBE;
            sent_any = 1;
        }

        /* Data is waiting behind a closed window: probe it now and then */
        if (!(s->flags & TF_TIMER) && s->snd_nxt == s->snd_una && s->tx_len > 0) {
            timer_arm(n, s, s->rto_ms);
        }
    }

    /* A bare acknowledgement carries the highest sequence number sent,
     * not snd_nxt: after a timeout snd_nxt points back at old data, which
     * the peer would see as outside its window and answer in turn. */
    if (!sent_any && (s->flags & TF_ACK_NOW)) {
        tcp_send_seg(n, s, s->snd_max, 0, NULL, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Round-trip time and the retransmission timer                        */
/* ------------------------------------------------------------------ */

static void rtt_sample(struct tcp_sock *s, uint32_t r) {
    if (s->srtt_ms8 == 0) {
        s->srtt_ms8 = r << 3;
        s->rttvar_ms4 = r << 1;
    } else {
        uint32_t srtt = s->srtt_ms8 >> 3;
        uint32_t delta = srtt > r ? srtt - r : r - srtt;
        s->rttvar_ms4 = s->rttvar_ms4 - (s->rttvar_ms4 >> 2) + delta;
        s->srtt_ms8 = s->srtt_ms8 - (s->srtt_ms8 >> 3) + r;
    }

    uint32_t rto = (s->srtt_ms8 >> 3) + s->rttvar_ms4;
    if (rto < NET_TCP_RTO_MIN_MS) rto = NET_TCP_RTO_MIN_MS;
    if (rto > NET_TCP_RTO_MAX_MS) rto = NET_TCP_RTO_MAX_MS;
    s->rto_ms = rto;
}

static void tcp_timeout(struct net *n, struct tcp_sock *s) {
    timer_stop(s);

    if (s->state == TCP_TIME_WAIT) {
        tcp_free(n, s, 1);
        return;
    }

    if (s->state == TCP_SYN_SENT || s->state == TCP_SYN_RCVD) {
        uint8_t limit = s->state == TCP_SYN_SENT ? NET_TCP_SYN_RETRIES : NET_TCP_SYNACK_RETRIES;
        if (++s->retries > limit) {
            tcp_free(n, s, 1);
            return;
        }
        s->rto_ms = s->rto_ms * 2 > NET_TCP_RTO_MAX_MS ? NET_TCP_RTO_MAX_MS : s->rto_ms * 2;
        n->stats.tcp_retransmits++;
        tcp_send_seg(n, s, s->snd_una, TH_SYN, NULL, 0);
        timer_arm(n, s, s->rto_ms);
        return;
    }

    if (s->snd_nxt == s->snd_una) {
        /* Nothing in flight: the timer was waiting on a closed window */
        if (s->tx_len > 0) {
            s->flags |= TF_PROBE;
            tcp_output(n, s);
        }
        return;
    }

    if (++s->retries > NET_TCP_MAX_RETRIES) {
        tcp_send_reset(n, s);
        tcp_free(n, s, 1);
        return;
    }

    /* Go back to the oldest unacknowledged byte and send again */
    s->rto_ms = s->rto_ms * 2 > NET_TCP_RTO_MAX_MS ? NET_TCP_RTO_MAX_MS : s->rto_ms * 2;
    s->snd_nxt = s->snd_una;
    s->flags &= (uint8_t)~(TF_FIN_SENT | TF_RTT);
    s->dupacks = 0;
    n->stats.tcp_retransmits++;
    tcp_output(n, s);
}

void tcp_poll(struct net *n) {
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        struct tcp_sock *s = &n->tcp[i];
        if (s->state == TCP_CLOSED) {
            continue;
        }
        if ((s->flags & TF_TIMER) && (int32_t)(n->now_ms - s->timer_ms) >= 0) {
            tcp_timeout(n, s);
            if (s->state == TCP_CLOSED) {
                continue;
            }
        }
#if NET_TCP_IDLE_TIMEOUT_MS > 0
        /* A peer that connected and went silent does not keep the socket */
        if (s->state >= TCP_ESTABLISHED && s->state != TCP_TIME_WAIT &&
            n->now_ms - s->heard_ms >= NET_TCP_IDLE_TIMEOUT_MS) {
            n->stats.tcp_idle_closed++;
            tcp_send_reset(n, s);
            tcp_free(n, s, 1);
        }
#endif
    }
}

/* ------------------------------------------------------------------ */
/* Receiving                                                           */
/* ------------------------------------------------------------------ */

static struct tcp_sock *tcp_find(struct net *n, ip4_t rip, uint16_t rport, uint16_t lport) {
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        struct tcp_sock *s = &n->tcp[i];
        if (s->state != TCP_CLOSED && s->lport == lport && s->rport == rport && s->rip == rip) {
            return s;
        }
    }
    return NULL;
}

static struct tcp_sock *tcp_alloc(struct net *n) {
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        if (n->tcp[i].state == TCP_CLOSED) {
            struct tcp_sock *s = &n->tcp[i];
            /* Clear everything but the two buffers */
            memset(s, 0, offsetof(struct tcp_sock, txbuf));
            s->rto_ms = NET_TCP_RTO_INITIAL_MS;
            s->mss = TCP_MSS_DEFAULT;
            s->reack_ms = n->now_ms - NET_TCP_REACK_MS;  /* the first one is answered */
            s->heard_ms = n->now_ms;
            return s;
        }
    }
    /* None is free. A socket that is only lingering after a finished
     * connection can be taken: the worst that happens is that a repeated
     * FIN of the old connection is answered with a reset. */
    for (int i = 0; i < NET_TCP_SOCKETS; i++) {
        if (n->tcp[i].state == TCP_TIME_WAIT) {
            tcp_free(n, &n->tcp[i], 1);
            return tcp_alloc(n);
        }
    }
    return NULL;
}

/* The MSS option of a SYN, or the default if there is none */
static uint16_t parse_mss(const uint8_t *seg, uint16_t hdr) {
    uint16_t mss = TCP_MSS_DEFAULT;
    uint16_t i = TCP_HDR_LEN;

    while (i < hdr) {
        uint8_t kind = seg[i];
        if (kind == 0) {
            break;              /* end of options */
        }
        if (kind == 1) {
            i++;                /* no-operation */
            continue;
        }
        if (i + 1 >= hdr) {
            break;
        }
        uint8_t olen = seg[i + 1];
        if (olen < 2 || i + olen > hdr) {
            break;              /* malformed */
        }
        if (kind == 2 && olen == 4) {
            mss = rd16(seg + i + 2);
        }
        i = (uint16_t)(i + olen);
    }

    if (mss > TCP_MSS_MAX) mss = TCP_MSS_MAX;
    if (mss < 64) mss = 64;     /* refuse absurdly small segments */
    return mss;
}

/*
 * Incoming connections use SYN cookies: a connection request is answered
 * without keeping anything. The sequence number of the answer is a keyed
 * hash of the request, so when the peer's acknowledgement comes back it
 * proves that the peer really received the answer, and only then is a
 * socket taken. A flood of requests from forged addresses therefore costs
 * no sockets at all, and any number of real clients can be in the middle
 * of their handshake at once.
 *
 * The three low bits of the cookie carry the peer's segment size, which
 * would otherwise be forgotten along with the request.
 */
static const uint16_t cookie_mss[8] = {64, 216, 536, 800, 1024, 1220, 1360, 1460};
#define COOKIE_SLOT_SHIFT   NET_TCP_COOKIE_SLOT_SHIFT    /* good for 16 to 33 seconds */

static uint32_t syn_cookie(const struct net *n, int old_key, ip4_t src, uint16_t sport,
                           uint16_t dport, uint32_t peer_isn, uint32_t slot,
                           uint32_t mss_index) {
    /* The segment-size bits are hashed too, so they cannot be altered */
    uint32_t h = net_keyed_hash(n, old_key, src ^ (mss_index << 29),
                                ((uint32_t)sport << 16) | dport,
                                peer_isn ^ (slot * 0x9E3779B1u));
    return (h & ~(uint32_t)7) | mss_index;
}

/* A SYN for a port somebody listens on: answer it, remember nothing */
static void tcp_answer_syn(struct net *n, ip4_t src, const uint8_t *seg, uint16_t hdr) {
    uint16_t mss = parse_mss(seg, hdr);
    uint32_t index = 0;

    for (uint32_t i = 0; i < 8; i++) {
        if (cookie_mss[i] <= mss) {
            index = i;
        }
    }

    uint32_t peer_isn = rd32(seg + TCP_SEQ);
    uint32_t cookie = syn_cookie(n, 0, src, rd16(seg + TCP_SPORT), rd16(seg + TCP_DPORT),
                                 peer_isn, n->now_ms >> COOKIE_SLOT_SHIFT, index);

    n->stats.tcp_cookies_sent++;
    n->tcp_cookie_ms = n->now_ms;
    n->tcp_cookie_out = 1;
    tcp_emit(n, src, rd16(seg + TCP_DPORT), rd16(seg + TCP_SPORT), cookie, peer_isn + 1,
             TH_SYN | TH_ACK, NET_TCP_RXBUF, our_mss(), NULL, 0);
}

/*
 * An acknowledgement for a listening port, with no connection behind it:
 * if it carries a valid cookie, the handshake is complete and the
 * connection is created now. Returns the new socket, or NULL.
 */
static struct tcp_sock *tcp_accept_cookie(struct net *n, const struct tcp_listener *l,
                                          ip4_t src, const uint8_t *seg, int *valid) {
    uint32_t cookie = rd32(seg + TCP_ACK) - 1;
    uint32_t peer_isn = rd32(seg + TCP_SEQ) - 1;
    uint16_t sport = rd16(seg + TCP_SPORT);
    uint32_t slot = n->now_ms >> COOKIE_SLOT_SHIFT;

    /* Issued in this period or the one before, under the current key or
     * the one before */
    *valid = 0;
    for (int old_key = 0; old_key < 2 && !*valid; old_key++) {
        *valid = cookie == syn_cookie(n, old_key, src, sport, l->port, peer_isn, slot, cookie & 7) ||
                 cookie == syn_cookie(n, old_key, src, sport, l->port, peer_isn, slot - 1, cookie & 7);
    }
    if (!*valid) {
        n->stats.tcp_cookies_bad++;
        return NULL;
    }

    struct tcp_sock *s = tcp_alloc(n);
    if (!s) {
        return NULL;    /* every socket is busy: stay silent, the peer will repeat itself */
    }
    s->lport = l->port;
    s->rport = sport;
    s->rip = src;
    s->event = l->event;
    s->user = l->user;
    s->rcv_nxt = peer_isn + 1;
    s->snd_una = cookie + 1;
    s->snd_nxt = s->snd_una;
    s->snd_max = s->snd_una;
    s->mss = cookie_mss[cookie & 7];
    s->state = TCP_ESTABLISHED;
    s->snd_wnd = rd16(seg + TCP_WIN);
    s->snd_wl1 = rd32(seg + TCP_SEQ);
    s->snd_wl2 = rd32(seg + TCP_ACK);
    s->flags |= TF_APP;
    return s;
}

/* The connection has just become established */
static void tcp_established(struct tcp_sock *s, const uint8_t *seg) {
    s->state = TCP_ESTABLISHED;
    s->snd_wnd = rd16(seg + TCP_WIN);
    s->snd_wl1 = rd32(seg + TCP_SEQ);
    s->snd_wl2 = rd32(seg + TCP_ACK);
    s->retries = 0;
    s->rto_ms = NET_TCP_RTO_INITIAL_MS;
    timer_stop(s);
}

/* Handle the acknowledgement field. Returns 0 if the segment is to be dropped. */
static int tcp_ack(struct net *n, struct tcp_sock *s, const uint8_t *seg, uint16_t len,
                   int *freed_space) {
    uint32_t ack = rd32(seg + TCP_ACK);
    uint32_t seq = rd32(seg + TCP_SEQ);
    uint16_t wnd = rd16(seg + TCP_WIN);

    /* RFC 5961: an acknowledgement must lie between what could still be
     * outstanding and what has been sent. Anything else is answered and
     * ignored, which makes blind injection of data much harder. */
    if (SEQ_GT(ack, s->snd_max) || SEQ_LT(ack, s->snd_una - 65535u)) {
        s->flags |= TF_ACK_NOW;
        tcp_output(n, s);
        return 0;
    }

    if (SEQ_GT(ack, s->snd_una)) {
        uint32_t acked = ack - s->snd_una;
        uint16_t data_acked = acked > s->tx_len ? s->tx_len : (uint16_t)acked;

        /* More acknowledged than there is data: the extra one is our FIN */
        if (acked > data_acked && (s->flags & TF_FIN_QUEUED)) {
            s->flags &= (uint8_t)~(TF_FIN_QUEUED | TF_FIN_SENT);
            if (s->state == TCP_FIN_WAIT_1) {
                s->state = TCP_FIN_WAIT_2;
            } else if (s->state == TCP_CLOSING) {
                s->state = TCP_TIME_WAIT;
            } else if (s->state == TCP_LAST_ACK) {
                tcp_free(n, s, 1);
                return 0;
            }
        }

        if (data_acked) {
            memmove(s->txbuf, s->txbuf + data_acked, (size_t)(s->tx_len - data_acked));
            s->tx_len = (uint16_t)(s->tx_len - data_acked);
            *freed_space = 1;
        }
        s->snd_una = ack;
        if (SEQ_LT(s->snd_nxt, s->snd_una)) {
            s->snd_nxt = s->snd_una;  /* a late ACK after we went back */
        }

        if ((s->flags & TF_RTT) && SEQ_GEQ(ack, s->rtt_seq)) {
            s->flags &= (uint8_t)~TF_RTT;
            rtt_sample(s, n->now_ms - s->rtt_start_ms);
        } else if (s->retries) {
            /* Progress after a timeout: leave the backed-off value behind */
            uint32_t rto = (s->srtt_ms8 >> 3) + s->rttvar_ms4;
            if (s->srtt_ms8 == 0) rto = NET_TCP_RTO_INITIAL_MS;
            if (rto < NET_TCP_RTO_MIN_MS) rto = NET_TCP_RTO_MIN_MS;
            s->rto_ms = rto;
        }
        s->retries = 0;
        s->dupacks = 0;

        if (s->snd_nxt != s->snd_una) {
            timer_arm(n, s, s->rto_ms);     /* more in flight: restart */
        } else if (s->state == TCP_TIME_WAIT) {
            timer_arm(n, s, NET_TCP_TIME_WAIT_MS);
        } else {
            timer_stop(s);
        }
    } else if (ack == s->snd_una && len == 0 && s->snd_nxt != s->snd_una &&
               wnd == s->snd_wnd) {
        /* A duplicate: after three, resend the missing segment at once */
        if (++s->dupacks == 3) {
            s->snd_nxt = s->snd_una;
            s->flags &= (uint8_t)~(TF_FIN_SENT | TF_RTT);
            n->stats.tcp_retransmits++;
        }
    }

    /* Take the window from the newest segment */
    if (SEQ_LT(s->snd_wl1, seq) || (s->snd_wl1 == seq && SEQ_LEQ(s->snd_wl2, ack))) {
        s->snd_wnd = wnd;
        s->snd_wl1 = seq;
        s->snd_wl2 = ack;
    }
    return 1;
}

void tcp_input(struct net *n, ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len) {
    if (len < TCP_HDR_LEN || n->ip == IP4_ANY || dst != n->ip) {
        n->stats.rx_dropped++;
        return;
    }

    uint16_t hdr = (uint16_t)((seg[TCP_OFF] >> 4) * 4);
    if (hdr < TCP_HDR_LEN || hdr > len) {
        n->stats.rx_dropped++;
        return;
    }
    if (net_sum_fold(net_sum(seg, len, net_sum_pseudo(src, dst, IP_PROTO_TCP, len))) != 0) {
        n->stats.rx_cksum_errors++;
        return;
    }
    n->stats.tcp_rx++;

    uint8_t flags = seg[TCP_FLAGS];
    uint32_t seq = rd32(seg + TCP_SEQ);
    uint32_t ack = rd32(seg + TCP_ACK);
    const uint8_t *data = seg + hdr;
    uint16_t dlen = (uint16_t)(len - hdr);
    /* Sequence space the segment occupies: SYN and FIN count as one each */
    uint16_t seq_len = (uint16_t)(dlen + ((flags & TH_SYN) ? 1 : 0) + ((flags & TH_FIN) ? 1 : 0));

    struct tcp_sock *s = tcp_find(n, src, rd16(seg + TCP_SPORT), rd16(seg + TCP_DPORT));

    /* ---- No connection ---- */
    if (!s) {
        const struct tcp_listener *l = NULL;
        for (int i = 0; i < NET_TCP_LISTENERS; i++) {
            if (n->tcp_listen[i].port != 0 && n->tcp_listen[i].port == rd16(seg + TCP_DPORT)) {
                l = &n->tcp_listen[i];
            }
        }
        if (l && (flags & (TH_SYN | TH_ACK | TH_RST)) == TH_SYN) {
            tcp_answer_syn(n, src, seg, hdr);
            return;
        }
        if (l && (flags & (TH_SYN | TH_ACK | TH_RST)) == TH_ACK) {
            int valid = 0;
            s = tcp_accept_cookie(n, l, src, seg, &valid);
            if (!s) {
                /* Not a valid completion. While a handshake may be in
                 * progress, say nothing: this can be a later segment of a
                 * client whose first one was lost or overtaken, and that
                 * client will send the first one again. A reset is sent
                 * only when no request has been answered for longer than
                 * a cookie lives, so nothing can be pending: then the
                 * segment belongs to a connection we no longer know (for
                 * example from before a restart). */
                if (!valid && (!n->tcp_cookie_out ||
                               n->now_ms - n->tcp_cookie_ms >= NET_TCP_COOKIE_LIFE_MS)) {
                    tcp_reset_reply(n, src, seg, seq_len);
                }
                return;
            }
            /* Connected. Tell the application, then handle whatever this
             * segment carries besides the acknowledgement. */
            notify(n, s, TCP_EV_CONNECTED);
            if (s->state == TCP_CLOSED) {
                return;
            }
        } else {
            tcp_reset_reply(n, src, seg, seq_len);
            return;
        }
    }

    /* ---- Our SYN is out, nothing received yet ---- */
    if (s->state == TCP_SYN_SENT) {
        if (flags & TH_ACK) {
            if (ack != s->snd_nxt) {
                tcp_reset_reply(n, src, seg, seq_len);
                return;
            }
            if (flags & TH_RST) {
                tcp_free(n, s, 1);  /* connection refused */
                return;
            }
        } else if (flags & TH_RST) {
            return;
        }
        if (!(flags & TH_SYN)) {
            return;
        }
        s->rcv_nxt = seq + 1;
        s->mss = parse_mss(seg, hdr);
        if (flags & TH_ACK) {
            s->snd_una = ack;
            tcp_established(s, seg);
            s->flags |= TF_ACK_NOW;
            notify(n, s, TCP_EV_CONNECTED);
            if (s->state != TCP_CLOSED) {
                tcp_output(n, s);
            }
        } else {
            /* Both ends opened at once */
            s->state = TCP_SYN_RCVD;
            tcp_send_seg(n, s, s->snd_una, TH_SYN, NULL, 0);
            timer_arm(n, s, s->rto_ms);
        }
        return;
    }

    /* ---- Is the segment inside the receive window? (RFC 793) ---- */
    uint32_t wnd = rx_window(s);
    int acceptable;
    if (seq_len == 0) {
        /* An empty segment may sit exactly at the right edge of the window:
         * that is where a peer's acknowledgements come from when it has
         * filled our window and is waiting for a lost segment to get
         * through. Refusing them would leave its acknowledgements unread. */
        acceptable = SEQ_GEQ(seq, s->rcv_nxt) && SEQ_LEQ(seq, s->rcv_nxt + wnd);
    } else if (wnd == 0) {
        acceptable = 0;
    } else {
        acceptable = (SEQ_GEQ(seq, s->rcv_nxt) && SEQ_LT(seq, s->rcv_nxt + wnd)) ||
                     (SEQ_GEQ(seq + seq_len - 1, s->rcv_nxt) &&
                      SEQ_LT(seq + seq_len - 1, s->rcv_nxt + wnd));
    }

    if (!acceptable) {
        if (flags & TH_RST) {
            return;
        }
        /* A retransmitted SYN while we wait for the final ACK: repeat ours */
        if (s->state == TCP_SYN_RCVD && (flags & TH_SYN) && seq + 1 == s->rcv_nxt) {
            tcp_send_seg(n, s, s->snd_una, TH_SYN, NULL, 0);
            return;
        }
        /* Old or out-of-window data, or a retransmitted FIN */
        if (s->state == TCP_TIME_WAIT) {
            timer_arm(n, s, NET_TCP_TIME_WAIT_MS);
        }

        /* RFC 793: "If the RCV.WND is zero, no segments will be acceptable,
         * but special allowance should be made to accept valid ACKs". A
         * peer probing our closed window sends data just past its edge;
         * if the acknowledgements riding on those probes were ignored, our
         * own send buffer would never drain, the application could never
         * empty the receive buffer, and the window would stay closed for
         * ever. So take the acknowledgement of a segment that starts no
         * further than one byte beyond the window. */
        if ((flags & (TH_ACK | TH_SYN)) == TH_ACK && s->state >= TCP_ESTABLISHED &&
            SEQ_GEQ(seq, s->rcv_nxt) && SEQ_LEQ(seq, s->rcv_nxt + wnd + 1)) {
            int freed = 0;
            if (!tcp_ack(n, s, seg, dlen, &freed)) {
                return;
            }
            if (freed) {
                notify(n, s, TCP_EV_SENT);
                if (s->state == TCP_CLOSED) {
                    return;
                }
            }
        }

        /* Say where we are. An empty segment is answered only now and
         * then: if both ends did so every time, each answer would
         * provoke another. */
        if (seq_len != 0 || n->now_ms - s->reack_ms >= NET_TCP_REACK_MS) {
            if (seq_len == 0) {
                s->reack_ms = n->now_ms;
            }
            s->flags |= TF_ACK_NOW;
        }
        tcp_output(n, s);
        return;
    }

    /* ---- Reset (RFC 5961: only at exactly the expected sequence number) ---- */
    if (flags & TH_RST) {
        if (seq == s->rcv_nxt) {
            tcp_free(n, s, 1);
        } else {
            s->flags |= TF_ACK_NOW;
            tcp_output(n, s);
        }
        return;
    }

    /* ---- A SYN on a synchronised connection is answered, not obeyed ---- */
    if (flags & TH_SYN) {
        s->flags |= TF_ACK_NOW;
        tcp_output(n, s);
        return;
    }

    if (!(flags & TH_ACK)) {
        return;
    }

    /* An in-window segment from the peer: it is alive */
    s->heard_ms = n->now_ms;

    /* ---- Acknowledgement ---- */
    int freed_space = 0;
    int connected = 0;

    if (s->state == TCP_SYN_RCVD) {
        if (ack != s->snd_nxt) {
            tcp_reset_reply(n, src, seg, seq_len);
            return;
        }
        s->snd_una = ack;
        tcp_established(s, seg);
        s->flags |= TF_APP;
        connected = 1;
    } else if (!tcp_ack(n, s, seg, dlen, &freed_space)) {
        return;
    }

    if (connected) {
        notify(n, s, TCP_EV_CONNECTED);
        if (s->state == TCP_CLOSED) {
            return;
        }
    }

    /* ---- Data ---- */
    int got_data = 0;
    int peer_fin = 0;

    if (dlen > 0 || (flags & TH_FIN)) {
        /* Skip what we already have */
        if (SEQ_LT(seq, s->rcv_nxt)) {
            uint32_t overlap = s->rcv_nxt - seq;
            if (overlap >= dlen) {
                /* All of the data is old; a FIN may still be new */
                data += dlen;
                seq += dlen;
                dlen = 0;
            } else {
                data += overlap;
                seq += overlap;
                dlen = (uint16_t)(dlen - overlap);
            }
        }

        if (seq != s->rcv_nxt) {
            /* A gap: out-of-order segments are not kept */
            s->flags |= TF_ACK_NOW;
        } else {
            int receiving = (s->state == TCP_ESTABLISHED || s->state == TCP_FIN_WAIT_1 ||
                             s->state == TCP_FIN_WAIT_2);
            uint16_t take = 0;

            if (dlen > 0 && receiving) {
                if (s->flags & TF_RX_SHUT) {
                    take = dlen;    /* the application closed: discard */
                } else {
                    take = dlen > rx_window(s) ? rx_window(s) : dlen;
                    memcpy(s->rxbuf + s->rx_len, data, take);
                    s->rx_len = (uint16_t)(s->rx_len + take);
                    got_data = take > 0;
                }
                s->rcv_nxt += take;
                s->flags |= TF_ACK_NOW;
            }

            /* The FIN counts only once all data before it has been taken */
            if ((flags & TH_FIN) && take == dlen) {
                switch (s->state) {
                    case TCP_ESTABLISHED:
                        s->state = TCP_CLOSE_WAIT;
                        peer_fin = 1;
                        break;
                    case TCP_FIN_WAIT_1:
                        s->state = TCP_CLOSING;     /* our FIN is still unacknowledged */
                        peer_fin = 1;
                        break;
                    case TCP_FIN_WAIT_2:
                        s->state = TCP_TIME_WAIT;
                        timer_arm(n, s, NET_TCP_TIME_WAIT_MS);
                        peer_fin = 1;
                        break;
                    case TCP_TIME_WAIT:
                        timer_arm(n, s, NET_TCP_TIME_WAIT_MS);
                        break;
                    default:
                        break;      /* a FIN we have already counted */
                }
                if (peer_fin) {
                    s->rcv_nxt++;
                }
                s->flags |= TF_ACK_NOW;
            }
        }
    }

    /* ---- Tell the application, then send what is due ---- */
    if (freed_space) {
        notify(n, s, TCP_EV_SENT);
        if (s->state == TCP_CLOSED) return;
    }
    if (got_data) {
        notify(n, s, TCP_EV_DATA);
        if (s->state == TCP_CLOSED) return;
    }
    if (peer_fin) {
        notify(n, s, TCP_EV_PEER_CLOSED);
        if (s->state == TCP_CLOSED) return;
    }
    tcp_output(n, s);

    /* Both sides have closed. The socket lingers for a while to answer a
     * repeated FIN, but that is no business of the application: for it the
     * connection is over now, and the socket no longer its own. */
    if (s->state == TCP_TIME_WAIT && (s->flags & TF_APP)) {
        s->flags &= (uint8_t)~TF_APP;
        notify(n, s, TCP_EV_CLOSED);
    }
}

/* ------------------------------------------------------------------ */
/* Application interface                                               */
/* ------------------------------------------------------------------ */

int tcp_listen(struct net *n, uint16_t port, tcp_event_fn event, void *user) {
    struct tcp_listener *slot = NULL;

    if (port == 0) {
        return -1;
    }
    for (int i = 0; i < NET_TCP_LISTENERS; i++) {
        if (n->tcp_listen[i].port == port) {
            return -1;
        }
        if (n->tcp_listen[i].port == 0 && !slot) {
            slot = &n->tcp_listen[i];
        }
    }
    if (!slot) {
        return -1;
    }
    slot->port = port;
    slot->event = event;
    slot->user = user;
    return 0;
}

void tcp_unlisten(struct net *n, uint16_t port) {
    for (int i = 0; i < NET_TCP_LISTENERS; i++) {
        if (n->tcp_listen[i].port == port) {
            n->tcp_listen[i].port = 0;
        }
    }
}

struct tcp_sock *tcp_connect(struct net *n, ip4_t dst, uint16_t dport,
                             tcp_event_fn event, void *user) {
    if (n->ip == IP4_ANY || dst == IP4_ANY || dport == 0) {
        return NULL;
    }

    struct tcp_sock *s = tcp_alloc(n);
    if (!s) {
        return NULL;
    }

    /* A local port no existing connection to that peer is using */
    for (int tries = 0; tries < 64; tries++) {
        uint16_t port = n->tcp_port;
        n->tcp_port = (uint16_t)(n->tcp_port == 65535u ? 49152u : n->tcp_port + 1u);
        if (!tcp_find(n, dst, dport, port)) {
            s->lport = port;
            break;
        }
    }
    if (s->lport == 0) {
        return NULL;
    }

    s->rport = dport;
    s->rip = dst;
    s->event = event;
    s->user = user;
    s->snd_una = new_isn(n, dst, dport, s->lport);
    s->snd_nxt = s->snd_una + 1;
    s->snd_max = s->snd_nxt;
    s->state = TCP_SYN_SENT;
    s->flags |= TF_APP;             /* the caller holds this socket */

    tcp_send_seg(n, s, s->snd_una, TH_SYN, NULL, 0);
    timer_arm(n, s, s->rto_ms);
    return s;
}

uint16_t tcp_queue(struct net *n, struct tcp_sock *s, const uint8_t *data, uint16_t len) {
    (void)n;
    if (!s || (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) ||
        (s->flags & TF_FIN_QUEUED)) {
        return 0;
    }

    uint16_t space = (uint16_t)(NET_TCP_TXBUF - s->tx_len);
    if (len > space) {
        len = space;
    }
    if (len) {
        memcpy(s->txbuf + s->tx_len, data, len);
        s->tx_len = (uint16_t)(s->tx_len + len);
    }
    return len;
}

uint16_t tcp_send(struct net *n, struct tcp_sock *s, const uint8_t *data, uint16_t len) {
    len = tcp_queue(n, s, data, len);
    if (len) {
        tcp_output(n, s);
    }
    return len;
}

void tcp_flush(struct net *n, struct tcp_sock *s) {
    if (s && (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT) && s->tx_len) {
        tcp_output(n, s);
    }
}

uint16_t tcp_recv(struct net *n, struct tcp_sock *s, uint8_t *buf, uint16_t max) {
    if (!s || s->state == TCP_CLOSED || s->rx_len == 0) {
        return 0;
    }

    uint16_t take = s->rx_len < max ? s->rx_len : max;
    memcpy(buf, s->rxbuf, take);
    memmove(s->rxbuf, s->rxbuf + take, (size_t)(s->rx_len - take));
    s->rx_len = (uint16_t)(s->rx_len - take);

    /* Tell the peer when the window has opened by a worthwhile amount */
    uint16_t window = rx_window(s);
    uint16_t step = (uint16_t)(our_mss() < NET_TCP_RXBUF / 2 ? our_mss() : NET_TCP_RXBUF / 2);
    if (window >= s->rcv_adv && (uint16_t)(window - s->rcv_adv) >= step &&
        (s->state == TCP_ESTABLISHED || s->state == TCP_FIN_WAIT_1 ||
         s->state == TCP_FIN_WAIT_2)) {
        s->flags |= TF_ACK_NOW;
        tcp_output(n, s);
    }
    return take;
}

uint16_t tcp_rx_available(const struct tcp_sock *s) {
    return (s && s->state != TCP_CLOSED) ? s->rx_len : 0;
}

uint16_t tcp_tx_space(const struct tcp_sock *s) {
    if (!s || (s->state != TCP_ESTABLISHED && s->state != TCP_CLOSE_WAIT) ||
        (s->flags & TF_FIN_QUEUED)) {
        return 0;
    }
    return (uint16_t)(NET_TCP_TXBUF - s->tx_len);
}

int tcp_is_open(const struct tcp_sock *s) {
    return s && (s->state == TCP_ESTABLISHED || s->state == TCP_CLOSE_WAIT) &&
           !(s->flags & TF_FIN_QUEUED);
}

void tcp_close(struct net *n, struct tcp_sock *s) {
    if (!s) {
        return;
    }
    switch (s->state) {
        case TCP_SYN_SENT:
            tcp_free(n, s, 0);
            return;
        case TCP_SYN_RCVD:
        case TCP_ESTABLISHED:
            s->state = TCP_FIN_WAIT_1;
            break;
        case TCP_CLOSE_WAIT:
            s->state = TCP_LAST_ACK;
            break;
        default:
            return;  /* closed already, or closing */
    }
    s->flags |= TF_FIN_QUEUED | TF_RX_SHUT;
    s->rx_len = 0;
    tcp_output(n, s);
}

void tcp_abort(struct net *n, struct tcp_sock *s) {
    if (!s || s->state == TCP_CLOSED) {
        return;
    }
    if (s->state != TCP_SYN_SENT && s->state != TCP_TIME_WAIT) {
        tcp_send_reset(n, s);
    }
    tcp_free(n, s, 0);
}
