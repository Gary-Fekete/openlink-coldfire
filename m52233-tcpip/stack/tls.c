/*
 * TLS 1.3 server; see tls.h, including its warning.
 *
 * What a connection goes through (RFC 8446, section 2):
 *
 *   client: ClientHello                      (read as a stream, never stored)
 *   server: ServerHello                      [after the X25519 computation]
 *           EncryptedExtensions, Certificate
 *           CertificateVerify                [after the ECDSA signature]
 *           Finished
 *   client: Finished
 *   then application data both ways, in encrypted records.
 *
 * Not implemented: HelloRetryRequest (a client must offer an X25519 key
 * share in its first message, as browsers, curl and OpenSSL do), session
 * resumption, 0-RTT data, client certificates, and records longer than
 * NET_TLS_RX_MAX.
 */
#include <string.h>
#include "tls.h"

#if NET_TLS_RX_MAX < 256 || NET_TLS_RX_MAX > 16640 || NET_TLS_TX_MAX < 256 || NET_TLS_TX_MAX > 16384
#error "NET_TLS_RX_MAX must be 256 to 16640 and NET_TLS_TX_MAX 256 to 16384"
#endif

/* Connection states */
enum {
    TS_FREE = 0,
    TS_WAIT_CH,         /* reading the ClientHello */
    TS_KEYGEN,          /* waiting for a key pair to be ready */
    TS_SHARED,          /* computing the shared secret */
    TS_SEND_SH,
    TS_SEND_CCS,
    TS_SEND_EE,
    TS_SEND_CERT,
    TS_SIGN,            /* computing the signature */
    TS_SEND_CV,
    TS_SEND_FIN,
    TS_WAIT_FIN,        /* waiting for the client's Finished */
    TS_OPEN
};

/* Record content types */
#define REC_CCS         20
#define REC_ALERT       21
#define REC_HANDSHAKE   22
#define REC_APPDATA     23

/* Handshake message types */
#define HS_CLIENT_HELLO 1
#define HS_SERVER_HELLO 2
#define HS_ENCRYPTED_EXTENSIONS 8
#define HS_CERTIFICATE  11
#define HS_CERTIFICATE_VERIFY 15
#define HS_FINISHED     20
#define HS_KEY_UPDATE   24

/* Alerts (RFC 8446, section 6) */
#define ALERT_CLOSE_NOTIFY      0
#define ALERT_UNEXPECTED        10
#define ALERT_BAD_RECORD_MAC    20
#define ALERT_RECORD_OVERFLOW   22
#define ALERT_HANDSHAKE_FAILURE 40
#define ALERT_ILLEGAL_PARAMETER 47
#define ALERT_DECODE_ERROR      50
#define ALERT_DECRYPT_ERROR     51
#define ALERT_PROTOCOL_VERSION  70
#define ALERT_INTERNAL_ERROR    80

/* What the ClientHello must have offered */
#define CH_TLS13    0x01    /* supported_versions contains TLS 1.3 */
#define CH_CIPHER   0x02    /* TLS_CHACHA20_POLY1305_SHA256 */
#define CH_SHARE    0x04    /* an X25519 key share */
#define CH_SIGALG   0x08    /* ecdsa_secp256r1_sha256 */
#define CH_NULLCOMP 0x10    /* no compression */
#define CH_GROUP    0x20    /* X25519 among the supported groups */

#define CH_MAX_LEN  16384u  /* a ClientHello longer than this is refused */

enum { CH_HDR = 0, CH_VERSION, CH_RANDOM, CH_SID_LEN, CH_SID, CH_CS_LEN, CH_CS, CH_COMP_LEN,
       CH_COMP, CH_EXT_LEN, CH_EXT_HDR, CH_EXT_BODY, CH_DONE };

static void tls_advance(struct net *n, struct tls_conn *t);
static void tls_input(struct net *n, struct tls_conn *t);

/* The server a connection belongs to is the TCP listener's user pointer,
 * kept in the socket's event context: every connection of this module
 * belongs to the one server passed to tls_poll(), remembered here. */
static struct tls_server *g_server;

/* ------------------------------------------------------------------ */
/* Random numbers                                                      */
/* ------------------------------------------------------------------ */

/* HMAC-DRBG (NIST SP 800-90A) update step */
static void drbg_update(struct tls_server *s, const uint8_t *in, size_t len) {
    static const uint8_t zero = 0, one = 1;
    struct hmac_sha256 h;

    for (int round = 0; round < 2; round++) {
        hmac_init(&h, s->drbg_k, 32);
        hmac_update(&h, s->drbg_v, 32);
        hmac_update(&h, round ? &one : &zero, 1);
        hmac_update(&h, in, len);
        hmac_final(&h, s->drbg_k);
        hmac_sha256(s->drbg_k, 32, s->drbg_v, 32, s->drbg_v);
        if (len == 0) {
            break;
        }
    }
}

/*
 * Random bytes. The generator starts from the device's seed and, each
 * time it is asked, stirs in what the stack has gathered since: the time,
 * a counter, and the stack's own pool of event timings. The chip has no
 * hardware random number generator; see the README on what that means.
 */
static void tls_random(struct net *n, struct tls_server *s, uint8_t *out, size_t len) {
    uint8_t fresh[4 * 6];

    wr32(fresh, n->now_ms);
    wr32(fresh + 4, ++s->drbg_count);
    wr32(fresh + 8, n->pool[0]);
    wr32(fresh + 12, n->pool[1]);
    wr32(fresh + 16, n->secret[0]);
    wr32(fresh + 20, n->secret[1]);
    drbg_update(s, fresh, sizeof(fresh));

    while (len) {
        size_t take = len < 32 ? len : 32;
        hmac_sha256(s->drbg_k, 32, s->drbg_v, 32, s->drbg_v);
        memcpy(out, s->drbg_v, take);
        out += take;
        len -= take;
    }
    drbg_update(s, NULL, 0);
}

/* ------------------------------------------------------------------ */
/* Keys                                                                */
/* ------------------------------------------------------------------ */

static void transcript_hash(const struct tls_conn *t, uint8_t out[32]) {
    sha256_peek(&t->transcript, out);
}

