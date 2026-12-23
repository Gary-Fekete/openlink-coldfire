/*
 * A small TCP/IP stack for microcontrollers.
 *
 * - One network interface per struct net; all state lives in that struct.
 *   There is no dynamic memory and no global state, so several instances
 *   can run side by side (the host tests connect two of them back to back).
 * - Headers are read and written byte by byte, so the code is independent
 *   of byte order and alignment: it runs unchanged on a big-endian ColdFire
 *   and a little-endian PC.
 * - The stack is driven from one context: the port calls net_input() for
 *   each received frame and net_poll() regularly with the time in
 *   milliseconds. Nothing here is re-entrant; do not call into the stack
 *   from an interrupt handler.
 */
#ifndef NET_H
#define NET_H

#include <stdint.h>
#include <stddef.h>
#include "net_config.h"

/* ------------------------------------------------------------------ */
/* Addresses                                                           */
/* ------------------------------------------------------------------ */

/* IPv4 address as a number: 192.168.1.2 is 0xC0A80102 on every machine */
typedef uint32_t ip4_t;
#define IP4(a, b, c, d) \
    (((ip4_t)(a) << 24) | ((ip4_t)(b) << 16) | ((ip4_t)(c) << 8) | (ip4_t)(d))
#define IP4_BROADCAST   0xFFFFFFFFu
#define IP4_ANY         0u

typedef struct {
    uint8_t b[6];
} mac_t;

/* ------------------------------------------------------------------ */
/* Frame layout                                                        */
/* ------------------------------------------------------------------ */

#define ETH_HDR_LEN     14
#define ETH_MIN_LEN     60      /* without CRC; shorter frames are padded */
#define ETH_TYPE_IP4    0x0800
#define ETH_TYPE_ARP    0x0806

#define IP4_HDR_LEN     20      /* without options; none are ever sent */
#define IP_PROTO_ICMP   1
#define IP_PROTO_TCP    6
#define IP_PROTO_UDP    17

#define UDP_HDR_LEN     8

/* Largest payload of one IPv4 packet / one UDP datagram that can be sent */
#define NET_IP_PAYLOAD_MAX  (NET_FRAME_MAX - ETH_HDR_LEN - IP4_HDR_LEN)
#define NET_UDP_PAYLOAD_MAX (NET_IP_PAYLOAD_MAX - UDP_HDR_LEN)

/* Big-endian (network order) access to header fields */
static inline uint16_t rd16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}
static inline uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static inline void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* ------------------------------------------------------------------ */
/* Interface and protocol state                                        */
/* ------------------------------------------------------------------ */

struct net;

/*
 * Driver hook: transmit one complete Ethernet frame (destination address
 * first, no CRC). The frame is at least ETH_MIN_LEN bytes. The buffer
 * belongs to the stack and is reused as soon as the call returns, so the
 * driver must copy or send it before returning.
 *
 * @return 0 if the frame was accepted, non-zero if it was dropped
 */
typedef int (*net_tx_fn)(void *drv, const uint8_t *frame, uint16_t len);

/* Counters, for diagnosis (readable with a debugger while running) */
struct net_stats {
    uint32_t rx_frames;         /* frames handed to net_input() */
    uint32_t rx_dropped;        /* malformed, not for us, or unsupported */
    uint32_t rx_cksum_errors;   /* IP, ICMP, UDP or TCP checksum wrong */
    uint32_t tx_frames;         /* frames handed to the driver */
    uint32_t tx_errors;         /* driver refused a frame */
    uint32_t arp_requests_rx;
    uint32_t arp_replies_rx;
    uint32_t arp_requests_tx;
    uint32_t arp_replies_tx;
    uint32_t arp_unresolved;    /* packets dropped waiting for an ARP reply */
    uint32_t ip_rx;
    uint32_t ip_tx;
    uint32_t icmp_echo_rx;      /* echo requests answered */
    uint32_t udp_rx;
    uint32_t udp_tx;
    uint32_t udp_no_port;       /* datagrams for a port nobody listens on */
    uint32_t tcp_rx;
    uint32_t tcp_tx;
    uint32_t tcp_retransmits;
    uint32_t tcp_resets_tx;
    uint32_t tcp_cookies_sent;      /* connection requests answered (no state kept) */
    uint32_t tcp_cookies_bad;       /* handshake completions that failed the check */
    uint32_t tcp_idle_closed;       /* connections reset after the idle timeout */
    uint32_t errors_suppressed;     /* ICMP errors and resets withheld by the rate limit */
};

