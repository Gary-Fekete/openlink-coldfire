/*
 * DNS resolver (RFC 1034, RFC 1035): looks up the IPv4 address of a host
 * name by asking a recursive name server over UDP, follows CNAME aliases
 * in the answer, and remembers answers for as long as they are valid.
 *
 * Against forged answers from elsewhere on the network (RFC 5452) every
 * query has an unpredictable number and comes from an unpredictable port
 * of its own, and an answer is taken only if it comes from the server
 * asked, to that port, with that number and repeating the question.
 *
 * Not implemented: IPv6 addresses (AAAA), answers over TCP (a truncated
 * answer is a failure), more than one name server, search domains, EDNS,
 * DNSSEC, and remembering that a name does not exist.
 */
#include <string.h>
#include "net.h"

#if NET_DNS_QUERIES < 1 || NET_DNS_CACHE < 1 || NET_DNS_NAME_MAX < 16 || NET_DNS_NAME_MAX > 254
#error "NET_DNS_QUERIES and NET_DNS_CACHE must be at least 1, NET_DNS_NAME_MAX 16 to 254"
#endif

#define DNS_PORT            53
#define DNS_HDR_LEN         12

/* Header: ID, flags, and the four section counts */
#define DNS_ID              0
#define DNS_FLAGS           2
#define DNS_QDCOUNT         4
#define DNS_ANCOUNT         6

#define DNS_FLAG_QR         0x8000  /* this is a response */
#define DNS_FLAG_OPCODE     0x7800
#define DNS_FLAG_TC         0x0200  /* truncated */
#define DNS_FLAG_RD         0x0100  /* recursion desired */
#define DNS_FLAG_RCODE      0x000F

#define DNS_TYPE_A          1
#define DNS_TYPE_CNAME      5
#define DNS_CLASS_IN        1

#define DNS_MAX_JUMPS       16      /* compression pointers followed in one name */
#define DNS_MAX_LABELS      128     /* labels in one name */
#define DNS_MAX_ANSWERS     32      /* answer records looked at */

/* The first local port is chosen from the range for short-lived ports */
#define DNS_PORT_BASE       49152u
#define DNS_PORT_COUNT      16384u

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

/* ------------------------------------------------------------------ */
/* Names as text                                                       */
/* ------------------------------------------------------------------ */

/*
 * Check a host name and copy it in lower case, without a trailing dot.
 * Labels are 1 to 63 letters, digits, hyphens or underscores.
 * Returns the length, or 0 if the name is not acceptable.
 */
static uint16_t name_normalise(const char *in, char out[NET_DNS_NAME_MAX]) {
    uint16_t len = 0, label = 0;

    memset(out, 0, NET_DNS_NAME_MAX);
    if (!in) {
        return 0;
    }
    for (; *in; in++) {
        char c = lower(*in);
        if (c == '.') {
            if (label == 0) {
                return 0;               /* empty label */
            }
            if (in[1] == '\0') {
                break;                  /* a trailing dot is allowed */
            }
            label = 0;
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            if (++label > 63) {
                return 0;
            }
        } else {
            return 0;
        }
        if (len + 1 >= NET_DNS_NAME_MAX) {
            return 0;                   /* too long for our buffers */
        }
        out[len++] = c;
    }
    if (len == 0 || label == 0) {
        return 0;
    }
    out[len] = '\0';
    return len;
}

/*
 * An address written out, "a.b.c.d" in decimal.
 * Returns 1 and the address, 0 if the text is a name, -1 if it looks like
 * an address (its last part is a number) but is not a proper one.
 */
static int parse_literal(const char *s, ip4_t *addr) {
    const char *last = s;
    for (const char *p = s; *p; p++) {
        if (*p == '.') {
            last = p + 1;
        }
    }
    int numeric = *last != '\0';
    for (const char *p = last; *p; p++) {
        if (*p < '0' || *p > '9') {
            numeric = 0;
        }
    }
    if (!numeric) {
        return 0;
    }

    uint32_t value = 0;
    int parts = 0;
    while (parts < 4) {
        uint32_t part = 0;
        int digits = 0;
        while (*s >= '0' && *s <= '9') {
            part = part * 10u + (uint32_t)(*s - '0');
            if (++digits > 3 || part > 255) {
                return -1;
            }
            s++;
        }
        if (digits == 0) {
            return -1;
        }
        value = (value << 8) | part;
        parts++;
        if (*s == '.' && parts < 4) {
            s++;
        } else {
            break;
        }
    }
    if (parts != 4 || *s != '\0') {
        return -1;
    }
    *addr = value;
    return 1;
}

/* ------------------------------------------------------------------ */
/* Names inside a message                                              */
/* ------------------------------------------------------------------ */