/* Derive-Secret(secret, label, transcript so far) */
static void derive_secret(uint8_t out[32], const uint8_t secret[32], const char *label,
                          const struct tls_conn *t) {
    uint8_t hash[32];
    transcript_hash(t, hash);
    hkdf_expand_label(secret, label, hash, 32, out, 32);
}

static void traffic_keys(const uint8_t secret[32], uint8_t key[32], uint8_t iv[12]) {
    hkdf_expand_label(secret, "key", NULL, 0, key, 32);
    hkdf_expand_label(secret, "iv", NULL, 0, iv, 12);
}

/* verify_data of a Finished message: HMAC over the transcript so far */
static void finished_mac(const uint8_t base_secret[32], const struct tls_conn *t, uint8_t out[32]) {
    uint8_t key[32], hash[32];

    hkdf_expand_label(base_secret, "finished", NULL, 0, key, 32);
    transcript_hash(t, hash);
    hmac_sha256(key, 32, hash, 32, out);
    crypto_wipe(key, sizeof(key));
}

/* The per-record nonce: the IV with the record number XORed into its end */
static void record_nonce(uint8_t nonce[12], const uint8_t iv[12], uint32_t seq) {
    memcpy(nonce, iv, 12);
    nonce[8] ^= (uint8_t)(seq >> 24);
    nonce[9] ^= (uint8_t)(seq >> 16);
    nonce[10] ^= (uint8_t)(seq >> 8);
    nonce[11] ^= (uint8_t)seq;
}

/* ------------------------------------------------------------------ */
/* Sending records                                                     */
/* ------------------------------------------------------------------ */

/* Hand what is in the output buffer to TCP. Returns 1 when it is all gone. */
static int tls_flush(struct net *n, struct tls_conn *t) {
    if (t->tx_len) {
        t->tx_sent = (uint16_t)(t->tx_sent + tcp_send(n, t->sock, t->tx + t->tx_sent,
                                                      (uint16_t)(t->tx_len - t->tx_sent)));
        if (t->tx_sent < t->tx_len) {
            return 0;
        }
        t->tx_len = t->tx_sent = 0;
    }
    return 1;
}

/*
 * Turn the len bytes at t->tx + 5 into a record of the given content type
 * and start sending it. Protected if the write keys are on. The output
 * buffer must be free.
 */
static void tls_put_record(struct net *n, struct tls_conn *t, uint8_t type, uint16_t len) {
    uint8_t *rec = t->tx;

    if (t->wr_enc) {
        uint8_t nonce[12];
        uint16_t inner = (uint16_t)(len + 1);       /* the content and its real type */

        rec[5 + len] = type;
        rec[0] = REC_APPDATA;
        rec[1] = 3;
        rec[2] = 3;
        wr16(rec + 3, (uint16_t)(inner + 16));
        record_nonce(nonce, t->wr_iv, t->wr_seq++);
        aead_seal(t->wr_key, nonce, rec, 5, rec + 5, rec + 5, inner, rec + 5 + inner);
        t->tx_len = (uint16_t)(5 + inner + 16);
    } else {
        rec[0] = type;
        rec[1] = 3;
        rec[2] = 3;
        wr16(rec + 3, len);
        t->tx_len = (uint16_t)(5 + len);
    }
    t->tx_sent = 0;
    tls_flush(n, t);
}

/* ------------------------------------------------------------------ */
/* Throttling                                                          */
/* ------------------------------------------------------------------ */

/*
 * A handshake costs this server a third of a second of calculation and
 * the client next to nothing, and only one connection is served at a
 * time. So an address whose handshake did not complete, for whatever
 * reason, is made to wait before its next connection is taken: a second,
 * then two, four, and so on up to about a minute. A completed handshake
 * clears its record, and so does two minutes of quiet.
 *
 * The same scheme as for wrong passwords in http.c, including what
 * happens when the table of addresses is full: then somebody is using
 * many addresses, and everybody not in the table waits a second as well.
 *
 * What it does not do: an address can be given a bad record by somebody
 * else on the same network who uses that address; and a flood of
 * connections that are not taken still has to be turned away one by one.
 */
#define SLOW_WAIT_MS    1000u   /* after the first unfinished handshake; doubles */
#define SLOW_WAIT_MAX   6       /* ... up to 1000 << 6 = 64 s */
#define SLOW_FORGET_MS  120000u

#if NET_TLS_THROTTLE_TRACK > 0
static struct tls_slow *slow_find(struct tls_server *s, ip4_t ip) {
    for (int i = 0; i < NET_TLS_THROTTLE_TRACK; i++) {
        if (s->slow[i].ip == ip && ip != IP4_ANY) {
            return &s->slow[i];
        }
    }
    return NULL;
}

/* A handshake from ip ended without completing */
static void slow_failure(struct net *n, struct tls_server *s, ip4_t ip) {
    struct tls_slow *t = slow_find(s, ip);

    if (s->throttle_off || ip == IP4_ANY) {
        return;
    }
    if (!t) {
        /* a free place, else that of the address whose wait ends first */
        t = &s->slow[0];
        for (int i = 0; i < NET_TLS_THROTTLE_TRACK; i++) {
            struct tls_slow *c = &s->slow[i];
            if (c->ip == IP4_ANY) {
                t = c;
                break;
            }
            if ((int32_t)(c->until_ms - t->until_ms) < 0) {
                t = c;
            }
        }
        if (t->ip != IP4_ANY) {
            s->others_until_ms = n->now_ms + SLOW_WAIT_MS;
            s->others_wait = 1;
        }
        t->ip = ip;
        t->fails = 0;
    }
    if (t->fails <= SLOW_WAIT_MAX) {
        t->fails++;
    }
    t->until_ms = n->now_ms + (SLOW_WAIT_MS << (t->fails - 1));
}

/* A handshake from ip completed */
static void slow_success(struct tls_server *s, ip4_t ip) {
    struct tls_slow *t = slow_find(s, ip);

    if (t) {
        t->ip = IP4_ANY;
        t->fails = 0;
    }
}

/* 1 if a connection from ip is not to be taken yet */
static int slow_blocked(struct net *n, struct tls_server *s, ip4_t ip) {
    struct tls_slow *t = slow_find(s, ip);

    if (s->throttle_off) {
        return 0;
    }
    if (t) {
        return (int32_t)(n->now_ms - t->until_ms) < 0;
    }
    if (s->others_wait) {
        if ((int32_t)(n->now_ms - s->others_until_ms) < 0) {
            return 1;
        }
        s->others_wait = 0;
    }
    return 0;
}

