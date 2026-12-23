/*
 * DHCP client (RFC 2131, options from RFC 2132).
 *
 * Obtains an address, subnet mask, router and name server, and renews the
 * lease at the times the server gives. Not implemented: the INIT-REBOOT
 * short cut (it always starts with DISCOVER), DHCPDECLINE after an address
 * conflict, DHCPRELEASE, DHCPINFORM, and the option-overload extension.
 */
#include <string.h>
#include "net.h"

#define DHCP_SERVER_PORT    67
#define DHCP_CLIENT_PORT    68

/* Offsets in the BOOTP message */
#define BOOTP_OP        0
#define BOOTP_HTYPE     1
#define BOOTP_HLEN      2
#define BOOTP_XID       4
#define BOOTP_SECS      8
#define BOOTP_FLAGS     10
#define BOOTP_CIADDR    12
#define BOOTP_YIADDR    16
#define BOOTP_CHADDR    28
#define BOOTP_COOKIE    236
#define BOOTP_OPTIONS   240
#define BOOTP_MIN_LEN   300     /* shorter messages are padded to this */

#define BOOTP_REQUEST   1
#define BOOTP_REPLY     2
#define BOOTP_FLAG_BROADCAST    0x8000
#define DHCP_COOKIE     0x63825363u

/* Message types (option 53) */
#define DHCPDISCOVER    1
#define DHCPOFFER       2
#define DHCPREQUEST     3
#define DHCPACK         5
#define DHCPNAK         6

/* Options */
#define OPT_PAD             0
#define OPT_SUBNET_MASK     1
#define OPT_ROUTER          3
#define OPT_DNS             6
#define OPT_HOSTNAME        12
#define OPT_REQUESTED_IP    50
#define OPT_LEASE_TIME      51
#define OPT_MSG_TYPE        53
#define OPT_SERVER_ID       54
#define OPT_PARAM_LIST      55
#define OPT_MAX_SIZE        57
#define OPT_T1              58
#define OPT_T2              59
#define OPT_CLIENT_ID       61
#define OPT_END             255

#define LEASE_INFINITE      0xFFFFFFFFu

/* Retransmission: 4 s, doubling to 64 s, with up to 1 s of jitter */
#define RETRY_FIRST_MS      4000u
#define RETRY_MAX_SHIFT     4
#define REQUEST_TRIES       4
/* While renewing, ask again after half the time left, but not more often
 * than once a minute (RFC 2131 section 4.4.5) */
#define RENEW_MIN_S         60u

/* What a server's reply contained */
struct dhcp_reply {
    uint8_t type;
    ip4_t yiaddr, mask, router, dns, server;
    uint32_t lease, t1, t2;
    uint8_t has_lease, has_t1, has_t2;
};

static uint32_t retry_interval(struct net *n, uint8_t retries) {
    uint32_t shift = retries > RETRY_MAX_SHIFT ? RETRY_MAX_SHIFT : retries;
    uint32_t jitter = net_keyed_hash(n, 0, n->now_ms, retries, n->dhcp.xid) % 1000u;
    return (RETRY_FIRST_MS << shift) + jitter;
}

/* An address a host can actually have */
static int addr_usable(ip4_t a) {
    uint32_t top = a >> 24;
    return a != IP4_ANY && a != IP4_BROADCAST && top != 0 && top != 127 && top < 224;
}

/* 1 if mask is a run of ones followed by a run of zeros */
static int mask_valid(ip4_t mask) {
    uint32_t inv = ~mask;
    return mask != 0 && (inv & (inv + 1)) == 0;
}

/* ------------------------------------------------------------------ */
/* Sending                                                             */
/* ------------------------------------------------------------------ */

static uint8_t *put_opt(uint8_t *p, uint8_t code, uint8_t len, const uint8_t *value) {
    *p++ = code;
    *p++ = len;
    memcpy(p, value, len);
    return p + len;
}

static uint8_t *put_opt32(uint8_t *p, uint8_t code, uint32_t value) {
    uint8_t v[4];
    wr32(v, value);
    return put_opt(p, code, 4, v);
}