#define ARP_FREE        0
#define ARP_PENDING     1   /* request sent, no reply yet */
#define ARP_RESOLVED    2

struct arp_entry {
    ip4_t ip;
    mac_t mac;
    uint32_t expires_ms;    /* time at which the entry is dropped */
    uint8_t state;
};

struct udp_sock;

/*
 * Called for each datagram received on a bound UDP socket. data points
 * into the receive frame and is valid only during the call. Replying from
 * inside the callback with udp_send() is allowed.
 */
typedef void (*udp_recv_fn)(struct net *n, struct udp_sock *s, ip4_t src,
                            uint16_t sport, const uint8_t *data, uint16_t len);

struct udp_sock {
    uint16_t port;          /* local port; 0 = slot is free */
    udp_recv_fn recv;
    void *user;             /* for the application */
};

/* ------------------------------------------------------------------ */
/* TCP connection state                                                */
/* ------------------------------------------------------------------ */

struct tcp_sock;

/* What the stack reports to the application about a connection */
enum tcp_event {
    TCP_EV_CONNECTED,   /* open: an accepted connection, or tcp_connect() succeeded */
    TCP_EV_DATA,        /* received data is waiting: fetch it with tcp_recv() */
    TCP_EV_SENT,        /* sent data was acknowledged: there is room to send more */
    TCP_EV_PEER_CLOSED, /* the peer sent all it had; sending is still possible */
    TCP_EV_CLOSED       /* the connection is gone (closed, reset or timed out);
                           the socket must not be used after this event */
};

/*
 * Called from net_input() or net_poll(). The handler may call tcp_send(),
 * tcp_recv(), tcp_close() and tcp_abort() on the socket.
 */
typedef void (*tcp_event_fn)(struct net *n, struct tcp_sock *s, enum tcp_event ev);

struct tcp_listener {
    uint16_t port;          /* 0 = slot is free */
    tcp_event_fn event;
    void *user;
};

struct tcp_sock {
    uint8_t state;          /* TCP_CLOSED means the slot is free */
    uint8_t flags;
    uint8_t retries;        /* consecutive retransmissions of the oldest data */
    uint8_t dupacks;
    uint16_t lport, rport;
    ip4_t rip;

    /* Send side. txbuf holds the bytes from sequence number snd_una on:
     * first those sent and not yet acknowledged, then those not yet sent. */
    uint32_t snd_una;       /* oldest unacknowledged sequence number */
    uint32_t snd_nxt;       /* next sequence number to send */
    uint32_t snd_max;       /* highest snd_nxt reached (snd_nxt goes back on a timeout) */
    uint32_t snd_wnd;       /* peer's receive window */
    uint32_t snd_wl1, snd_wl2;  /* segment that last updated snd_wnd */
    uint16_t mss;           /* largest segment the peer accepts */
    uint16_t tx_len;        /* bytes in txbuf */

    /* Receive side. rxbuf holds in-order data the application has not read. */
    uint32_t rcv_nxt;       /* next sequence number expected */
    uint16_t rx_len;        /* bytes in rxbuf */
    uint16_t rcv_adv;       /* window last advertised to the peer */

    /* Retransmission timer and round-trip time estimate (RFC 6298) */
    uint32_t timer_ms;      /* when the timer fires, if TF_TIMER is set */
    uint32_t rto_ms;
    uint32_t srtt_ms8;      /* smoothed round-trip time, times 8 */
    uint32_t rttvar_ms4;    /* round-trip time variation, times 4 */
    uint32_t rtt_seq;       /* sequence number whose acknowledgement is being timed */
    uint32_t rtt_start_ms;
    uint32_t reack_ms;      /* when an out-of-window empty segment was last answered */
    uint32_t heard_ms;      /* when a valid segment last arrived */

    tcp_event_fn event;
    void *user;             /* for the application */

    uint8_t txbuf[NET_TCP_TXBUF];
    uint8_t rxbuf[NET_TCP_RXBUF];
};

/* ------------------------------------------------------------------ */
/* DHCP client state                                                   */
/* ------------------------------------------------------------------ */

enum dhcp_state {
    DHCP_OFF = 0,
    DHCP_SELECTING,     /* DISCOVER sent, waiting for an offer */
    DHCP_REQUESTING,    /* REQUEST sent for the offered address */
    DHCP_BOUND,         /* address in use */
    DHCP_RENEWING,      /* asking the same server to extend the lease */
    DHCP_REBINDING      /* asking any server, before the lease runs out */
};