/* Addresses that have kept quiet long enough start afresh */
static void slow_forget(struct net *n, struct tls_server *s) {
    for (int i = 0; i < NET_TLS_THROTTLE_TRACK; i++) {
        struct tls_slow *t = &s->slow[i];
        if (t->ip != IP4_ANY && (int32_t)(n->now_ms - t->until_ms) >= (int32_t)SLOW_FORGET_MS) {
            t->ip = IP4_ANY;
            t->fails = 0;
        }
    }
}
#else
static void slow_failure(struct net *n, struct tls_server *s, ip4_t ip) { (void)n; (void)s; (void)ip; }
static void slow_success(struct tls_server *s, ip4_t ip) { (void)s; (void)ip; }
static int slow_blocked(struct net *n, struct tls_server *s, ip4_t ip) { (void)n; (void)s; (void)ip; return 0; }
static void slow_forget(struct net *n, struct tls_server *s) { (void)n; (void)s; }
#endif

void tls_set_throttle(struct tls_server *s, int on) {
    if (s) {
        s->throttle_off = !on;
    }
}

static void tls_free(struct tls_conn *t) {
    crypto_wipe(t, sizeof(*t));         /* keys and all; state becomes TS_FREE */
}

/* Tell the application, if it knows of this connection, and let go of it */
static void tls_drop(struct net *n, struct tls_conn *t, int abort_tcp) {
    struct tls_server *s = g_server;
    struct tcp_sock *sock = t->sock;
    int known = t->state == TS_OPEN;
    void *user = t->user;

    if (sock) {
        sock->user = NULL;
        if (abort_tcp) {
            tcp_abort(n, sock);
        } else {
            tcp_close(n, sock);
        }
    }
    if (!known) {
        slow_failure(n, s, t->peer_ip);     /* a handshake that did not complete */
    }
    if (known && s->event) {
        /* the application gets a last look at its pointer before the slot is wiped */
        t->sock = NULL;
        t->user = user;
        s->event(n, t, TLS_EV_CLOSED);
    }
    tls_free(t);
}

/* A fatal error: say why, if that is possible right now, and close */
static void tls_fail(struct net *n, struct tls_conn *t, uint8_t alert) {
    struct tls_server *s = g_server;

    if (t->state != TS_OPEN) {
        s->failed++;
    }
    if (alert == ALERT_BAD_RECORD_MAC) {
        s->bad_records++;
    }
    if (t->tx_len == 0 && t->sock) {
        t->tx[5] = 2;                   /* fatal */
        t->tx[6] = alert;
        tls_put_record(n, t, REC_ALERT, 2);
    }
    tls_drop(n, t, 0);
}

/* ------------------------------------------------------------------ */
/* ClientHello                                                         */
/* ------------------------------------------------------------------ */

/*
 * Take one byte of the ClientHello. It is not stored: what matters is
 * noted as it goes by (a ClientHello is 1.7 kB these days, most of it a
 * post-quantum key share that is of no use here).
 * Returns 0 to go on, 1 when the message is complete, or -alert.
 */