/* Offset just after the name that starts at off, or 0 if it is malformed */
static uint16_t name_skip(const uint8_t *m, uint16_t len, uint16_t off) {
    uint32_t pos = off;
    for (int labels = 0; labels < DNS_MAX_LABELS && pos < len; labels++) {
        uint8_t c = m[pos];
        if (c == 0) {
            return (uint16_t)(pos + 1);
        }
        if ((c & 0xC0) == 0xC0) {
            return pos + 2 <= len ? (uint16_t)(pos + 2) : 0;    /* a pointer ends the name */
        }
        if (c & 0xC0) {
            return 0;                   /* reserved label types */
        }
        pos += 1u + c;
    }
    return 0;
}

/*
 * The label at *pos, following compression pointers. Returns its length
 * (0 for the end of the name) with *pos at its length byte, or -1 if the
 * name is malformed.
 */
static int label_at(const uint8_t *m, uint16_t len, uint32_t *pos, int *jumps) {
    for (;;) {
        if (*pos >= len) {
            return -1;
        }
        uint8_t c = m[*pos];
        if ((c & 0xC0) == 0xC0) {
            if (*pos + 1 >= len || ++*jumps > DNS_MAX_JUMPS) {
                return -1;
            }
            *pos = ((uint32_t)(c & 0x3F) << 8) | m[*pos + 1];
            continue;
        }
        if ((c & 0xC0) || *pos + 1u + c > len) {
            return -1;
        }
        return c;
    }
}

/* 1 if the names at offsets a and b are the same (letters compare without case) */
static int name_equal(const uint8_t *m, uint16_t len, uint16_t a, uint16_t b) {
    uint32_t pa = a, pb = b;
    int ja = 0, jb = 0;

    for (int labels = 0; labels < DNS_MAX_LABELS; labels++) {
        int la = label_at(m, len, &pa, &ja);
        int lb = label_at(m, len, &pb, &jb);
        if (la < 0 || lb < 0 || la != lb) {
            return 0;
        }
        if (la == 0) {
            return 1;
        }
        for (int i = 1; i <= la; i++) {
            if (lower((char)m[pa + (uint32_t)i]) != lower((char)m[pb + (uint32_t)i])) {
                return 0;
            }
        }
        pa += 1u + (uint32_t)la;
        pb += 1u + (uint32_t)lb;
    }
    return 0;
}