/* Called when an address has been obtained (bound = 1) or lost (bound = 0) */
typedef void (*dhcp_event_fn)(struct net *n, int bound);

struct dhcp_client {
    uint8_t state;
    uint8_t retries;
    uint8_t have_lease;     /* the address in use came from a server */
    uint32_t xid;           /* transaction number of the exchange in progress */
    ip4_t server;           /* the server that made the offer */
    ip4_t offered;
    ip4_t dns;              /* first name server offered, or 0 */
    uint32_t lease_s;       /* lease length; 0xFFFFFFFF = for ever */
    uint32_t t1_s, t2_s;    /* when to renew and when to rebind */
    uint32_t elapsed_s;     /* seconds since the lease was granted */
    uint32_t second_ms;     /* time of the last whole second counted */
    uint32_t retry_ms;      /* when to send again */
    uint32_t start_ms;      /* when this acquisition began */
    uint32_t renewals;      /* leases extended so far */
    struct udp_sock *sock;
    dhcp_event_fn event;
};

/* ------------------------------------------------------------------ */
/* DNS resolver state                                                  */
/* ------------------------------------------------------------------ */

/*
 * The result of dns_resolve(): addr is the host's address, or IP4_ANY if
 * the name does not exist, has no IPv4 address, or no usable answer came.
 * name is the name as it was looked up (lower case, no trailing dot) and
 * is valid only during the call. Starting another look-up from inside the
 * callback is allowed.
 */
typedef void (*dns_result_fn)(struct net *n, const char *name, ip4_t addr, void *user);

struct dns_query {
    uint8_t active;
    uint8_t tries;          /* transmissions so far */
    uint16_t id;            /* must come back in the answer */
    ip4_t server;
    uint32_t retry_ms;      /* when to send again, or give up */
    struct udp_sock *sock;  /* its own socket, on an unpredictable port */
    dns_result_fn done;
    void *user;
    char name[NET_DNS_NAME_MAX];
};

struct dns_cache_entry {
    ip4_t addr;             /* IP4_ANY = slot is free */
    uint32_t expires_ms;
    char name[NET_DNS_NAME_MAX];
};

struct dns_resolver {
    ip4_t server;           /* set with dns_set_server(); IP4_ANY = use the one DHCP gave */
    uint32_t seq;           /* stirred into query numbers and ports */
    struct dns_query query[NET_DNS_QUERIES];
    struct dns_cache_entry cache[NET_DNS_CACHE];
    /* Counters */
    uint32_t sent, answered, failed, timeouts, ignored, cache_hits;
};

/* ------------------------------------------------------------------ */
/* HTTP server state                                                   */
/* ------------------------------------------------------------------ */

enum http_method { HTTP_GET, HTTP_POST };

/* A request, as the handler sees it. Everything points into the
 * connection's buffer and is valid only during the handler call. */
struct http_request {
    uint8_t method;         /* HTTP_GET or HTTP_POST. A HEAD request is shown as
                               a GET; the server leaves out the body itself. */
    const char *path;       /* "/api/status": starts with '/', ends at the '?',
                               zero-terminated, %-escapes not decoded */
    const char *query;      /* what followed the '?', or "" */
    const uint8_t *body;    /* of a POST */
    uint16_t body_len;
};

#define NET_HTTP_HEAD_MAX   256     /* room for the header of a response */

struct http_conn {
    uint8_t state;          /* 0 = free */
    uint8_t head_only;      /* a HEAD request: send no body */
    uint8_t replied;
    uint8_t challenge;      /* the response asks for a password */
    uint8_t can_keep;       /* the request allows keeping the connection for the next one */
    uint8_t keep;           /* ... and it is being kept */
    uint8_t reparse;        /* more of a further request is already in the buffer */
    uint16_t req_used;      /* length of the request being answered */
    struct tcp_sock *sock;  /* plain HTTP: the TCP connection */
    void *tls;              /* HTTPS: the TLS connection (struct tls_conn) */
    uint32_t started_ms;    /* when the connection opened */
    uint32_t progress_ms;   /* when the client last took some of the response */
    uint16_t req_len;       /* bytes of the request received so far */
    uint16_t head_len, head_sent;
    const uint8_t *body;    /* what is left of the response body */
    uint32_t body_left;
    char head[NET_HTTP_HEAD_MAX];
    char req[NET_HTTP_REQ_MAX];
    char scratch[NET_HTTP_SCRATCH];
};

/* Called for each complete request. It must answer with http_reply()
 * before it returns; if it does not, the client gets "404 Not Found". */
typedef void (*http_handler_fn)(struct net *n, struct http_conn *c, const struct http_request *req);