static void dhcp_send(struct net *n, uint8_t type) {
    struct dhcp_client *d = &n->dhcp;
    /* Build the message in place, where udp_send() wants its payload */
    uint8_t *m = ip4_payload(n) + UDP_HDR_LEN;
    int have_address = (d->state == DHCP_RENEWING || d->state == DHCP_REBINDING);

    memset(m, 0, BOOTP_MIN_LEN);
    m[BOOTP_OP] = BOOTP_REQUEST;
    m[BOOTP_HTYPE] = 1;             /* Ethernet */
    m[BOOTP_HLEN] = 6;
    wr32(m + BOOTP_XID, d->xid);
    wr16(m + BOOTP_SECS, (uint16_t)((n->now_ms - d->start_ms) / 1000u));
    if (have_address) {
        wr32(m + BOOTP_CIADDR, n->ip);
    } else if (n->ip != IP4_ANY) {
        /* A fallback address is in use, so a reply sent straight to the
         * address on offer would not be taken in: ask for a broadcast */
        wr16(m + BOOTP_FLAGS, BOOTP_FLAG_BROADCAST);
    }
    memcpy(m + BOOTP_CHADDR, n->mac.b, 6);
    wr32(m + BOOTP_COOKIE, DHCP_COOKIE);

    uint8_t *p = m + BOOTP_OPTIONS;
    p = put_opt(p, OPT_MSG_TYPE, 1, &type);

    uint8_t client_id[7] = {1, 0, 0, 0, 0, 0, 0};   /* hardware type, then the MAC address */
    memcpy(client_id + 1, n->mac.b, 6);
    p = put_opt(p, OPT_CLIENT_ID, sizeof(client_id), client_id);

    /* The address and server go in the options only while choosing an offer */
    if (type == DHCPREQUEST && d->state == DHCP_REQUESTING) {
        p = put_opt32(p, OPT_REQUESTED_IP, d->offered);
        p = put_opt32(p, OPT_SERVER_ID, d->server);
    }

#ifdef NET_DHCP_HOSTNAME
    {
        static const char name[] = NET_DHCP_HOSTNAME;
        if (sizeof(name) > 1 && sizeof(name) - 1 <= 63) {
            p = put_opt(p, OPT_HOSTNAME, (uint8_t)(sizeof(name) - 1), (const uint8_t *)name);
        }
    }
#endif

    static const uint8_t wanted[] = {OPT_SUBNET_MASK, OPT_ROUTER, OPT_DNS, OPT_LEASE_TIME,
                                     OPT_T1, OPT_T2};
    p = put_opt(p, OPT_PARAM_LIST, sizeof(wanted), wanted);

    uint8_t max_size[2];
    wr16(max_size, (uint16_t)(NET_IP_PAYLOAD_MAX + IP4_HDR_LEN));
    p = put_opt(p, OPT_MAX_SIZE, 2, max_size);

    *p++ = OPT_END;

    uint16_t len = (uint16_t)(p - m);
    if (len < BOOTP_MIN_LEN) {
        len = BOOTP_MIN_LEN;    /* the rest is already zero */
    }

    /* Only a renewal goes straight to the server; everything else is a
     * broadcast. Until there is a lease the source address is 0.0.0.0. */
    ip4_t dst = d->state == DHCP_RENEWING ? d->server : IP4_BROADCAST;
    udp_send_from(n, d->sock, have_address ? n->ip : IP4_ANY, dst, DHCP_SERVER_PORT, m, len);
}

/* Begin (again) from the start: no address, look for a server */
static void dhcp_restart(struct net *n) {
    struct dhcp_client *d = &n->dhcp;

    d->xid = net_keyed_hash(n, 0, n->now_ms, d->xid, 0x44484350u);
    d->state = DHCP_SELECTING;
    d->retries = 0;
    d->start_ms = n->now_ms;
    d->server = IP4_ANY;
    d->offered = IP4_ANY;
    dhcp_send(n, DHCPDISCOVER);
    d->retry_ms = n->now_ms + retry_interval(n, 0);
}

/* The lease is gone: give the address up and start over */
static void dhcp_unbind(struct net *n) {
    struct dhcp_client *d = &n->dhcp;

    net_set_ip4(n, IP4_ANY, IP4_ANY, IP4_ANY);
    d->dns = IP4_ANY;
    d->have_lease = 0;
    dns_flush(n);           /* remembered answers belong to the network we had */
    /* Look for a server first: the application may set a fallback address
     * in the callback, and that must not go into the DISCOVER */
    dhcp_restart(n);
    if (d->event) {
        d->event(n, 0);
    }
}

/* ------------------------------------------------------------------ */
/* Receiving                                                           */
/* ------------------------------------------------------------------ */

