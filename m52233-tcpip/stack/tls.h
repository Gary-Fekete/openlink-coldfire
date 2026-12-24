/*
 * TLS 1.3 server (RFC 8446), on top of the TCP layer and crypto.c.
 *
 * One cipher suite (TLS_CHACHA20_POLY1305_SHA256), one key exchange
 * (X25519), one signature scheme (ECDSA with P-256 and SHA-256), the
 * server's certificate as its only credential. That is enough for current
 * browsers, curl and OpenSSL.
 *
 * WARNING: see crypto.h. This is home-made, unreviewed cryptography and a
 * home-made protocol implementation. It keeps a casual eavesdropper out;
 * do not rely on it against anyone who means it.
 */
#ifndef TLS_H
#define TLS_H

#include "net.h"
#include "crypto.h"

/* Connections that can be open at once. Each costs about 3 kB. */
#ifndef NET_TLS_CONNS
#define NET_TLS_CONNS       1
#endif
/* Only clients on the device's own subnet are served (as for the web server) */
#ifndef NET_TLS_LOCAL_ONLY
#define NET_TLS_LOCAL_ONLY  1
#endif
/* The largest encrypted record taken from a client (a web browser's
 * request is one record), and the most data put in one record sent. The
 * second must have room for the certificate. */
#ifndef NET_TLS_RX_MAX
#define NET_TLS_RX_MAX      1280
#endif
#ifndef NET_TLS_TX_MAX
#define NET_TLS_TX_MAX      768
#endif
/* Addresses whose unfinished handshakes are remembered, so that they can be
 * made to wait before the next one (see "throttling" in tls.c); 0 = none */
#ifndef NET_TLS_THROTTLE_TRACK
#define NET_TLS_THROTTLE_TRACK  4
#endif
/* A handshake that is not finished after this long is given up */
#ifndef NET_TLS_HANDSHAKE_TIMEOUT_MS
#define NET_TLS_HANDSHAKE_TIMEOUT_MS    30000u
#endif

/* What the server proves its identity with, and its source of randomness */
struct tls_identity {
    const uint8_t *cert;        /* X.509 certificate, DER, for a P-256 key */
    uint16_t cert_len;
    const uint8_t *key;         /* that key's private part, 32 bytes big-endian */
    const uint8_t *seed;        /* random bytes unique to this device, at least 32 */
    uint16_t seed_len;
};

enum tls_event {
    TLS_EV_OPEN,        /* the handshake is done: data may flow */
    TLS_EV_DATA,        /* decrypted data is waiting: tls_recv() */
    TLS_EV_SENT,        /* tls_send() will take data again */
    TLS_EV_CLOSED       /* the connection is over; the pointer is no longer valid */
};

struct tls_conn;
typedef void (*tls_event_fn)(struct net *n, struct tls_conn *t, enum tls_event ev);

struct tls_conn {
    uint8_t state;              /* 0 = free */
    uint8_t wr_enc;             /* what we send is encrypted from now on */
    struct tcp_sock *sock;
    void *user;                 /* for the application */
    uint32_t started_ms;

    ip4_t peer_ip;              /* who this is, for the throttling, after the socket has gone */

    struct sha256 transcript;
    uint8_t secret[32];         /* handshake secret, then master secret */
    uint8_t c_secret[32], s_secret[32];
    uint8_t rd_key[32], rd_iv[12], wr_key[32], wr_iv[12];
    uint32_t rd_seq, wr_seq;
    uint8_t our_share[32];      /* our X25519 public key */
    uint8_t peer_share[32];     /* the client's */
    uint8_t expect_fin[32];     /* what the client's Finished must contain */
    uint8_t session_id[32];
    uint8_t session_id_len;

    /* ClientHello, read as it arrives */
    struct {
        uint8_t st, sub, n, flags, share_ok;
        uint8_t acc[4];
        uint16_t run, ext_left, body_left, ext_type, group;
        uint32_t msg_left;
    } ch;

    /* the record being received, and decrypted data not yet fetched */
    uint8_t rx_hdr[5];
    uint8_t rx_hdr_n;
    uint16_t rx_need, rx_have;
    uint16_t rx_off, rx_len;
    uint8_t rx_due;             /* the application has not been told of this data yet */
    uint8_t rx[NET_TLS_RX_MAX];

    /* the record being sent */
    uint16_t tx_len, tx_sent;
    uint8_t tx[5 + NET_TLS_TX_MAX + 1 + 16];