/* An address that gave a wrong password, and until when it has to wait */
struct http_auth_track {
    ip4_t ip;               /* IP4_ANY = free */
    uint8_t fails;          /* wrong passwords in a row */
    uint32_t until_ms;      /* no further attempt is looked at before this */
};

struct http_server {
    uint16_t port;          /* 0 = not running */
    http_handler_fn handler;
    const char *user;       /* NULL = no password needed */
    const char *password;
    struct http_auth_track track[NET_HTTP_AUTH_TRACK];
    uint32_t others_until_ms;   /* addresses not in the table wait until this */
    uint8_t others_wait;
    struct http_conn conn[NET_HTTP_CONNS];
    /* Counters */
    uint32_t requests, bad_requests, timeouts, refused, forbidden;
    uint32_t not_local;     /* connections from outside the subnet, reset */
    uint32_t unauthorized;  /* requests without a password, asked for one */
    uint32_t wrong_password;
    uint32_t held_off;      /* requests refused unread while an address had to wait */
    uint32_t kept;          /* requests answered on a connection kept from an earlier one */
    uint8_t tls_running;    /* serving HTTPS as well */
};

/* Text put together piece by piece in a fixed buffer, for platforms with
 * no printf. It is always zero-terminated; what does not fit is dropped
 * and noted in `truncated`. */
struct http_text {
    char *buf;
    uint16_t size, len;
    uint8_t truncated;
};

/* ------------------------------------------------------------------ */
/* MQTT client state                                                   */
/* ------------------------------------------------------------------ */

/* How to reach and log in to the broker. The strings are not copied and
 * must stay valid while the client runs. */
struct mqtt_config {
    const char *host;           /* the broker: a name, or an address written out */
    uint16_t port;              /* 0 = 1883 */
    const char *client_id;      /* how the broker knows this device; must be unique on it */
    const char *user;           /* NULL = none */
    const char *password;       /* NULL = none; sent unencrypted */
    uint16_t keepalive_s;       /* a ping is sent when idle for half this long; 0 = never */
    const char *will_topic;     /* NULL = none: a message the broker publishes for */
    const char *will_message;   /*   us if the connection is lost without a goodbye */
    uint8_t will_retain;
};

/* The connection to the broker has come up (connected = 1) or gone down.
 * When it comes up, subscribe to what is wanted: subscriptions do not
 * survive a reconnection. */
typedef void (*mqtt_event_fn)(struct net *n, int connected);

/* A message has arrived on a subscribed topic. topic is zero-terminated;
 * both pointers are valid only during the call. Publishing from inside the
 * callback is allowed. */
typedef void (*mqtt_message_fn)(struct net *n, const char *topic, const uint8_t *payload,
                                uint16_t len);

#if NET_WITH_MQTT
struct mqtt_client {
    uint8_t state;              /* 0 = off */
    uint8_t retries;            /* failed attempts in a row */
    uint8_t ping_waiting;       /* a ping is unanswered */
    uint8_t refusal;            /* the broker's last reason for refusing the log-in, or 0 */
    struct mqtt_config cfg;
    mqtt_event_fn on_event;
    mqtt_message_fn on_message;
    struct tcp_sock *sock;
    uint32_t timer_ms;          /* when to give up waiting, or when to try again */
    uint32_t sent_ms;           /* when something was last sent */
    uint32_t ping_ms;           /* when the unanswered ping was sent */
    uint16_t next_id;           /* packet identifiers */
    /* The packet being received */
    uint8_t rx_stage;
    uint8_t rx_type;            /* its first byte: type and flags */
    uint8_t rx_len_bytes;
    uint32_t rx_total;          /* its length after the fixed header */
    uint32_t rx_have;
    uint8_t rx[NET_MQTT_RX_MAX];
    /* A QoS 1 message the broker has not confirmed yet */
    uint16_t inflight_id;
    uint16_t inflight_len;      /* 0 = none */
    uint8_t inflight[NET_MQTT_TX_MAX];
    /* Counters */
    uint32_t connects, disconnects, published, received, skipped, protocol_errors, refused,
             subscribe_failed;
};
#endif

struct net {
    /* Configuration */
    mac_t mac;
    ip4_t ip;               /* IP4_ANY until configured */
    ip4_t netmask;
    ip4_t gateway;          /* IP4_ANY = no router */

    /* Driver */
    net_tx_fn tx;
    void *drv;

    uint32_t now_ms;        /* time of the latest net_poll() */
    uint16_t ip_id;         /* identification of the next IPv4 packet */