/* Returns 0 if the message is not a well-formed reply to our request */
static int dhcp_parse(const struct net *n, const uint8_t *m, uint16_t len, struct dhcp_reply *r) {
    memset(r, 0, sizeof(*r));

    if (len < BOOTP_OPTIONS + 4 ||          /* room for a message-type option and the end */
        m[BOOTP_OP] != BOOTP_REPLY || m[BOOTP_HTYPE] != 1 || m[BOOTP_HLEN] != 6 ||
        rd32(m + BOOTP_XID) != n->dhcp.xid ||
        memcmp(m + BOOTP_CHADDR, n->mac.b, 6) != 0 ||
        rd32(m + BOOTP_COOKIE) != DHCP_COOKIE) {
        return 0;
    }
    r->yiaddr = rd32(m + BOOTP_YIADDR);

    uint16_t i = BOOTP_OPTIONS;
    while (i < len) {
        uint8_t code = m[i];
        if (code == OPT_PAD) {
            i++;
            continue;
        }
        if (code == OPT_END) {
            break;
        }
        if (i + 1 >= len) {
            return 0;               /* option without a length */
        }
        uint8_t olen = m[i + 1];
        if (i + 2 + olen > len) {
            return 0;               /* option runs past the end of the message */
        }
        const uint8_t *v = m + i + 2;

        switch (code) {
            case OPT_MSG_TYPE:
                if (olen == 1) r->type = v[0];
                break;
            case OPT_SUBNET_MASK:
                if (olen == 4) r->mask = rd32(v);
                break;
            case OPT_ROUTER:
                if (olen >= 4) r->router = rd32(v);     /* the first one listed */
                break;
            case OPT_DNS:
                if (olen >= 4) r->dns = rd32(v);
                break;
            case OPT_SERVER_ID:
                if (olen == 4) r->server = rd32(v);
                break;
            case OPT_LEASE_TIME:
                if (olen == 4) { r->lease = rd32(v); r->has_lease = 1; }
                break;
            case OPT_T1:
                if (olen == 4) { r->t1 = rd32(v); r->has_t1 = 1; }
                break;
            case OPT_T2:
                if (olen == 4) { r->t2 = rd32(v); r->has_t2 = 1; }
                break;
            default:
                break;
        }
        i = (uint16_t)(i + 2 + olen);
    }
    return r->type != 0;
}

/* An acknowledged lease: put it to use */
static void dhcp_bind(struct net *n, const struct dhcp_reply *r) {
    struct dhcp_client *d = &n->dhcp;
    int renewal = (d->state == DHCP_RENEWING || d->state == DHCP_REBINDING) && r->yiaddr == n->ip;

    ip4_t mask = mask_valid(r->mask) ? r->mask : IP4(255, 255, 255, 0);
    /* A router that is not on our own subnet could not be reached anyway */
    ip4_t router = (addr_usable(r->router) && ((r->router ^ r->yiaddr) & mask) == 0)
                       ? r->router : IP4_ANY;

    d->lease_s = r->lease;
    if (d->lease_s == LEASE_INFINITE) {
        d->t1_s = d->t2_s = LEASE_INFINITE;
    } else {
        /* The server's renewal times if they make sense, else the usual
         * half and seven eighths of the lease */
        d->t1_s = r->has_t1 ? r->t1 : d->lease_s / 2;
        d->t2_s = r->has_t2 ? r->t2 : d->lease_s - d->lease_s / 8;
        if (!(d->t1_s < d->t2_s && d->t2_s < d->lease_s)) {
            d->t1_s = d->lease_s / 2;
            d->t2_s = d->lease_s - d->lease_s / 8;
        }
    }
    if (r->server != IP4_ANY) {
        d->server = r->server;
    }
    d->dns = addr_usable(r->dns) ? r->dns : IP4_ANY;
    d->elapsed_s = 0;
    d->second_ms = n->now_ms;
    d->retries = 0;
    d->state = DHCP_BOUND;
    d->have_lease = 1;

    if (renewal) {
        d->renewals++;
        n->netmask = mask;
        n->gateway = router;
        return;
    }

    net_set_ip4(n, r->yiaddr, mask, router);
    dns_flush(n);           /* a new network may answer differently */
    net_announce(n);
    if (d->event) {
        d->event(n, 1);
    }
}