    union {
        struct x25519_job x;
        struct ecdsa_job e;
    } job;
};

struct tls_server {
    uint16_t port;              /* 0 = not running */
    const struct tls_identity *id;
    tls_event_fn event;
    uint8_t drbg_k[32], drbg_v[32];
    uint32_t drbg_count;
    /* a key-exchange key pair made ahead of time, while nothing else is going on */
    uint8_t next_state;
    uint8_t next_priv[32], next_pub[32];
    struct x25519_job next_job;
    struct tls_conn conn[NET_TLS_CONNS];
#if NET_TLS_THROTTLE_TRACK > 0
    /* addresses that began handshakes and did not finish them */
    struct tls_slow {
        ip4_t ip;               /* IP4_ANY = free */
        uint8_t fails;          /* unfinished handshakes in a row */
        uint32_t until_ms;      /* no connection from it is taken before this */
    } slow[NET_TLS_THROTTLE_TRACK];
    uint32_t others_until_ms;   /* when the table is full: a wait for everybody not in it */
    uint8_t others_wait;
#endif
    uint8_t throttle_off;       /* tls_set_throttle(s, 0) */
    /* Counters */
    uint32_t throttled;         /* connections not taken because the address had to wait */
    uint32_t handshakes, failed, timeouts, bad_records, refused, alerts_rx;
    uint32_t handshake_ms;      /* how long the last handshake took */
};

/*
 * Accept TLS connections on a port (443 for HTTPS). The identity is not
 * copied and must stay valid. The server makes its key-exchange key pairs
 * ahead of time and does the long calculations of a handshake in small
 * steps from tls_poll(), so net_poll() must go on being called.
 *
 * @return 0 on success, -1 if the port is taken, a server runs already or
 *         the identity is not usable (certificate too long for
 *         NET_TLS_TX_MAX, seed too short)
 */
int tls_listen(struct net *n, struct tls_server *s, uint16_t port, const struct tls_identity *id,
               tls_event_fn event);

/* Call from the main loop, after net_poll() */
void tls_poll(struct net *n, struct tls_server *s);

/* Stir fresh randomness from the hardware into the random generator. The
 * generator starts from the identity's seed, the same at every start, and
 * by itself has only the timing of network events to add: a port that has
 * a noise source should give it some before the first connection and now
 * and then afterwards (the M52233 port uses its analogue converter). */
void tls_add_entropy(struct tls_server *s, const uint8_t *data, size_t len);

/* The throttling of clients that begin handshakes and do not finish them
 * is on from the start; a test that makes hundreds of failing handshakes
 * on purpose can turn it off. */
void tls_set_throttle(struct tls_server *s, int on);

/* Encrypt and send. Returns how many bytes were taken: 0 while the
 * previous record is still on its way out (TLS_EV_SENT tells when to try
 * again), at most NET_TLS_TX_MAX otherwise. */
uint16_t tls_send(struct net *n, struct tls_conn *t, const void *data, uint16_t len);

/* Fetch decrypted data. Returns the number of bytes copied. */
uint16_t tls_recv(struct net *n, struct tls_conn *t, void *buf, uint16_t max);
uint16_t tls_rx_available(const struct tls_conn *t);
/* 1 if tls_send() would take data now */
int tls_can_send(const struct tls_conn *t);

/* Say goodbye and close once what was sent has gone out. No event follows. */
void tls_close(struct net *n, struct tls_conn *t);
/* Drop the connection at once. No event follows. */
void tls_abort(struct net *n, struct tls_conn *t);

/* The address of the client */
ip4_t tls_peer(const struct tls_conn *t);

/* 1 while a handshake calculation or the making of the next key pair is
 * under way, i.e. while tls_poll() has work to do at once */
int tls_busy(const struct tls_server *s);

/*
 * Serve the web server's pages over TLS as well (HTTPS; port 443 as a
 * rule). The handler is the one of http_start(); a password set with
 * http_set_password() applies here too. Unlike plain HTTP, a connection is
 * kept open for further requests, because setting one up is expensive.
 * tls_poll() must be called from the main loop.
 *
 * @return 0 on success, -1 as tls_listen()
 */
int https_start(struct net *n, struct tls_server *s, uint16_t port, const struct tls_identity *id,
                http_handler_fn handler);

#endif /* TLS_H */