    struct arp_entry arp[NET_ARP_ENTRIES];

    /* The frame being built for transmission */
    uint8_t txbuf[NET_FRAME_MAX];

    /* One IPv4 frame held back until ARP resolves its next hop */
    uint8_t pending[NET_FRAME_MAX];
    uint16_t pending_len;   /* 0 = nothing waiting */
    ip4_t pending_hop;

    struct udp_sock udp[NET_UDP_SOCKETS];

    struct dhcp_client dhcp;
    struct dns_resolver dns;
    struct http_server http;
#if NET_WITH_MQTT
    struct mqtt_client mqtt;
#endif

    struct tcp_listener tcp_listen[NET_TCP_LISTENERS];
    struct tcp_sock tcp[NET_TCP_SOCKETS];
    uint32_t tcp_isn;       /* clock component of initial sequence numbers */
    uint16_t tcp_port;      /* next local port for tcp_connect() */

    uint32_t tcp_cookie_ms; /* when a connection request was last answered */
    uint8_t tcp_cookie_out; /* 1 once any request has been answered */

    /* Secret key for initial sequence numbers and SYN cookies. Entropy is
     * gathered in the pool all the time; the key is replaced from it only
     * now and then, and the key before stays valid for checking, so that
     * a cookie issued under one key can still be verified. */
    uint32_t secret[2];
    uint32_t secret_old[2];
    uint32_t pool[2];
    uint32_t rekey_ms;      /* when the key was last replaced */
    uint8_t pool_dirty;     /* entropy has arrived since then */

    /* Rate limit for ICMP errors and TCP resets */
    uint32_t error_window_ms;
    uint8_t error_count;

    struct net_stats stats;
};

/* ------------------------------------------------------------------ */
/* Core                                                                */
/* ------------------------------------------------------------------ */

/*
 * Prepare an interface. The address configuration can be given here or
 * changed later with net_set_ip4().
 */
void net_init(struct net *n, const mac_t *mac, net_tx_fn tx, void *drv);
void net_set_ip4(struct net *n, ip4_t ip, ip4_t netmask, ip4_t gateway);

/*
 * Hand one received Ethernet frame (without CRC) to the stack. The frame
 * is only read, and only during the call.
 */
void net_input(struct net *n, const uint8_t *frame, uint16_t len);

/*
 * Run the stack's timers. Call it regularly (every few tens of
 * milliseconds at least) with a monotonic millisecond clock, which may
 * wrap around.
 */
void net_poll(struct net *n, uint32_t now_ms);

/*
 * Give the stack an unpredictable value for its secret key, from which TCP
 * initial sequence numbers and SYN cookies are derived. Without any, the
 * key depends only on the MAC address, and an attacker who knows that can
 * predict sequence numbers and forge segments. Call it at start-up with
 * whatever the platform has (a hardware random number, or the timing of
 * external events), and again whenever more is available. The value goes
 * into a pool; net_poll() makes a new key from the pool when it is safe.
 */
void net_add_entropy(struct net *n, uint32_t value);

/* 1 if another ICMP error or TCP reset may be sent now (rate limit) */
int net_error_allowed(struct net *n);

/* Keyed hash of three words under the stack's secret key, or (old != 0)
 * under the key that was in use before the latest change */
uint32_t net_keyed_hash(const struct net *n, int old, uint32_t a, uint32_t b, uint32_t c);

/* How long a SYN cookie stays valid: two periods of 2^14 ms */
#define NET_TCP_COOKIE_SLOT_SHIFT   14
#define NET_TCP_COOKIE_LIFE_MS      (2u << NET_TCP_COOKIE_SLOT_SHIFT)

/*
 * Announce our address to the network (a gratuitous ARP). Worth doing
 * when the link comes up: neighbours and switches learn where we are.
 */
void net_announce(struct net *n);

/* ------------------------------------------------------------------ */
/* Checksum                                                            */
/* ------------------------------------------------------------------ */

/*
 * Sum data as 16-bit big-endian words into a running 32-bit total
 * (start with 0). An odd final byte is padded with zero.
 */
uint32_t net_sum(const uint8_t *data, size_t len, uint32_t sum);

/* Fold a running total into the 16-bit ones'-complement checksum */
uint16_t net_sum_fold(uint32_t sum);

/* Running total of the TCP/UDP pseudo-header */
uint32_t net_sum_pseudo(ip4_t src, ip4_t dst, uint8_t proto, uint16_t len);