static int ch_byte(struct tls_conn *t, uint8_t b) {
    if (t->ch.st != CH_HDR) {
        if (t->ch.msg_left == 0) {
            return -ALERT_DECODE_ERROR;
        }
        t->ch.msg_left--;
    }

    switch (t->ch.st) {
        case CH_HDR:
            t->ch.acc[t->ch.n++] = b;
            if (t->ch.n == 4) {
                uint32_t len = ((uint32_t)t->ch.acc[1] << 16) | ((uint32_t)t->ch.acc[2] << 8) | t->ch.acc[3];
                if (t->ch.acc[0] != HS_CLIENT_HELLO) {
                    return -ALERT_UNEXPECTED;
                }
                if (len < 2 + 32 + 1 + 2 + 2 + 1 + 1 || len > CH_MAX_LEN) {
                    return -ALERT_DECODE_ERROR;
                }
                t->ch.msg_left = len;
                t->ch.st = CH_VERSION;
                t->ch.n = 0;
            }
            return 0;

        case CH_VERSION:
            if (++t->ch.n == 2) {
                t->ch.st = CH_RANDOM;
                t->ch.run = 32;
            }
            break;

        case CH_RANDOM:
            if (--t->ch.run == 0) {
                t->ch.st = CH_SID_LEN;
            }
            break;

        case CH_SID_LEN:
            if (b > 32) {
                return -ALERT_DECODE_ERROR;
            }
            t->session_id_len = b;
            t->ch.run = b;
            t->ch.n = 0;
            t->ch.st = b ? CH_SID : CH_CS_LEN;
            break;

        case CH_SID:
            t->session_id[t->session_id_len - t->ch.run] = b;
            if (--t->ch.run == 0) {
                t->ch.st = CH_CS_LEN;
                t->ch.n = 0;
            }
            break;

        case CH_CS_LEN:
            t->ch.acc[t->ch.n++] = b;
            if (t->ch.n == 2) {
                t->ch.run = rd16(t->ch.acc);
                if (t->ch.run < 2 || (t->ch.run & 1)) {
                    return -ALERT_DECODE_ERROR;
                }
                t->ch.st = CH_CS;
                t->ch.n = 0;
            }
            break;

        case CH_CS:
            t->ch.acc[t->ch.n++] = b;
            if (t->ch.n == 2) {
                if (t->ch.acc[0] == 0x13 && t->ch.acc[1] == 0x03) {
                    t->ch.flags |= CH_CIPHER;
                }
                t->ch.n = 0;
                t->ch.run = (uint16_t)(t->ch.run - 2);
                if (t->ch.run == 0) {
                    t->ch.st = CH_COMP_LEN;
                }
            }
            break;

        case CH_COMP_LEN:
            if (b == 0) {
                return -ALERT_DECODE_ERROR;
            }
            t->ch.run = b;
            t->ch.st = CH_COMP;
            break;

        case CH_COMP:
            if (b == 0) {
                t->ch.flags |= CH_NULLCOMP;
            }
            if (--t->ch.run == 0) {
                t->ch.st = CH_EXT_LEN;
                t->ch.n = 0;
            }
            break;

        case CH_EXT_LEN:
            t->ch.acc[t->ch.n++] = b;
            if (t->ch.n == 2) {
                t->ch.ext_left = rd16(t->ch.acc);
                if (t->ch.ext_left != t->ch.msg_left) {
                    return -ALERT_DECODE_ERROR;
                }
                t->ch.st = t->ch.ext_left ? CH_EXT_HDR : CH_DONE;
                t->ch.n = 0;
            }
            break;

        case CH_EXT_HDR:
            t->ch.acc[t->ch.n++] = b;
            if (t->ch.n == 4) {
                t->ch.ext_type = rd16(t->ch.acc);
                t->ch.body_left = rd16(t->ch.acc + 2);
                if ((uint32_t)t->ch.body_left + 4u > t->ch.ext_left) {
                    return -ALERT_DECODE_ERROR;
                }
                t->ch.ext_left = (uint16_t)(t->ch.ext_left - 4 - t->ch.body_left);
                t->ch.sub = 0;
                t->ch.n = 0;
                t->ch.st = t->ch.body_left ? CH_EXT_BODY : (t->ch.ext_left ? CH_EXT_HDR : CH_DONE);
            }
            break;

        case CH_EXT_BODY:
            switch (t->ch.ext_type) {
                case 43:    /* supported_versions: a length byte, then versions */
                    if (t->ch.sub == 0) {
                        t->ch.sub = 1;
                    } else {
                        t->ch.acc[t->ch.n++] = b;
                        if (t->ch.n == 2) {
                            if (t->ch.acc[0] == 3 && t->ch.acc[1] == 4) {
                                t->ch.flags |= CH_TLS13;
                            }
                            t->ch.n = 0;
                        }
                    }
                    break;

                case 13:    /* signature_algorithms */
                case 10:    /* supported_groups: two length bytes, then pairs */
                    if (t->ch.sub < 2) {
                        t->ch.sub++;
                    } else {
                        t->ch.acc[t->ch.n++] = b;
                        if (t->ch.n == 2) {
                            if (t->ch.ext_type == 13 && t->ch.acc[0] == 4 && t->ch.acc[1] == 3) {
                                t->ch.flags |= CH_SIGALG;
                            }
                            if (t->ch.ext_type == 10 && t->ch.acc[0] == 0 && t->ch.acc[1] == 0x1d) {
                                t->ch.flags |= CH_GROUP;
                            }
                            t->ch.n = 0;
                        }
                    }
                    break;

                case 51:    /* key_share: two length bytes, then (group, length, key) entries */
                    if (t->ch.sub < 2) {
                        t->ch.sub++;
                    } else if (t->ch.sub == 2) {
                        t->ch.acc[t->ch.n++] = b;
                        if (t->ch.n == 4) {
                            t->ch.group = rd16(t->ch.acc);
                            t->ch.run = rd16(t->ch.acc + 2);
                            t->ch.n = 0;
                            t->ch.share_ok = (uint8_t)(t->ch.group == 0x001d && t->ch.run == 32 &&
                                                       !(t->ch.flags & CH_SHARE));
                            if (t->ch.run) {
                                t->ch.sub = 3;
                            }
                        }
                    } else {
                        if (t->ch.share_ok) {
                            t->peer_share[32 - t->ch.run] = b;
                        }
                        if (--t->ch.run == 0) {
                            if (t->ch.share_ok) {
                                t->ch.flags |= CH_SHARE;
                            }
                            t->ch.sub = 2;
                        }
                    }
                    break;

                default:
                    break;      /* of no interest */
            }
            if (--t->ch.body_left == 0) {
                /* an entry or key cut off by the end of its extension is malformed */
                if (t->ch.n != 0 || (t->ch.ext_type == 51 && t->ch.sub == 3)) {
                    return -ALERT_DECODE_ERROR;
                }
                t->ch.st = t->ch.ext_left ? CH_EXT_HDR : CH_DONE;
            }
            break;

        default:
            return -ALERT_DECODE_ERROR;
    }

    if (t->ch.msg_left == 0) {
        /* The message is over. It may stop after the compression methods
         * (no extensions: a client older than TLS 1.3), else it must have
         * ended exactly with its last extension. */
        if (t->ch.st == CH_DONE || (t->ch.st == CH_EXT_LEN && t->ch.n == 0)) {
            return 1;
        }
        return -ALERT_DECODE_ERROR;
    }
    return 0;
}

/* The ClientHello is in: decide whether we can talk to this client */
static void tls_client_hello_done(struct net *n, struct tls_conn *t) {
    struct tls_server *s = g_server;
    uint8_t f = t->ch.flags;

    if (!(f & CH_TLS13)) {
        tls_fail(n, t, ALERT_PROTOCOL_VERSION);     /* TLS 1.2 or older only */
        return;
    }
    if (!(f & CH_NULLCOMP)) {
        tls_fail(n, t, ALERT_ILLEGAL_PARAMETER);
        return;
    }
    if (!(f & CH_CIPHER) || !(f & CH_SIGALG) || !(f & CH_SHARE)) {
        /* nothing in common; or X25519 only "supported" without a key
         * share, which would need a HelloRetryRequest (not implemented) */
        tls_fail(n, t, ALERT_HANDSHAKE_FAILURE);
        return;
    }
    (void)s;
    t->state = TS_KEYGEN;
    tls_advance(n, t);
}

/* ------------------------------------------------------------------ */
/* The server's side of the handshake                                  */
/* ------------------------------------------------------------------ */

static void hs_header(uint8_t *p, uint8_t type, uint32_t len) {
    p[0] = type;
    p[1] = (uint8_t)(len >> 16);
    p[2] = (uint8_t)(len >> 8);
    p[3] = (uint8_t)len;
}

/* Send the len bytes of handshake message at t->tx + 5, and add them to the transcript */
static void tls_put_handshake(struct net *n, struct tls_conn *t, uint16_t len) {
    sha256_update(&t->transcript, t->tx + 5, len);
    tls_put_record(n, t, REC_HANDSHAKE, len);
}

/* A DER INTEGER from 32 big-endian bytes. Returns its length. */
static uint8_t der_integer(uint8_t *out, const uint8_t v[32]) {
    uint8_t skip = 0;

    while (skip < 31 && v[skip] == 0) {
        skip++;
    }
    uint8_t pad = (uint8_t)(v[skip] >> 7);          /* keep it positive */
    uint8_t len = (uint8_t)(32 - skip + pad);
    out[0] = 0x02;
    out[1] = len;
    out[2] = 0;
    memcpy(out + 2 + pad, v + skip, 32u - skip);
    return (uint8_t)(2 + len);
}