/* 1 if the name at off is the dotted, lower-case text */
static int name_is(const uint8_t *m, uint16_t len, uint16_t off, const char *text) {
    uint32_t pos = off;
    int jumps = 0;

    for (int labels = 0; labels < DNS_MAX_LABELS; labels++) {
        int l = label_at(m, len, &pos, &jumps);
        if (l < 0) {
            return 0;
        }
        if (l == 0) {
            return *text == '\0';
        }
        for (int i = 1; i <= l; i++) {
            if (*text == '\0' || *text == '.' || lower((char)m[pos + (uint32_t)i]) != *text) {
                return 0;
            }
            text++;
        }
        if (*text == '.') {
            text++;
            if (*text == '\0') {
                return 0;
            }
        } else if (*text != '\0') {
            return 0;
        }
        pos += 1u + (uint32_t)l;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Remembered answers                                                  */
/* ------------------------------------------------------------------ */

/* Names here are always in buffers of NET_DNS_NAME_MAX bytes filled up
 * with zeros (see name_normalise), so whole buffers can be compared. That
 * also keeps the stack to the four mem... routines of the C library. */
static struct dns_cache_entry *cache_find(struct net *n, const char *name) {
    for (int i = 0; i < NET_DNS_CACHE; i++) {
        struct dns_cache_entry *e = &n->dns.cache[i];
        if (e->addr != IP4_ANY && memcmp(e->name, name, NET_DNS_NAME_MAX) == 0) {
            return e;
        }
    }
    return NULL;
}

static void cache_store(struct net *n, const char *name, ip4_t addr, uint32_t ttl_s) {
    if (ttl_s == 0 || (ttl_s & 0x80000000u)) {
        return;                         /* not to be kept (RFC 2181: a "negative" time is zero) */
    }
    if (ttl_s > NET_DNS_TTL_MAX_S) {
        ttl_s = NET_DNS_TTL_MAX_S;
    }

    struct dns_cache_entry *e = cache_find(n, name);
    if (!e) {
        /* a free slot, else the entry that will run out first */
        e = &n->dns.cache[0];
        for (int i = 0; i < NET_DNS_CACHE; i++) {
            struct dns_cache_entry *c = &n->dns.cache[i];
            if (c->addr == IP4_ANY) {
                e = c;
                break;
            }
            if ((int32_t)(c->expires_ms - e->expires_ms) < 0) {
                e = c;
            }
        }
    }
    e->addr = addr;
    e->expires_ms = n->now_ms + ttl_s * 1000u;
    memcpy(e->name, name, NET_DNS_NAME_MAX);
}

void dns_flush(struct net *n) {
    for (int i = 0; i < NET_DNS_CACHE; i++) {
        n->dns.cache[i].addr = IP4_ANY;
    }
}

/* ------------------------------------------------------------------ */
/* Queries                                                             */
/* ------------------------------------------------------------------ */

static void dns_send(struct net *n, struct dns_query *q) {
    /* Build the message in place, where udp_send() wants its payload */
    uint8_t *m = ip4_payload(n) + UDP_HDR_LEN;
    uint8_t *p = m + DNS_HDR_LEN;

    memset(m, 0, DNS_HDR_LEN);
    wr16(m + DNS_ID, q->id);
    wr16(m + DNS_FLAGS, DNS_FLAG_RD);
    wr16(m + DNS_QDCOUNT, 1);

    /* The name as a sequence of labels, each with its length in front */
    const char *label = q->name;
    for (;;) {
        const char *end = label;
        while (*end && *end != '.') {
            end++;
        }
        *p++ = (uint8_t)(end - label);
        memcpy(p, label, (size_t)(end - label));
        p += end - label;
        if (!*end) {
            break;
        }
        label = end + 1;
    }
    *p++ = 0;
    wr16(p, DNS_TYPE_A);
    wr16(p + 2, DNS_CLASS_IN);
    p += 4;

    q->tries++;
    n->dns.sent++;
    /* If it cannot be sent now (no address, say), the timer tries again */
    udp_send(n, q->sock, q->server, DNS_PORT, m, (uint16_t)(p - m));
}

/* The look-up is over: free its slot and socket, then tell the application */
static void dns_finish(struct net *n, struct dns_query *q, ip4_t addr) {
    char name[NET_DNS_NAME_MAX];
    dns_result_fn done = q->done;
    void *user = q->user;

    memcpy(name, q->name, sizeof(name));
    udp_close(q->sock);
    q->sock = NULL;
    q->active = 0;

    if (addr != IP4_ANY) {
        n->dns.answered++;
    } else {
        n->dns.failed++;
    }
    if (done) {
        done(n, name, addr, user);
    }
}

/*
 * Find the address in a response whose header and question have been
 * checked. Starting from the name asked for, follow alias (CNAME) records
 * to an address (A) record. Records about other names are not believed.
 * Returns the address, or IP4_ANY.
 */
static ip4_t dns_answer(const uint8_t *m, uint16_t len, uint16_t answers_at, uint16_t count,
                        uint32_t *ttl) {
    uint16_t current = DNS_HDR_LEN;     /* the name in the question */
    uint32_t pos = answers_at;

    *ttl = 0xFFFFFFFFu;
    if (count > DNS_MAX_ANSWERS) {
        count = DNS_MAX_ANSWERS;
    }
    for (uint16_t i = 0; i < count; i++) {
        uint16_t owner = (uint16_t)pos;
        uint16_t fixed = name_skip(m, len, owner);
        if (fixed == 0 || (uint32_t)fixed + 10u > len) {
            return IP4_ANY;
        }
        uint16_t type = rd16(m + fixed);
        uint16_t class = rd16(m + fixed + 2);
        uint32_t rr_ttl = rd32(m + fixed + 4);
        uint16_t rdlen = rd16(m + fixed + 8);
        uint32_t rdata = (uint32_t)fixed + 10u;
        if (rdata + rdlen > len) {
            return IP4_ANY;
        }
        pos = rdata + rdlen;

        if (class != DNS_CLASS_IN || !name_equal(m, len, owner, current)) {
            continue;
        }
        if (rr_ttl & 0x80000000u) {
            rr_ttl = 0;
        }
        if (type == DNS_TYPE_A && rdlen == 4) {
            if (rr_ttl < *ttl) {
                *ttl = rr_ttl;
            }
            return rd32(m + rdata);
        }
        if (type == DNS_TYPE_CNAME) {
            /* The alias target must be a whole name inside its record */
            uint16_t after = name_skip(m, len, (uint16_t)rdata);
            if (after == 0 || after > rdata + rdlen) {
                return IP4_ANY;
            }
            if (rr_ttl < *ttl) {
                *ttl = rr_ttl;
            }
            current = (uint16_t)rdata;
        }
    }
    return IP4_ANY;
}

static void dns_recv(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                     const uint8_t *m, uint16_t len) {
    struct dns_query *q = s->user;

    /* Only the server we asked, answering this very query, is listened to */
    if (!q || !q->active || q->sock != s || src != q->server || sport != DNS_PORT ||
        len < DNS_HDR_LEN || rd16(m + DNS_ID) != q->id) {
        n->dns.ignored++;
        return;
    }
    uint16_t flags = rd16(m + DNS_FLAGS);
    if (!(flags & DNS_FLAG_QR) || (flags & DNS_FLAG_OPCODE) || rd16(m + DNS_QDCOUNT) != 1) {
        n->dns.ignored++;
        return;
    }
    /* It must repeat our question: this name, an address, class Internet */
    uint16_t qend = name_skip(m, len, DNS_HDR_LEN);
    if (qend == 0 || (uint32_t)qend + 4u > len || !name_is(m, qend, DNS_HDR_LEN, q->name) ||
        rd16(m + qend) != DNS_TYPE_A || rd16(m + qend + 2) != DNS_CLASS_IN) {
        n->dns.ignored++;
        return;
    }

    /* From here on it is the server's answer, good or bad */
    ip4_t addr = IP4_ANY;
    uint32_t ttl = 0;
    if ((flags & DNS_FLAG_RCODE) == 0 && !(flags & DNS_FLAG_TC)) {
        addr = dns_answer(m, len, (uint16_t)(qend + 4), rd16(m + DNS_ANCOUNT), &ttl);
    }
    if (addr != IP4_ANY) {
        cache_store(n, q->name, addr, ttl);
    }
    dns_finish(n, q, addr);
}

void dns_poll(struct net *n) {
    for (int i = 0; i < NET_DNS_QUERIES; i++) {
        struct dns_query *q = &n->dns.query[i];
        if (!q->active || (int32_t)(n->now_ms - q->retry_ms) < 0) {
            continue;
        }
        if (q->tries >= NET_DNS_TRIES) {
            n->dns.timeouts++;
            dns_finish(n, q, IP4_ANY);
        } else {
            /* wait twice as long after each further transmission */
            q->retry_ms = n->now_ms + (NET_DNS_TIMEOUT_MS << q->tries);
            dns_send(n, q);
        }
    }

    for (int i = 0; i < NET_DNS_CACHE; i++) {
        struct dns_cache_entry *e = &n->dns.cache[i];
        if (e->addr != IP4_ANY && (int32_t)(n->now_ms - e->expires_ms) >= 0) {
            e->addr = IP4_ANY;
        }
    }
}

/* ------------------------------------------------------------------ */
/* Interface                                                           */
/* ------------------------------------------------------------------ */

void dns_set_server(struct net *n, ip4_t server) {
    n->dns.server = server;
}

ip4_t dns_server(const struct net *n) {
    return n->dns.server != IP4_ANY ? n->dns.server : n->dhcp.dns;
}

int dns_resolve(struct net *n, const char *name, dns_result_fn done, void *user) {
    char clean[NET_DNS_NAME_MAX];
    ip4_t addr;

    if (name_normalise(name, clean) == 0) {
        return -1;
    }

    int literal = parse_literal(clean, &addr);
    if (literal < 0) {
        return -1;
    }
    if (literal > 0) {
        if (done) {
            done(n, clean, addr, user);
        }
        return 0;
    }

    struct dns_cache_entry *hit = cache_find(n, clean);
    if (hit && (int32_t)(n->now_ms - hit->expires_ms) < 0) {
        n->dns.cache_hits++;
        if (done) {
            done(n, clean, hit->addr, user);
        }
        return 0;
    }

    ip4_t server = dns_server(n);
    if (server == IP4_ANY) {
        return -1;
    }

    struct dns_query *q = NULL;
    for (int i = 0; i < NET_DNS_QUERIES; i++) {
        if (!n->dns.query[i].active) {
            q = &n->dns.query[i];
            break;
        }
    }
    if (!q) {
        return -1;
    }

    /* An unpredictable query number, and a socket on an unpredictable port */
    struct udp_sock *sock = NULL;
    uint32_t h = 0;
    for (int attempt = 0; attempt < 8 && !sock; attempt++) {
        h = net_keyed_hash(n, 0, n->now_ms, ++n->dns.seq, 0x444E5321u);
        sock = udp_bind(n, (uint16_t)(DNS_PORT_BASE + (h >> 16) % DNS_PORT_COUNT), dns_recv, q);
    }
    if (!sock) {
        return -1;
    }

    q->active = 1;
    q->tries = 0;
    q->id = (uint16_t)h;
    q->server = server;
    q->sock = sock;
    q->done = done;
    q->user = user;
    memcpy(q->name, clean, sizeof(q->name));
    q->retry_ms = n->now_ms + NET_DNS_TIMEOUT_MS;
    dns_send(n, q);
    return 0;
}