/* ------------------------------------------------------------------ */
/* IPv4 (used by the transport protocols)                              */
/* ------------------------------------------------------------------ */

/* Where the payload of the next IPv4 packet is to be written */
static inline uint8_t *ip4_payload(struct net *n) {
    return n->txbuf + ETH_HDR_LEN + IP4_HDR_LEN;
}

/*
 * Send the payload that was written at ip4_payload(n).
 *
 * @return 0 if sent or held for ARP, -1 if it could not be sent
 *         (too long, no address, no route, driver error)
 */
int ip4_send(struct net *n, ip4_t dst, uint8_t proto, uint16_t payload_len);

/* 1 if dst is a broadcast address on this interface */
int ip4_is_broadcast(const struct net *n, ip4_t dst);

/* ------------------------------------------------------------------ */
/* UDP                                                                 */
/* ------------------------------------------------------------------ */

/*
 * Bind a UDP socket to a local port.
 *
 * @return the socket, or NULL if the port is taken or no slot is free
 */
struct udp_sock *udp_bind(struct net *n, uint16_t port, udp_recv_fn recv, void *user);
void udp_close(struct udp_sock *s);

/*
 * Send one datagram from a bound socket.
 *
 * @return 0 if sent or held for ARP, -1 on error (too long, no route)
 */
int udp_send(struct net *n, struct udp_sock *s, ip4_t dst, uint16_t dport,
             const uint8_t *data, uint16_t len);

/* ------------------------------------------------------------------ */
/* DHCP client                                                         */
/* ------------------------------------------------------------------ */

/*
 * Obtain the address configuration from a DHCP server, and keep the lease
 * renewed. The client keeps asking until a server answers. Until then the
 * interface has whatever address it had: none (n->ip is IP4_ANY), or one
 * set with net_set_ip4(), which stays in use as a fallback and is replaced
 * when a server gives one. When a lease is lost the interface is left
 * without an address (the callback says so; a fallback can be set again).
 *
 * Calling it again gives up any lease and starts over, which is the thing
 * to do when the link comes back up. It uses one UDP socket (port 68).
 *
 * DHCP has no authentication: whoever answers first on the network
 * decides the address, the router and the name server.
 *
 * @param event  called when an address is obtained or lost; may be NULL
 * @return       0 if started, -1 if no UDP socket is free
 */
int dhcp_start(struct net *n, dhcp_event_fn event);

/* Stop the client. The address in use, if any, is kept but no longer renewed. */
void dhcp_stop(struct net *n);

/* 1 while an address obtained from a server is in use */
int dhcp_bound(const struct net *n);

/* ------------------------------------------------------------------ */
/* DNS resolver                                                        */
/* ------------------------------------------------------------------ */

/*
 * Look up the IPv4 address of a host name. The answer comes through the
 * callback: at once (from inside this call) if the name is an address
 * written out ("192.168.1.10") or the answer is remembered from an earlier
 * look-up, otherwise when the name server answers or, after about seven
 * seconds without an answer, with IP4_ANY.
 *
 * The name server is the one set with dns_set_server(), else the one the
 * DHCP server gave. Each look-up in progress uses one UDP socket.
 *
 * Plain DNS has no authentication: whoever can see the query can forge
 * the answer.
 *
 * @return 0 if the callback has been or will be called; -1 if the look-up
 *         could not be started (the name is not a valid host name or is
 *         too long, no name server is known, or NET_DNS_QUERIES look-ups
 *         are already in progress or no UDP socket is free). The callback
 *         is not called then.
 */
int dns_resolve(struct net *n, const char *name, dns_result_fn done, void *user);

/* Use this name server (IP4_ANY: go back to the one from DHCP) */
void dns_set_server(struct net *n, ip4_t server);

/* The name server in use, or IP4_ANY if none is known */
ip4_t dns_server(const struct net *n);

/* Forget all remembered answers (done automatically when DHCP changes the address) */
void dns_flush(struct net *n);

/* ------------------------------------------------------------------ */
/* HTTP server                                                         */
/* ------------------------------------------------------------------ */

/*
 * Serve HTTP on a port (80 as a rule). Every request is handed to the
 * handler, which answers it with http_reply(). GET, HEAD and POST are
 * understood; each request gets its own connection, which is closed after
 * the response ("Connection: close").
 *
 * A request, headers and body together, must fit in NET_HTTP_REQ_MAX
 * bytes. There is no encryption and no authentication: anybody who can
 * reach the port can make any request. What is refused (with 403, see
 * NET_HTTP_CHECK_ORIGIN) are requests that a web browser was tricked into
 * making by a page from somewhere else.
 *
 * @return 0 on success, -1 if the port is taken or the server runs already
 */