static void dhcp_recv(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                      const uint8_t *m, uint16_t len) {
    struct dhcp_client *d = &n->dhcp;
    struct dhcp_reply r;
    (void)s;
    (void)src;

    if (d->state == DHCP_OFF || d->state == DHCP_BOUND || sport != DHCP_SERVER_PORT ||
        !dhcp_parse(n, m, len, &r)) {
        return;
    }

    switch (d->state) {
        case DHCP_SELECTING:
            /* Take the first sensible offer */
            if (r.type == DHCPOFFER && addr_usable(r.yiaddr) && addr_usable(r.server)) {
                d->offered = r.yiaddr;
                d->server = r.server;
                d->state = DHCP_REQUESTING;
                d->retries = 0;
                dhcp_send(n, DHCPREQUEST);
                d->retry_ms = n->now_ms + retry_interval(n, 0);
            }
            break;

        case DHCP_REQUESTING:
            /* Only the server we chose may confirm or refuse, and only the
             * address it offered */
            if (r.server != IP4_ANY && r.server != d->server) {
                break;
            }
            if (r.type == DHCPACK && r.yiaddr == d->offered && r.has_lease && r.lease != 0) {
                dhcp_bind(n, &r);
            } else if (r.type == DHCPNAK) {
                dhcp_restart(n);
            }
            break;

        case DHCP_RENEWING:
        case DHCP_REBINDING:
            if (r.type == DHCPACK && r.yiaddr == n->ip && r.has_lease && r.lease != 0) {
                dhcp_bind(n, &r);
            } else if (r.type == DHCPNAK) {
                dhcp_unbind(n);
            }
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Timers                                                              */
/* ------------------------------------------------------------------ */

/* When to ask again while renewing: after half the time left until limit_s */
static void renew_schedule(struct net *n, uint32_t limit_s) {
    struct dhcp_client *d = &n->dhcp;
    uint32_t left = limit_s > d->elapsed_s ? limit_s - d->elapsed_s : 0;
    uint32_t wait_s = left / 2;

    if (wait_s < RENEW_MIN_S) {
        wait_s = RENEW_MIN_S;
    }
    if (wait_s > 3600u) {
        wait_s = 3600u;     /* also keeps the millisecond arithmetic in range */
    }
    d->retry_ms = n->now_ms + wait_s * 1000u;
}

void dhcp_poll(struct net *n) {
    struct dhcp_client *d = &n->dhcp;
    int due = (int32_t)(n->now_ms - d->retry_ms) >= 0;

    if (d->state == DHCP_OFF) {
        return;
    }

    /* Count whole seconds of lease time */
    uint32_t whole = (n->now_ms - d->second_ms) / 1000u;
    d->elapsed_s += whole;
    d->second_ms += whole * 1000u;

    switch (d->state) {
        case DHCP_SELECTING:
            if (due) {
                if (d->retries < 255) d->retries++;
                dhcp_send(n, DHCPDISCOVER);
                d->retry_ms = n->now_ms + retry_interval(n, d->retries);
            }
            break;

        case DHCP_REQUESTING:
            if (due) {
                if (++d->retries >= REQUEST_TRIES) {
                    dhcp_restart(n);        /* the server went quiet: look again */
                } else {
                    dhcp_send(n, DHCPREQUEST);
                    d->retry_ms = n->now_ms + retry_interval(n, d->retries);
                }
            }
            break;

        case DHCP_BOUND:
            if (d->lease_s != LEASE_INFINITE && d->elapsed_s >= d->t1_s) {
                d->state = DHCP_RENEWING;
                d->xid = net_keyed_hash(n, 0, n->now_ms, d->xid, 0x52454E57u);
                d->start_ms = n->now_ms;
                dhcp_send(n, DHCPREQUEST);
                renew_schedule(n, d->t2_s);
            }
            break;

        case DHCP_RENEWING:
            if (d->elapsed_s >= d->t2_s) {
                d->state = DHCP_REBINDING;
                dhcp_send(n, DHCPREQUEST);
                renew_schedule(n, d->lease_s);
            } else if (due) {
                dhcp_send(n, DHCPREQUEST);
                renew_schedule(n, d->t2_s);
            }
            break;

        case DHCP_REBINDING:
            if (d->elapsed_s >= d->lease_s) {
                dhcp_unbind(n);             /* the lease ran out */
            } else if (due) {
                dhcp_send(n, DHCPREQUEST);
                renew_schedule(n, d->lease_s);
            }
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */
/* ------------------------------------------------------------------ */

int dhcp_start(struct net *n, dhcp_event_fn event) {
    struct dhcp_client *d = &n->dhcp;

    if (!d->sock) {
        d->sock = udp_bind(n, DHCP_CLIENT_PORT, dhcp_recv, NULL);
        if (!d->sock) {
            return -1;
        }
    }
    d->event = event;
    d->second_ms = n->now_ms;
    d->elapsed_s = 0;

    if (d->have_lease) {
        dhcp_unbind(n);             /* restarts, and tells the application */
    } else {
        dhcp_restart(n);
    }
    return 0;
}

void dhcp_stop(struct net *n) {
    struct dhcp_client *d = &n->dhcp;

    d->state = DHCP_OFF;
    d->have_lease = 0;
    if (d->sock) {
        udp_close(d->sock);
        d->sock = NULL;
    }
}

int dhcp_bound(const struct net *n) {
    return n->dhcp.have_lease;
}