/* Do what can be done now: send the next piece of our flight, or begin
 * the next calculation. Called whenever something may have changed. */
static void tls_advance(struct net *n, struct tls_conn *t) {
    struct tls_server *s = g_server;
    uint8_t *m = t->tx + 5;

    for (;;) {
        if (t->state == TS_FREE || !tls_flush(n, t)) {
            return;                     /* the previous record is still going out */
        }

        switch (t->state) {
            case TS_KEYGEN:
                if (s->next_state != 2) {
                    return;             /* tls_poll() is making the key pair */
                }
                /* take the key pair made ahead of time, and start on the shared secret */
                x25519_begin(&t->job.x, s->next_priv, t->peer_share);
                memcpy(t->our_share, s->next_pub, 32);
                crypto_wipe(s->next_priv, 32);
                s->next_state = 0;
                t->state = TS_SHARED;
                return;

            case TS_SHARED:
            case TS_SIGN:
                return;                 /* tls_poll() is calculating */

            case TS_SEND_SH: {
                uint16_t len = (uint16_t)(4 + 2 + 32 + 1 + t->session_id_len + 2 + 1 + 2 + 6 + 40);
                uint8_t *p = m;

                hs_header(p, HS_SERVER_HELLO, (uint32_t)len - 4);
                p += 4;
                *p++ = 3; *p++ = 3;                         /* legacy_version: TLS 1.2 */
                tls_random(n, s, p, 32);
                p += 32;
                *p++ = t->session_id_len;                   /* echoed */
                memcpy(p, t->session_id, t->session_id_len);
                p += t->session_id_len;
                *p++ = 0x13; *p++ = 0x03;                   /* TLS_CHACHA20_POLY1305_SHA256 */
                *p++ = 0;                                   /* no compression */
                wr16(p, 46); p += 2;                        /* extensions */
                wr16(p, 43); wr16(p + 2, 2); p[4] = 3; p[5] = 4; p += 6;        /* this is TLS 1.3 */
                wr16(p, 51); wr16(p + 2, 36); wr16(p + 4, 0x001d); wr16(p + 6, 32); p += 8;
                memcpy(p, t->our_share, 32);
                tls_put_handshake(n, t, len);

                /* Both sides can now compute the handshake keys (section 7.1) */
                uint8_t early[32], derived[32], empty[32], zeros[32];
                sha256(NULL, 0, empty);
                memset(zeros, 0, sizeof(zeros));
                hkdf_extract(NULL, 0, zeros, 32, early);    /* no pre-shared key: zeros */
                hkdf_expand_label(early, "derived", empty, 32, derived, 32);
                hkdf_extract(derived, 32, t->secret, 32, t->secret);    /* t->secret held the X25519 result */
                derive_secret(t->c_secret, t->secret, "c hs traffic", t);
                derive_secret(t->s_secret, t->secret, "s hs traffic", t);
                traffic_keys(t->c_secret, t->rd_key, t->rd_iv);
                traffic_keys(t->s_secret, t->wr_key, t->wr_iv);
                t->rd_seq = t->wr_seq = 0;
                crypto_wipe(early, sizeof(early));
                crypto_wipe(derived, sizeof(derived));
                t->state = t->session_id_len ? TS_SEND_CCS : TS_SEND_EE;
                break;
            }

            case TS_SEND_CCS:
                /* A dummy message that makes old network equipment take
                 * this for TLS 1.2 (RFC 8446, appendix D.4) */
                m[0] = 1;
                tls_put_record(n, t, REC_CCS, 1);
                t->state = TS_SEND_EE;
                break;

            case TS_SEND_EE:
                t->wr_enc = 1;
                hs_header(m, HS_ENCRYPTED_EXTENSIONS, 2);
                m[4] = 0; m[5] = 0;                         /* none */
                tls_put_handshake(n, t, 6);
                t->state = TS_SEND_CERT;
                break;

            case TS_SEND_CERT: {
                uint16_t cl = s->id->cert_len;
                uint8_t *p = m;

                hs_header(p, HS_CERTIFICATE, (uint32_t)cl + 9);
                p += 4;
                *p++ = 0;                                   /* request context: none */
                *p++ = 0; wr16(p, (uint16_t)(cl + 5)); p += 2;      /* the list */
                *p++ = 0; wr16(p, cl); p += 2;              /* one certificate */
                memcpy(p, s->id->cert, cl);
                p += cl;
                *p++ = 0; *p++ = 0;                         /* no extensions */
                tls_put_handshake(n, t, (uint16_t)(p - m));

                /* What is signed: 64 spaces, a context string, a zero byte
                 * and the hash of everything so far (section 4.4.3) */
                struct sha256 h;
                uint8_t pad[64], hash[32];
                memset(pad, 0x20, sizeof(pad));
                transcript_hash(t, hash);
                sha256_init(&h);
                sha256_update(&h, pad, 64);
                sha256_update(&h, "TLS 1.3, server CertificateVerify", 34);    /* with its final zero */
                sha256_update(&h, hash, 32);
                sha256_final(&h, hash);
                if (ecdsa_p256_begin(&t->job.e, s->id->key, hash) != 0) {
                    tls_fail(n, t, ALERT_INTERNAL_ERROR);
                    return;
                }
                t->state = TS_SIGN;
                return;
            }

            case TS_SEND_CV: {
                /* t->rx holds r and s (the receive buffer is idle during our flight) */
                uint8_t *p = m + 4;
                uint8_t rl, sl;

                wr16(p, 0x0403); p += 2;                    /* ecdsa_secp256r1_sha256 */
                uint8_t *sig = p + 2;
                rl = der_integer(sig + 2, t->rx);
                sl = der_integer(sig + 2 + rl, t->rx + 32);
                sig[0] = 0x30;
                sig[1] = (uint8_t)(rl + sl);
                wr16(p, (uint16_t)(2 + rl + sl));
                p = sig + 2 + rl + sl;
                hs_header(m, HS_CERTIFICATE_VERIFY, (uint32_t)(p - m) - 4);
                tls_put_handshake(n, t, (uint16_t)(p - m));
                t->state = TS_SEND_FIN;
                break;
            }

            case TS_SEND_FIN: {
                uint8_t derived[32], empty[32], zeros[32];

                hs_header(m, HS_FINISHED, 32);
                finished_mac(t->s_secret, t, m + 4);
                tls_put_handshake(n, t, 36);

                /* The application keys: ours take effect now, the client's
                 * when its Finished has come */
                sha256(NULL, 0, empty);
                memset(zeros, 0, sizeof(zeros));
                hkdf_expand_label(t->secret, "derived", empty, 32, derived, 32);
                hkdf_extract(derived, 32, zeros, 32, t->secret);        /* the master secret */
                /* the client's Finished is checked against the transcript up
                 * to here, and under its handshake secret: keep both */
                uint8_t c_ap[32];
                derive_secret(c_ap, t->secret, "c ap traffic", t);
                derive_secret(t->s_secret, t->secret, "s ap traffic", t);
                finished_mac(t->c_secret, t, t->expect_fin);
                memcpy(t->c_secret, c_ap, 32);              /* its next secret, held until then */
                traffic_keys(t->s_secret, t->wr_key, t->wr_iv);
                t->wr_seq = 0;
                crypto_wipe(derived, sizeof(derived));
                crypto_wipe(c_ap, sizeof(c_ap));
                t->state = TS_WAIT_FIN;
                break;
            }

            case TS_WAIT_FIN:
                tls_input(n, t);
                return;

            default:
                return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Receiving records                                                   */
/* ------------------------------------------------------------------ */

/* A complete protected record is in t->rx (rx_need bytes). Returns 0 to
 * go on reading, 1 if the connection is gone. */
static int tls_record(struct net *n, struct tls_conn *t) {
    struct tls_server *s = g_server;
    uint8_t nonce[12];
    uint16_t len = (uint16_t)(t->rx_need - 16);

    record_nonce(nonce, t->rd_iv, t->rd_seq++);
    if (aead_open(t->rd_key, nonce, t->rx_hdr, 5, t->rx, t->rx, len, t->rx + len) != 0) {
        tls_fail(n, t, ALERT_BAD_RECORD_MAC);
        return 1;
    }
    /* the real content type is the last byte that is not zero padding */
    while (len > 0 && t->rx[len - 1] == 0) {
        len--;
    }
    if (len == 0) {
        tls_fail(n, t, ALERT_UNEXPECTED);
        return 1;
    }
    uint8_t type = t->rx[--len];

    if (type == REC_ALERT) {
        s->alerts_rx++;
        if (len == 2 && t->rx[1] == ALERT_CLOSE_NOTIFY && t->tx_len == 0) {
            /* the client is done: say goodbye too */
            t->tx[5] = 1;
            t->tx[6] = ALERT_CLOSE_NOTIFY;
            tls_put_record(n, t, REC_ALERT, 2);
        }
        tls_drop(n, t, 0);
        return 1;
    }

    if (type == REC_APPDATA) {
        /* The application is told from tls_poll(), not from here: this
         * runs deep inside the receive path, and what the application
         * does next (parse, answer, encrypt, send) needs stack of its own */
        t->rx_off = 0;
        t->rx_len = len;
        t->rx_due = len != 0;
        return 0;
    }

    if (type == REC_HANDSHAKE && t->state == TS_OPEN) {
        /* after the handshake only a KeyUpdate may come: new keys for the
         * client's direction, and for ours if it asks */
        if (len == 5 && t->rx[0] == HS_KEY_UPDATE && t->rx[1] == 0 && t->rx[2] == 0 && t->rx[3] == 1 &&
            t->rx[4] <= 1) {
            hkdf_expand_label(t->c_secret, "traffic upd", NULL, 0, t->c_secret, 32);
            traffic_keys(t->c_secret, t->rd_key, t->rd_iv);
            t->rd_seq = 0;
            if (t->rx[4] == 1) {
                if (t->tx_len != 0) {
                    tls_fail(n, t, ALERT_INTERNAL_ERROR);   /* cannot answer just now */
                    return 1;
                }
                hs_header(t->tx + 5, HS_KEY_UPDATE, 1);
                t->tx[5 + 4] = 0;
                tls_put_record(n, t, REC_HANDSHAKE, 5);
                hkdf_expand_label(t->s_secret, "traffic upd", NULL, 0, t->s_secret, 32);
                traffic_keys(t->s_secret, t->wr_key, t->wr_iv);
                t->wr_seq = 0;
            }
            return 0;
        }
    }
    tls_fail(n, t, ALERT_UNEXPECTED);
    return 1;
}

/* Take what TCP has */
static void tls_input(struct net *n, struct tls_conn *t) {
    struct tls_server *s = g_server;

    while (t->state != TS_FREE && t->sock && tcp_rx_available(t->sock)) {
        /* Nothing is read while we are calculating or sending our flight,
         * nor while decrypted data waits for the application */
        if ((t->state != TS_WAIT_CH && t->state != TS_WAIT_FIN && t->state != TS_OPEN) || t->rx_len) {
            return;
        }

        if (t->rx_hdr_n < 5) {
            t->rx_hdr_n = (uint8_t)(t->rx_hdr_n + tcp_recv(n, t->sock, t->rx_hdr + t->rx_hdr_n,
                                                             (uint16_t)(5 - t->rx_hdr_n)));
            if (t->rx_hdr_n < 5) {
                return;
            }
            t->rx_need = rd16(t->rx_hdr + 3);
            t->rx_have = 0;
            uint8_t type = t->rx_hdr[0];

            if (t->rx_hdr[1] != 3) {
                tls_fail(n, t, ALERT_PROTOCOL_VERSION);     /* not TLS at all, as likely as not */
                return;
            }
            if (t->state == TS_WAIT_CH) {
                if (type != REC_HANDSHAKE || t->rx_need == 0 || t->rx_need > 16384) {
                    tls_fail(n, t, type == REC_HANDSHAKE ? ALERT_RECORD_OVERFLOW : ALERT_UNEXPECTED);
                    return;
                }
            } else if (type == REC_CCS) {
                if (t->rx_need != 1 || t->state != TS_WAIT_FIN) {
                    tls_fail(n, t, ALERT_UNEXPECTED);
                    return;
                }
            } else if (type != REC_APPDATA) {
                tls_fail(n, t, ALERT_UNEXPECTED);           /* everything is encrypted by now */
                return;
            } else if (t->rx_need > NET_TLS_RX_MAX || t->rx_need < 17) {
                tls_fail(n, t, t->rx_need < 17 ? ALERT_DECODE_ERROR : ALERT_RECORD_OVERFLOW);
                return;
            }
        }

        if (t->state == TS_WAIT_CH) {
            /* ClientHello bytes: into the transcript and through the parser, not kept */
            uint8_t chunk[64];
            uint16_t want = (uint16_t)(t->rx_need - t->rx_have);
            uint16_t got = tcp_recv(n, t->sock, chunk, want < sizeof(chunk) ? want : (uint16_t)sizeof(chunk));
            int state = 0;

            if (got == 0) {
                return;
            }
            t->rx_have = (uint16_t)(t->rx_have + got);
            sha256_update(&t->transcript, chunk, got);
            for (uint16_t i = 0; i < got && state == 0; i++) {
                state = ch_byte(t, chunk[i]);
                if (state == 1 && (i + 1 != got || t->rx_have != t->rx_need)) {
                    state = -ALERT_UNEXPECTED;      /* something follows the ClientHello */
                }
            }
            if (t->rx_have == t->rx_need) {
                t->rx_hdr_n = 0;                    /* the next record may carry the rest */
            }
            if (state < 0) {
                tls_fail(n, t, (uint8_t)-state);
                return;
            }
            if (state == 1) {
                tls_client_hello_done(n, t);
                return;
            }
            continue;
        }

        /* the body of a record */
        uint8_t ccs = t->rx_hdr[0] == REC_CCS;
        t->rx_have = (uint16_t)(t->rx_have + tcp_recv(n, t->sock, t->rx + t->rx_have,
                                                       (uint16_t)(t->rx_need - t->rx_have)));
        if (t->rx_have < t->rx_need) {
            return;
        }
        t->rx_hdr_n = 0;

        if (ccs) {
            if (t->rx[0] != 1) {
                tls_fail(n, t, ALERT_UNEXPECTED);
                return;
            }
            continue;                   /* the dummy message of appendix D.4: ignored */
        }

        if (t->state == TS_WAIT_FIN) {
            /* decrypt, and it must be exactly the Finished we expect */
            uint8_t nonce[12];
            uint16_t len = (uint16_t)(t->rx_need - 16);

            record_nonce(nonce, t->rd_iv, t->rd_seq++);
            if (aead_open(t->rd_key, nonce, t->rx_hdr, 5, t->rx, t->rx, len, t->rx + len) != 0) {
                tls_fail(n, t, ALERT_BAD_RECORD_MAC);
                return;
            }
            while (len > 0 && t->rx[len - 1] == 0) {
                len--;
            }
            if (len == 3 && t->rx[2] == REC_ALERT) {
                s->alerts_rx++;
                s->failed++;
                tls_drop(n, t, 0);
                return;
            }
            if (len != 37 || t->rx[36] != REC_HANDSHAKE || t->rx[0] != HS_FINISHED || t->rx[1] != 0 ||
                t->rx[2] != 0 || t->rx[3] != 32) {
                tls_fail(n, t, ALERT_UNEXPECTED);
                return;
            }
            if (!crypto_equal(t->rx + 4, t->expect_fin, 32)) {
                tls_fail(n, t, ALERT_DECRYPT_ERROR);
                return;
            }
            /* The handshake is complete. The client now uses its application keys. */
            traffic_keys(t->c_secret, t->rd_key, t->rd_iv);
            t->rd_seq = 0;
            crypto_wipe(&t->job, sizeof(t->job));
            crypto_wipe(t->secret, sizeof(t->secret));
            t->state = TS_OPEN;
            slow_success(s, t->peer_ip);
            s->handshakes++;
            s->handshake_ms = n->now_ms - t->started_ms;
            if (s->event) {
                s->event(n, t, TLS_EV_OPEN);
            }
            continue;
        }

        if (tls_record(n, t)) {
            return;
        }
    }
}

/* ------------------------------------------------------------------ */
/* TCP events, timers, the long calculations                           */
/* ------------------------------------------------------------------ */

static void tls_tcp_event(struct net *n, struct tcp_sock *sock, enum tcp_event ev) {
    struct tls_server *s = g_server;
    struct tls_conn *t = sock->user;

    if (!s) {
        tcp_abort(n, sock);
        return;
    }
    if (ev == TCP_EV_CONNECTED) {
        t = NULL;
        /* an address that left handshakes unfinished waits its turn */
        if (slow_blocked(n, s, sock->rip)) {
            s->throttled++;
            sock->user = NULL;
            tcp_abort(n, sock);
            return;
        }
        /* only clients on our own subnet, as for the web server */
        if (!NET_TLS_LOCAL_ONLY || ((sock->rip ^ n->ip) & n->netmask) == 0) {
            for (int i = 0; i < NET_TLS_CONNS; i++) {
                if (s->conn[i].state == TS_FREE) {
                    t = &s->conn[i];
                    break;
                }
            }
        }
        if (!t) {
            s->refused++;
            sock->user = NULL;
            tcp_abort(n, sock);
            return;
        }
        memset(t, 0, sizeof(*t));
        t->state = TS_WAIT_CH;
        t->sock = sock;
        t->peer_ip = sock->rip;
        t->started_ms = n->now_ms;
        sha256_init(&t->transcript);
        sock->user = t;
        return;
    }
    if (!t || t->sock != sock || t->state == TS_FREE) {
        return;
    }
    switch (ev) {
        case TCP_EV_DATA:
            tls_input(n, t);
            break;

        case TCP_EV_SENT: {
            int was_busy = t->tx_len != 0;
            tls_advance(n, t);
            if (t->state == TS_OPEN && was_busy && t->tx_len == 0 && s->event) {
                s->event(n, t, TLS_EV_SENT);
            }
            break;
        }

        case TCP_EV_PEER_CLOSED:
        case TCP_EV_CLOSED:
            /* gone without a goodbye, or reset */
            if (t->state != TS_OPEN) {
                s->failed++;
            }
            if (ev == TCP_EV_CLOSED) {
                t->sock = NULL;
            }
            tls_drop(n, t, 0);
            break;

        default:
            break;
    }
}

void tls_poll(struct net *n, struct tls_server *s) {
    int worked = 0;

    if (s->port == 0) {
        return;
    }
    g_server = s;
    slow_forget(n, s);

    for (int i = 0; i < NET_TLS_CONNS; i++) {
        struct tls_conn *t = &s->conn[i];

        if (t->state == TS_FREE) {
            continue;
        }
        if (t->state != TS_OPEN && n->now_ms - t->started_ms >= NET_TLS_HANDSHAKE_TIMEOUT_MS) {
            s->timeouts++;
            s->failed++;
            tls_drop(n, t, 1);
            continue;
        }
        if (worked) {
            continue;                   /* one piece of calculation per call */
        }
        if (t->state == TS_SHARED) {
            worked = 1;
            if (x25519_step(&t->job.x)) {
                if (x25519_result(&t->job.x, t->secret) != 0) {
                    tls_fail(n, t, ALERT_ILLEGAL_PARAMETER);    /* a key share of small order */
                    continue;
                }
                t->state = TS_SEND_SH;
                tls_advance(n, t);
            }
        } else if (t->state == TS_SIGN) {
            int state = ecdsa_p256_step(&t->job.e);
            worked = 1;
            if (state < 0) {
                tls_fail(n, t, ALERT_INTERNAL_ERROR);
            } else if (state == 1) {
                ecdsa_p256_result(&t->job.e, t->rx, t->rx + 32);
                t->state = TS_SEND_CV;
                tls_advance(n, t);
            }
        } else if (t->state == TS_KEYGEN) {
            tls_advance(n, t);
        } else if (t->state == TS_OPEN && t->rx_due) {
            t->rx_due = 0;
            if (s->event) {
                s->event(n, t, TLS_EV_DATA);
            }
        } else if (t->state == TS_OPEN && t->rx_len == 0 && t->sock && tcp_rx_available(t->sock)) {
            tls_input(n, t);            /* the application has taken the last record: on to the next */
        }
    }

    /* Nothing more urgent: work on the next key-exchange key pair */
    if (!worked) {
        if (s->next_state == 0) {
            tls_random(n, s, s->next_priv, 32);
            x25519_begin(&s->next_job, s->next_priv, X25519_BASE);
            s->next_state = 1;
        } else if (s->next_state == 1 && x25519_step(&s->next_job)) {
            x25519_result(&s->next_job, s->next_pub);
            s->next_state = 2;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */
/* ------------------------------------------------------------------ */

void tls_add_entropy(struct tls_server *s, const uint8_t *data, size_t len) {
    if (s && s->port != 0 && data && len) {
        drbg_update(s, data, len);
    }
}

int tls_listen(struct net *n, struct tls_server *s, uint16_t port, const struct tls_identity *id,
               tls_event_fn event) {
    if (!s || s->port != 0 || port == 0 || !id || !id->cert || !id->key || !id->seed ||
        id->seed_len < 32 || (uint32_t)id->cert_len + 16u > NET_TLS_TX_MAX ||
        (g_server && g_server != s && g_server->port != 0)) {
        return -1;
    }
    if (tcp_listen(n, port, tls_tcp_event, NULL) != 0) {
        return -1;
    }
    memset(s, 0, sizeof(*s));
    s->port = port;
    s->id = id;
    s->event = event;
    memset(s->drbg_v, 0x01, 32);
    drbg_update(s, id->seed, id->seed_len);
    g_server = s;
    return 0;
}

uint16_t tls_send(struct net *n, struct tls_conn *t, const void *data, uint16_t len) {
    if (!t || t->state != TS_OPEN || len == 0 || !tls_flush(n, t)) {
        return 0;
    }
    if (len > NET_TLS_TX_MAX) {
        len = NET_TLS_TX_MAX;
    }
    memcpy(t->tx + 5, data, len);
    tls_put_record(n, t, REC_APPDATA, len);
    return len;
}

int tls_can_send(const struct tls_conn *t) {
    return t && t->state == TS_OPEN && t->tx_len == 0;
}

uint16_t tls_rx_available(const struct tls_conn *t) {
    return (t && t->state == TS_OPEN) ? t->rx_len : 0;
}

uint16_t tls_recv(struct net *n, struct tls_conn *t, void *buf, uint16_t max) {
    if (!t || t->state != TS_OPEN) {
        return 0;
    }
    uint16_t take = t->rx_len < max ? t->rx_len : max;
    memcpy(buf, t->rx + t->rx_off, take);
    t->rx_off = (uint16_t)(t->rx_off + take);
    t->rx_len = (uint16_t)(t->rx_len - take);
    (void)n;                            /* tls_poll() goes on to the next record */
    return take;
}

void tls_close(struct net *n, struct tls_conn *t) {
    if (!t || t->state == TS_FREE) {
        return;
    }
    if (t->state != TS_OPEN) {
        tls_abort(n, t);
        return;
    }
    t->rx_len = 0;
    if (tls_flush(n, t)) {
        t->tx[5] = 1;                   /* warning level */
        t->tx[6] = ALERT_CLOSE_NOTIFY;
        tls_put_record(n, t, REC_ALERT, 2);
    }
    /* let go of it: TCP delivers what is queued and then closes */
    struct tcp_sock *sock = t->sock;
    if (sock) {
        sock->user = NULL;
        if (t->tx_len == 0) {
            tcp_close(n, sock);
        } else {
            tcp_abort(n, sock);         /* the send buffer was full: nothing more to be done */
        }
    }
    tls_free(t);
}

void tls_abort(struct net *n, struct tls_conn *t) {
    if (!t || t->state == TS_FREE) {
        return;
    }
    if (t->sock) {
        t->sock->user = NULL;
        tcp_abort(n, t->sock);
    }
    tls_free(t);
}

int tls_busy(const struct tls_server *s) {
    if (s->port == 0) {
        return 0;
    }
    if (s->next_state != 2) {
        return 1;
    }
    for (int i = 0; i < NET_TLS_CONNS; i++) {
        uint8_t st = s->conn[i].state;
        if (st == TS_KEYGEN || st == TS_SHARED || st == TS_SIGN) {
            return 1;
        }
    }
    return 0;
}

ip4_t tls_peer(const struct tls_conn *t) {
    return (t && t->sock) ? t->sock->rip : IP4_ANY;
}