int http_start(struct net *n, uint16_t port, http_handler_fn handler);

/* Stop serving and drop the requests in progress */
void http_stop(struct net *n);

/*
 * Ask for a user name and password on every request (HTTP "Basic"
 * authentication: the browser shows a log-in box). The handler then sees
 * only requests that gave them. The two strings are not copied and must
 * stay valid; a NULL password switches the protection off.
 *
 * An address that gives a wrong password has to wait before its next
 * attempt is looked at: one second, doubling with each further wrong one
 * up to a minute.
 *
 * Without encryption the password crosses the network readable to anyone
 * who can see the traffic. It keeps out other devices on the network; it
 * does not keep out an eavesdropper.
 */
void http_set_password(struct net *n, const char *user, const char *password);

/*
 * Answer the request. body must stay valid and unchanged until it has
 * been sent, which is after this call returns: use constant data, or the
 * connection's own buffer from http_scratch(). It may be any length.
 *
 * @param status  200, 404, ... (the reason phrase is added)
 * @param type    content type, e.g. "text/html; charset=utf-8"
 */
void http_reply(struct net *n, struct http_conn *c, uint16_t status, const char *type,
                const void *body, uint32_t len);

/* A buffer of NET_HTTP_SCRATCH bytes that belongs to this request, for a
 * body made up on the spot. Start a text in it with http_text_begin(). */
char *http_scratch(struct http_conn *c);

/* 1 if the request's path is exactly this */
int http_path_is(const struct http_request *req, const char *path);

/*
 * The value of a parameter in the query ("?led=1&on=yes"), with %-escapes
 * and '+' decoded. Returns its length, or -1 if there is no such parameter,
 * it is malformed, or it does not fit in out (size bytes, zero-terminated).
 */
int http_query_param(const struct http_request *req, const char *name, char *out, uint16_t size);

/* As http_query_param(), for the body of a POST sent by an HTML form */
int http_form_param(const struct http_request *req, const char *name, char *out, uint16_t size);

/* Putting text together without printf */
void http_text_begin(struct http_text *t, char *buf, uint16_t size);
void http_put(struct http_text *t, const char *s);
void http_put_uint(struct http_text *t, uint32_t value);
void http_put_ip(struct http_text *t, ip4_t addr);

/* ------------------------------------------------------------------ */
/* MQTT client                                                         */
/* ------------------------------------------------------------------ */

/*
 * Connect to an MQTT broker (protocol version 3.1.1) and stay connected:
 * when the connection fails or is lost, it is tried again after one second,
 * then two, four ... up to a minute. The broker's name is looked up with
 * the DNS resolver at every attempt. The client uses one TCP connection.
 *
 * Nothing is encrypted: the password and the messages cross the network
 * readable, and the broker is whoever answers at that address.
 *
 * @return 0 if started, -1 if it runs already or the configuration is not
 *         usable (no host, no client id, strings too long)
 */
int mqtt_start(struct net *n, const struct mqtt_config *cfg, mqtt_event_fn on_event,
               mqtt_message_fn on_message);

/* Say goodbye to the broker, if connected, and stop */
void mqtt_stop(struct net *n);

/* 1 while logged in to the broker */
int mqtt_connected(const struct net *n);

/*
 * Publish a message.
 *
 * @param qos     0: sent once, may be lost if the connection drops.
 *                1: the broker confirms it; until then a copy is kept (and
 *                sent again after a reconnection), and no further QoS 1
 *                message can be published. It has to fit, topic and all,
 *                in NET_MQTT_TX_MAX bytes.
 * @param retain  1: the broker keeps it for those who subscribe later
 * @return 0 if it is on its way, -1 if not: not connected, the topic is
 *         empty or contains a wildcard, the message is too long, a QoS 1
 *         message is still unconfirmed, or the send buffer is full
 */
int mqtt_publish(struct net *n, const char *topic, const void *payload, uint16_t len,
                 int qos, int retain);

/*
 * Ask the broker for the messages on a topic ("+" and "#" are wildcards).
 * qos 0 or 1 is the most the broker will use for them. Messages longer
 * than NET_MQTT_RX_MAX bytes, topic included, are skipped.
 *
 * @return 0 if the request is on its way, -1 if not connected, the topic
 *         is not usable or the send buffer is full
 */
int mqtt_subscribe(struct net *n, const char *topic, int qos);
int mqtt_unsubscribe(struct net *n, const char *topic);

/* ------------------------------------------------------------------ */
/* TCP                                                                 */
/* ------------------------------------------------------------------ */

/*
 * Accept connections on a port. Each new connection is reported with
 * TCP_EV_CONNECTED on a socket of its own, whose user pointer starts as
 * the one given here.
 *
 * @return 0 on success, -1 if the port is taken or no slot is free
 */
int tcp_listen(struct net *n, uint16_t port, tcp_event_fn event, void *user);
void tcp_unlisten(struct net *n, uint16_t port);

/*
 * Open a connection. TCP_EV_CONNECTED follows when it is established,
 * TCP_EV_CLOSED if it is refused or times out.
 *
 * @return the socket, or NULL if none is free or there is no address yet
 */
struct tcp_sock *tcp_connect(struct net *n, ip4_t dst, uint16_t dport,
                             tcp_event_fn event, void *user);

/*
 * Queue data for sending. Returns how many bytes were taken, which is
 * less than len (possibly 0) when the send buffer is full; TCP_EV_SENT
 * tells when to try again.
 */
uint16_t tcp_send(struct net *n, struct tcp_sock *s, const uint8_t *data, uint16_t len);

/*
 * As tcp_send(), but nothing is transmitted yet: for putting a message
 * together from several pieces so that it goes out in one segment. Follow
 * it with tcp_send() for the last piece, or with tcp_flush().
 */
uint16_t tcp_queue(struct net *n, struct tcp_sock *s, const uint8_t *data, uint16_t len);
void tcp_flush(struct net *n, struct tcp_sock *s);

/* Fetch received data. Returns the number of bytes copied to buf. */
uint16_t tcp_recv(struct net *n, struct tcp_sock *s, uint8_t *buf, uint16_t max);

uint16_t tcp_rx_available(const struct tcp_sock *s);
uint16_t tcp_tx_space(const struct tcp_sock *s);
/* 1 once the connection is open and until it is closed from either side */
int tcp_is_open(const struct tcp_sock *s);

/*
 * Close after everything queued has been sent. Data that arrives
 * afterwards is discarded. TCP_EV_CLOSED follows when the peer has
 * acknowledged the close and has closed its side too. After that event
 * the socket must not be used any more.
 */
void tcp_close(struct net *n, struct tcp_sock *s);

/* Drop the connection at once with a reset. No event follows. */
void tcp_abort(struct net *n, struct tcp_sock *s);

/* ------------------------------------------------------------------ */
/* Internal: called between the protocol files                         */
/* ------------------------------------------------------------------ */

void arp_input(struct net *n, const uint8_t *frame, uint16_t len);
void arp_poll(struct net *n);
/* MAC address of a next hop, or NULL if it is not (yet) known */
const mac_t *arp_lookup(struct net *n, ip4_t hop);
/* Ask the network for the MAC address of hop (uses n->txbuf) */
void arp_request(struct net *n, ip4_t hop);

void ip4_input(struct net *n, const uint8_t *frame, uint16_t len);
void icmp_input(struct net *n, ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len);
/* Report an unreachable port back to the sender of ip_hdr */
void icmp_port_unreachable(struct net *n, const uint8_t *ip_hdr, uint16_t ip_len);
void udp_input(struct net *n, ip4_t src, ip4_t dst, const uint8_t *ip_hdr,
               uint16_t ip_len, const uint8_t *seg, uint16_t len);
void tcp_input(struct net *n, ip4_t src, ip4_t dst, const uint8_t *seg, uint16_t len);
void tcp_poll(struct net *n);
void dhcp_poll(struct net *n);
void dns_poll(struct net *n);
void http_poll(struct net *n);
void mqtt_poll(struct net *n);
/* As ip4_send() and udp_send(), with the source address given (DHCP sends
 * from 0.0.0.0 until it has a lease) */
int ip4_send_from(struct net *n, ip4_t src, ip4_t dst, uint8_t proto, uint16_t payload_len);
int udp_send_from(struct net *n, struct udp_sock *s, ip4_t src, ip4_t dst, uint16_t dport,
                  const uint8_t *data, uint16_t len);

/* Transmit buf[0..len), Ethernet header already filled in. buf must have
 * room for ETH_MIN_LEN bytes: short frames are padded in place. */
int eth_send(struct net *n, uint8_t *buf, uint16_t len);
/* Fill the Ethernet header of buf */
void eth_fill(struct net *n, uint8_t *buf, const mac_t *dst, uint16_t type);
extern const mac_t NET_MAC_BROADCAST;

#endif /* NET_H */
