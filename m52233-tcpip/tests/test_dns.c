/*
 * Host tests for the DNS resolver, against a simulated name server: the
 * query it sends, answers with addresses and aliases, the cache, time-outs,
 * answers that must be ignored (forgeries), and malformed answers.
 *
 * Built with AddressSanitizer and UndefinedBehaviorSanitizer (make test).
 */
#include "test_util.h"

static const mac_t MAC_US = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_SERVER = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};

#define IP_US       IP4(192, 168, 50, 2)
#define IP_SERVER   IP4(192, 168, 50, 53)
#define IP_OTHER    IP4(192, 168, 50, 66)
#define IP_MASK     IP4(255, 255, 255, 0)

static struct net g_net;
static struct capture g_cap;
static uint32_t g_now;

/* What the callback reported */
static int g_results;
static ip4_t g_addr;
static char g_name[NET_DNS_NAME_MAX];
static void *g_user;

static void on_result(struct net *n, const char *name, ip4_t addr, void *user) {
    (void)n;
    g_results++;
    g_addr = addr;
    g_user = user;
    snprintf(g_name, sizeof(g_name), "%s", name);
}

/* The simulated machines answer ARP, as live ones would */
static int g_arp_wanted;
static ip4_t g_arp_ip;

static int test_tx(void *drv, const uint8_t *frame, uint16_t len) {
    if (len >= ETH_HDR_LEN + 28 && rd16(frame + 12) == ETH_TYPE_ARP && rd16(frame + ETH_HDR_LEN + 6) == 1) {
        g_arp_wanted = 1;
        g_arp_ip = rd32(frame + ETH_HDR_LEN + 24);
    }
    return capture_tx(drv, frame, len);
}

static void answer_arp(void) {
    if (g_arp_wanted && g_net.ip != IP4_ANY) {
        uint8_t f[NET_FRAME_MAX];
        uint16_t n = build_arp(f, &MAC_US, &MAC_SERVER, 2, &MAC_SERVER, g_arp_ip, &MAC_US, g_net.ip);
        g_arp_wanted = 0;
        net_input(&g_net, f, n);
    }
    g_arp_wanted = 0;
}

static void advance(uint32_t ms) {
    while (ms) {
        uint32_t step = ms > 100 ? 100 : ms;
        g_now += step;
        ms -= step;
        net_poll(&g_net, g_now);
        answer_arp();
    }
}

static void fresh(void) {
    capture_reset(&g_cap);
    g_now = 1000;
    g_results = 0;
    g_addr = 0;
    g_name[0] = 0;
    g_user = NULL;
    g_arp_wanted = 0;
    net_init(&g_net, &MAC_US, test_tx, &g_cap);
    net_set_ip4(&g_net, IP_US, IP_MASK, IP4_ANY);
    dns_set_server(&g_net, IP_SERVER);
    net_poll(&g_net, g_now);
    /* learn the server's MAC address */
    uint8_t f[NET_FRAME_MAX];
    uint16_t n = build_arp(f, &MAC_BCAST, &MAC_SERVER, 1, &MAC_SERVER, IP_SERVER, &MAC_US, IP_US);
    net_input(&g_net, f, n);
    capture_reset(&g_cap);
}

static int sockets_in_use(void) {
    int used = 0;
    for (int i = 0; i < NET_UDP_SOCKETS; i++) used += g_net.udp[i].port != 0;
    return used;
}

/* ------------------------------------------------------------------ */
/* What the resolver sent, parsed independently of the stack           */
/* ------------------------------------------------------------------ */

struct query {
    int found;
    ip4_t ip_src, ip_dst;
    uint16_t sport, dport;
    int cksum_ok;
    uint16_t id, flags, qd, an, ns, ar;
    uint16_t len;               /* of the DNS message */
    uint8_t question[300];      /* name, type and class as sent */
    uint16_t question_len;
    char name[300];             /* the name as dotted text */
    uint16_t qtype, qclass;
    int trailing;               /* bytes after the question */
};

static int parse_query(int idx, struct query *q) {
    memset(q, 0, sizeof(*q));
    if (idx >= g_cap.count) return 0;
    const uint8_t *f = g_cap.frame[idx];
    uint16_t flen = g_cap.len[idx];
    if (flen < ETH_HDR_LEN + 28 || rd16(f + 12) != ETH_TYPE_IP4 || f[ETH_HDR_LEN + 9] != IP_PROTO_UDP) return 0;
    const uint8_t *ip = f + ETH_HDR_LEN, *udp = ip + 20;
    if (rd16(udp + 2) != 53) return 0;
    uint16_t ulen = rd16(udp + 4);
    if (ulen < 8 + 12 || ETH_HDR_LEN + 20 + ulen > flen) return 0;
    q->found = 1;
    q->ip_src = rd32(ip + 12);
    q->ip_dst = rd32(ip + 16);
    q->sport = rd16(udp);
    q->dport = rd16(udp + 2);
    q->cksum_ok = ref_cksum(ip, 20) == 0 && ref_l4_cksum(q->ip_src, q->ip_dst, IP_PROTO_UDP, udp, ulen) == 0;
    const uint8_t *m = udp + 8;
    q->len = (uint16_t)(ulen - 8);
    q->id = rd16(m);
    q->flags = rd16(m + 2);
    q->qd = rd16(m + 4); q->an = rd16(m + 6); q->ns = rd16(m + 8); q->ar = rd16(m + 10);
    uint16_t i = 12, o = 0;
    while (i < q->len && m[i] != 0) {
        uint8_t l = m[i];
        if (l > 63 || i + 1 + l > q->len) { q->found = -1; return 1; }
        if (o) q->name[o++] = '.';
        memcpy(q->name + o, m + i + 1, l);
        o = (uint16_t)(o + l);
        i = (uint16_t)(i + 1 + l);
    }
    if (i + 5 > q->len) { q->found = -1; return 1; }
    q->qtype = rd16(m + i + 1);
    q->qclass = rd16(m + i + 3);
    q->question_len = (uint16_t)(i + 5 - 12);
    memcpy(q->question, m + 12, q->question_len);
    q->trailing = q->len - (i + 5);
    return 1;
}

static int last_query(struct query *q) {
    for (int i = g_cap.count - 1; i >= 0; i--) {
        if (parse_query(i, q)) return 1;
    }
    memset(q, 0, sizeof(*q));
    return 0;
}

static int count_queries(void) {
    struct query q;
    int c = 0;
    for (int i = 0; i < g_cap.count; i++) c += parse_query(i, &q);
    return c;
}

/* ------------------------------------------------------------------ */
/* The simulated name server                                           */
/* ------------------------------------------------------------------ */

struct response {
    uint8_t m[1400];
    uint16_t len;
};

/* Header and the question exactly as it was asked */
static void resp_begin(struct response *r, const struct query *q, uint16_t flags) {
    memset(r, 0, sizeof(*r));
    wr16(r->m, q->id);
    wr16(r->m + 2, flags);
    wr16(r->m + 4, 1);
    memcpy(r->m + 12, q->question, q->question_len);
    r->len = (uint16_t)(12 + q->question_len);
}

/* Append a name written as dotted text; "" appends nothing */
static void put_name(struct response *r, const char *name) {
    while (*name) {
        const char *end = strchr(name, '.');
        size_t l = end ? (size_t)(end - name) : strlen(name);
        r->m[r->len++] = (uint8_t)l;
        memcpy(r->m + r->len, name, l);
        r->len = (uint16_t)(r->len + l);
        name += l + (end ? 1 : 0);
    }
    r->m[r->len++] = 0;
}

/* Start a record owned by `owner` (NULL = a pointer to the question name).
 * Returns the offset of its RDLENGTH field. */
static uint16_t rr_begin(struct response *r, const char *owner, uint16_t type, uint32_t ttl) {
    if (owner) {
        put_name(r, owner);
    } else {
        r->m[r->len++] = 0xC0;
        r->m[r->len++] = 12;
    }
    wr16(r->m + r->len, type);
    wr16(r->m + r->len + 2, 1);
    wr32(r->m + r->len + 4, ttl);
    r->len = (uint16_t)(r->len + 10);
    wr16(r->m + 6, (uint16_t)(rd16(r->m + 6) + 1));     /* one more answer */
    return (uint16_t)(r->len - 2);
}

static void rr_a(struct response *r, const char *owner, uint32_t ttl, ip4_t addr) {
    uint16_t at = rr_begin(r, owner, 1, ttl);
    wr16(r->m + at, 4);
    wr32(r->m + r->len, addr);
    r->len = (uint16_t)(r->len + 4);
}

static void rr_cname(struct response *r, const char *owner, uint32_t ttl, const char *target) {
    uint16_t at = rr_begin(r, owner, 5, ttl);
    uint16_t start = r->len;
    put_name(r, target);
    wr16(r->m + at, (uint16_t)(r->len - start));
}

static void deliver_from(const uint8_t *m, uint16_t len, ip4_t src, uint16_t sport, uint16_t dport) {
    uint8_t seg[NET_FRAME_MAX], f[NET_FRAME_MAX];
    if (len > NET_UDP_PAYLOAD_MAX) {
        printf("  test error: response of %u bytes does not fit a datagram\n", len);
        exit(2);
    }
    uint16_t slen = build_udp(seg, src, IP_US, sport, dport, m, len);
    uint16_t n = build_ip4(f, &MAC_US, &MAC_SERVER, src, IP_US, IP_PROTO_UDP, seg, slen);
    net_input(&g_net, f, n);
    answer_arp();
}

static void deliver(const struct response *r, const struct query *q) {
    deliver_from(r->m, r->len, IP_SERVER, 53, q->sport);
}

/* Start a look-up; if the stack first has to ask for the server's MAC
 * address (its ARP entry ages out after five minutes), answer that */
static int lookup(const char *name) {
    int rc = dns_resolve(&g_net, name, on_result, NULL);
    answer_arp();
    return rc;
}

/* Ask for a name and return the query that went out */
static struct query ask(const char *name) {
    struct query q;
    capture_reset(&g_cap);
    CHECK_EQ(lookup(name), 0);
    last_query(&q);
    return q;
}

#define RESP_OK 0x8180      /* response, recursion desired and available, no error */

/* ------------------------------------------------------------------ */

static void test_lookup(void) {
    printf("dns: looking up a name\n");
    struct query q, q2;
    struct response r;
    int marker;

    fresh();
    capture_reset(&g_cap);
    CHECK_EQ(dns_resolve(&g_net, "Www.Example.COM", on_result, &marker), 0);
    CHECK_EQ(g_results, 0);                 /* the answer comes later */
    CHECK_EQ(count_queries(), 1);
    CHECK(parse_query(0, &q) && q.found == 1);
    CHECK_EQ(q.ip_src, IP_US);
    CHECK_EQ(q.ip_dst, IP_SERVER);
    CHECK_EQ(q.dport, 53);
    CHECK(q.sport >= 49152);
    CHECK(q.cksum_ok);
    CHECK_EQ(q.flags, 0x0100);              /* a standard query, recursion desired */
    CHECK_EQ(q.qd, 1); CHECK_EQ(q.an, 0); CHECK_EQ(q.ns, 0); CHECK_EQ(q.ar, 0);
    CHECK(strcmp(q.name, "www.example.com") == 0);
    CHECK_EQ(q.qtype, 1); CHECK_EQ(q.qclass, 1);
    CHECK_EQ(q.trailing, 0);
    CHECK_EQ(q.len, 12 + 17 + 4);
    CHECK_EQ(sockets_in_use(), 1);

    /* The answer: one address record, the owner name compressed */
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 300, IP4(93, 184, 216, 34));
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4(93, 184, 216, 34));
    CHECK(strcmp(g_name, "www.example.com") == 0);
    CHECK(g_user == &marker);
    CHECK_EQ(sockets_in_use(), 0);          /* the socket is given back */
    CHECK_EQ(g_net.dns.answered, 1);

    /* The same answer again (a duplicate) changes nothing */
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);

    /* Asked again, the remembered answer comes at once and nothing is sent */
    capture_reset(&g_cap);
    CHECK_EQ(lookup("www.example.com."), 0);
    CHECK_EQ(g_results, 2);
    CHECK_EQ(g_addr, IP4(93, 184, 216, 34));
    CHECK_EQ(count_queries(), 0);
    CHECK_EQ(g_net.dns.cache_hits, 1);

    /* ... until the record's lifetime (300 s) is over */
    advance(299000);
    capture_reset(&g_cap);
    CHECK_EQ(lookup("www.example.com"), 0);
    CHECK_EQ(g_results, 3);
    CHECK_EQ(count_queries(), 0);
    advance(1500);
    q2 = ask("www.example.com");
    CHECK_EQ(g_results, 3);
    CHECK_EQ(q2.found, 1);
    resp_begin(&r, &q2, RESP_OK);
    rr_a(&r, NULL, 0, IP4(93, 184, 216, 35));        /* lifetime zero: not to be remembered */
    deliver(&r, &q2);
    CHECK_EQ(g_results, 4);
    CHECK_EQ(g_addr, IP4(93, 184, 216, 35));
    q2 = ask("www.example.com");
    CHECK_EQ(q2.found, 1);                  /* asked again */
    resp_begin(&r, &q2, RESP_OK);
    rr_a(&r, NULL, 0x80000001u, IP4(93, 184, 216, 36));     /* a "negative" lifetime counts as zero */
    deliver(&r, &q2);
    CHECK_EQ(g_addr, IP4(93, 184, 216, 36));
    q2 = ask("www.example.com");
    CHECK_EQ(q2.found, 1);
    resp_begin(&r, &q2, RESP_OK);
    rr_a(&r, NULL, 1000000, IP4(93, 184, 216, 37));  /* a very long one is cut to an hour */
    deliver(&r, &q2);
    advance((NET_DNS_TTL_MAX_S - 2) * 1000u);
    capture_reset(&g_cap);
    lookup("www.example.com");
    CHECK_EQ(count_queries(), 0);
    advance(3000);
    lookup("www.example.com");
    CHECK_EQ(count_queries(), 1);

    /* Aliases: the name is an alias of an alias of a host */
    fresh();
    q = ask("shop.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_cname(&r, NULL, 600, "cdn.example.net");
    rr_cname(&r, "cdn.example.net", 50, "edge7.Example.ORG");
    rr_a(&r, "edge7.example.org", 600, IP4(10, 1, 2, 3));
    rr_a(&r, "edge7.example.org", 600, IP4(10, 1, 2, 4));    /* a second address: the first is used */
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4(10, 1, 2, 3));
    /* remembered for the shortest lifetime in the chain (50 s) */
    advance(49000);
    capture_reset(&g_cap);
    lookup("shop.example.com");
    CHECK_EQ(count_queries(), 0);
    advance(1500);
    lookup("shop.example.com");
    CHECK_EQ(count_queries(), 1);

    /* Other record types and other names in the answer are skipped */
    fresh();
    q = ask("host.example.com");
    resp_begin(&r, &q, RESP_OK);
    {   /* an IPv6 address record, a text record, then the address */
        uint16_t at = rr_begin(&r, NULL, 28, 60);
        wr16(r.m + at, 16); r.len = (uint16_t)(r.len + 16);
        at = rr_begin(&r, NULL, 16, 60);
        wr16(r.m + at, 5); memcpy(r.m + r.len, "\x04text", 5); r.len = (uint16_t)(r.len + 5);
    }
    rr_a(&r, NULL, 60, IP4(10, 9, 8, 7));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 9, 8, 7));

    /* An address written out needs no server at all */
    fresh();
    dns_set_server(&g_net, IP4_ANY);
    capture_reset(&g_cap);
    CHECK_EQ(lookup("192.168.1.10"), 0);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4(192, 168, 1, 10));
    CHECK_EQ(lookup("255.255.255.255"), 0);
    CHECK_EQ(g_addr, IP4_BROADCAST);
    CHECK_EQ(count_queries(), 0);
    /* a name, with no server known: cannot start */
    CHECK_EQ(lookup("example.com"), -1);
    CHECK_EQ(g_results, 2);

    /* The server from DHCP is used unless one is set by hand */
    fresh();
    dns_set_server(&g_net, IP4_ANY);
    CHECK_EQ(dns_server(&g_net), IP4_ANY);
    g_net.dhcp.dns = IP_OTHER;
    CHECK_EQ(dns_server(&g_net), IP_OTHER);
    capture_reset(&g_cap);
    CHECK_EQ(lookup("example.com"), 0);
    advance(200);
    last_query(&q);
    CHECK_EQ(q.ip_dst, IP_OTHER);
    dns_set_server(&g_net, IP_SERVER);
    CHECK_EQ(dns_server(&g_net), IP_SERVER);

    /* A callback may start the next look-up */
    fresh();
    q = ask("first.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 0, 0, 1));
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);

    /* No callback given: still works, and is remembered */
    fresh();
    capture_reset(&g_cap);
    CHECK_EQ(dns_resolve(&g_net, "quiet.example.com", NULL, NULL), 0);
    last_query(&q);
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 0, 0, 9));
    deliver(&r, &q);
    CHECK_EQ(lookup("quiet.example.com"), 0);
    CHECK_EQ(g_addr, IP4(10, 0, 0, 9));
}

/* A callback that asks for another name */
static int g_chain_results;
static void on_chain(struct net *n, const char *name, ip4_t addr, void *user) {
    (void)addr;
    (void)user;
    g_chain_results++;
    if (strcmp(name, "one.example.com") == 0) {
        CHECK_EQ(dns_resolve(n, "two.example.com", on_chain, NULL), 0);
        CHECK_EQ(dns_resolve(n, "three.example.com", on_chain, NULL), 0);
    }
}

static void test_names_and_slots(void) {
    printf("dns: names, slots and the cache\n");
    struct query q;
    struct response r;
    char longname[400];

    /* Names that are not host names are refused, and nothing is sent */
    fresh();
    static const char *bad[] = {"", ".", "a..b", ".example.com", "exa mple.com", "example.com..",
                                "exa!mple.com", "caf\xc3\xa9.example", "1.2.3", "1.2.3.4.5", "256.1.1.1",
                                "1.2.3.", "host.123", "a/b", "*.example.com", NULL};
    for (int i = 0; bad[i]; i++) {
        CHECK_EQ(lookup(bad[i]), -1);
    }
    CHECK_EQ(lookup(NULL), -1);
    memset(longname, 'a', 64); strcpy(longname + 64, ".com");           /* a label of 64 */
    CHECK_EQ(lookup(longname), -1);
    memset(longname, 0, sizeof(longname));
    for (int i = 0; i < NET_DNS_NAME_MAX; i++) longname[i] = (i % 8 == 7) ? '.' : 'a';
    longname[NET_DNS_NAME_MAX - 1] = 'a';                               /* one too long */
    CHECK_EQ(lookup(longname), -1);
    CHECK_EQ(g_results, 0);
    CHECK_EQ(count_queries(), 0);
    CHECK_EQ(sockets_in_use(), 0);

    /* The longest name that fits, with a 63-character label, goes out whole */
    memset(longname, 0, sizeof(longname));
    for (int i = 0; i < NET_DNS_NAME_MAX - 1; i++) longname[i] = 'b';
    if (NET_DNS_NAME_MAX - 1 > 63) longname[NET_DNS_NAME_MAX - 6] = '.';
    q = ask(longname);
    CHECK_EQ(q.found, 1);
    CHECK(strcmp(q.name, longname) == 0);
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 0, 0, 2));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 0, 0, 2));
    CHECK(strcmp(g_name, longname) == 0);

    /* Names with digits, hyphens and underscores are fine */
    fresh();
    q = ask("_srv-1.my-host2.example.com");
    CHECK(strcmp(q.name, "_srv-1.my-host2.example.com") == 0);

    /* Only NET_DNS_QUERIES look-ups at once; a slot frees when one ends */
    fresh();
    struct query qs[NET_DNS_QUERIES];
    char name[32];
    for (int i = 0; i < NET_DNS_QUERIES; i++) {
        snprintf(name, sizeof(name), "host%d.example.com", i);
        qs[i] = ask(name);
        CHECK_EQ(qs[i].found, 1);
    }
    CHECK_EQ(sockets_in_use(), NET_DNS_QUERIES);
    CHECK_EQ(lookup("onemore.example.com"), -1);
    for (int i = 0; i < NET_DNS_QUERIES; i++) {
        for (int k = 0; k < i; k++) {
            CHECK(qs[i].sport != qs[k].sport);      /* each from its own port */
        }
    }
    /* answers may come in any order, each to its own port */
    for (int i = NET_DNS_QUERIES - 1; i >= 0; i--) {
        resp_begin(&r, &qs[i], RESP_OK);
        rr_a(&r, NULL, 60, IP4(10, 0, 1, (uint8_t)i));
        deliver(&r, &qs[i]);
        CHECK_EQ(g_addr, IP4(10, 0, 1, (uint8_t)i));
        snprintf(name, sizeof(name), "host%d.example.com", i);
        CHECK(strcmp(g_name, name) == 0);
    }
    CHECK_EQ(g_results, NET_DNS_QUERIES);
    CHECK_EQ(sockets_in_use(), 0);
    CHECK_EQ(lookup("onemore.example.com"), 0);

    /* No UDP socket free: cannot start, and nothing is left behind */
    fresh();
    for (int i = 0; i < NET_UDP_SOCKETS; i++) udp_bind(&g_net, (uint16_t)(5000 + i), NULL, NULL);
    CHECK_EQ(lookup("example.com"), -1);
    CHECK_EQ(g_net.dns.query[0].active, 0);

    /* A callback starting two more look-ups */
    fresh();
    g_chain_results = 0;
    capture_reset(&g_cap);
    CHECK_EQ(dns_resolve(&g_net, "one.example.com", on_chain, NULL), 0);
    last_query(&q);
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 0, 0, 1));
    capture_reset(&g_cap);
    deliver(&r, &q);
    CHECK_EQ(g_chain_results, 1);
    CHECK_EQ(count_queries(), NET_DNS_QUERIES >= 2 ? 2 : 1);
    CHECK_EQ(sockets_in_use(), NET_DNS_QUERIES >= 2 ? 2 : 1);

    /* The cache holds NET_DNS_CACHE names; a further one pushes out the
     * entry that would have run out first */
    fresh();
    for (int i = 0; i < NET_DNS_CACHE + 1; i++) {
        snprintf(name, sizeof(name), "c%d.example.com", i);
        q = ask(name);
        resp_begin(&r, &q, RESP_OK);
        rr_a(&r, NULL, (uint32_t)(100 + 10 * i), IP4(10, 0, 2, (uint8_t)(i + 1)));
        deliver(&r, &q);
    }
    capture_reset(&g_cap);
    lookup("c0.example.com");     /* pushed out: asked again */
    CHECK_EQ(count_queries(), 1);
    for (int i = 1; i < NET_DNS_CACHE + 1 && NET_DNS_QUERIES > 0; i++) {
        snprintf(name, sizeof(name), "c%d.example.com", i);
        capture_reset(&g_cap);
        CHECK_EQ(lookup(name), 0);
        CHECK_EQ(count_queries(), 0);
        CHECK_EQ(g_addr, IP4(10, 0, 2, (uint8_t)(i + 1)));
    }

    /* Forgetting everything */
    dns_flush(&g_net);
    capture_reset(&g_cap);
    lookup("c2.example.com");
    CHECK_EQ(count_queries(), NET_DNS_QUERIES >= 2 ? 1 : 0);

    /* Query numbers and ports are not predictable from one to the next */
    fresh();
    uint16_t ids[60], ports[60];
    int same_id = 0, same_port = 0, step_one = 0;
    for (int i = 0; i < 60; i++) {
        snprintf(name, sizeof(name), "n%d.example.com", i);
        q = ask(name);
        ids[i] = q.id; ports[i] = q.sport;
        resp_begin(&r, &q, RESP_OK);
        rr_a(&r, NULL, 0, IP4(10, 0, 3, 1));
        deliver(&r, &q);
        for (int k = 0; k < i; k++) {
            same_id += ids[k] == ids[i];
            same_port += ports[k] == ports[i];
        }
        if (i && ((uint16_t)(ids[i] - ids[i - 1]) == 1 || (uint16_t)(ports[i] - ports[i - 1]) == 1)) step_one++;
    }
    CHECK(same_id <= 1);
    CHECK(same_port <= 2);
    CHECK_EQ(step_one, 0);
    /* ... and depend on the secret key, not just on the clock */
    fresh();
    q = ask("key.example.com");
    struct query qa = q;
    fresh();
    net_add_entropy(&g_net, 0x12345678u);
    g_now += 70000; net_poll(&g_net, g_now); g_now -= 70000;    /* let the key change */
    g_net.now_ms = g_now;
    q = ask("key.example.com");
    CHECK(q.id != qa.id || q.sport != qa.sport);
}

static void test_failures(void) {
    printf("dns: failures and time-outs\n");
    struct query q, q2;
    struct response r;

    /* The name does not exist */
    fresh();
    q = ask("nosuch.example.com");
    resp_begin(&r, &q, 0x8183);             /* NXDOMAIN */
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);
    CHECK(strcmp(g_name, "nosuch.example.com") == 0);
    CHECK_EQ(sockets_in_use(), 0);
    CHECK_EQ(g_net.dns.failed, 1);
    /* that is not remembered: asked again, a new query goes out */
    q = ask("nosuch.example.com");
    CHECK_EQ(q.found, 1);

    /* Server failure, refusal, and an answer too long for UDP */
    static const uint16_t bad_flags[] = {0x8182, 0x8185, 0x8181, 0x8380};
    for (unsigned i = 0; i < sizeof(bad_flags) / sizeof(bad_flags[0]); i++) {
        fresh();
        q = ask("host.example.com");
        resp_begin(&r, &q, bad_flags[i]);
        rr_a(&r, NULL, 60, IP4(10, 0, 0, 1));       /* even if an address is in there */
        deliver(&r, &q);
        CHECK_EQ(g_results, 1);
        CHECK_EQ(g_addr, IP4_ANY);
    }

    /* The name exists but has no IPv4 address */
    fresh();
    q = ask("v6only.example.com");
    resp_begin(&r, &q, RESP_OK);
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);

    /* An alias that leads nowhere */
    fresh();
    q = ask("dangling.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_cname(&r, NULL, 60, "gone.example.net");
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);
    CHECK_EQ(g_results, 1);

    /* An address of 0.0.0.0 is no address */
    fresh();
    q = ask("zero.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4_ANY);
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);
    q = ask("zero.example.com");
    CHECK_EQ(q.found, 1);                   /* and was not remembered */

    /* No answer at all: sent again after 1 s and after 2 more, same number
     * and port, then failure after 4 more (7 s in all) */
    fresh();
    q = ask("silent.example.com");
    uint32_t t0 = g_now;
    uint32_t sent_at[8];
    int sends = 0, failed_at = -1;
    for (int tick = 1; tick <= 100; tick++) {
        capture_reset(&g_cap);
        advance(100);
        if (last_query(&q2)) {
            if (sends < 8) sent_at[sends] = g_now - t0;
            sends++;
            CHECK_EQ(q2.id, q.id);
            CHECK_EQ(q2.sport, q.sport);
            CHECK(strcmp(q2.name, "silent.example.com") == 0);
        }
        if (g_results && failed_at < 0) failed_at = (int)(g_now - t0);
    }
    CHECK_EQ(sends, NET_DNS_TRIES - 1);
    CHECK_EQ(sent_at[0], NET_DNS_TIMEOUT_MS);
    CHECK_EQ(sent_at[1], 3 * NET_DNS_TIMEOUT_MS);
    CHECK_EQ(failed_at, 7 * (int)NET_DNS_TIMEOUT_MS);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);
    CHECK_EQ(g_net.dns.timeouts, 1);
    CHECK_EQ(sockets_in_use(), 0);
    /* an answer that comes after that is too late */
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 0, 0, 1));
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);

    /* An answer to the first transmission, arriving after the second, counts */
    fresh();
    q = ask("slow.example.com");
    advance(1500);
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 0, 0, 5));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 0, 0, 5));
    capture_reset(&g_cap);
    advance(10000);
    CHECK_EQ(count_queries(), 0);           /* and nothing more is sent */
    CHECK_EQ(g_results, 1);

    /* No address of our own yet: the query cannot leave, the look-up
     * fails in the end, nothing breaks */
    fresh();
    net_set_ip4(&g_net, IP4_ANY, IP4_ANY, IP4_ANY);
    capture_reset(&g_cap);
    CHECK_EQ(lookup("early.example.com"), 0);
    advance(8000);
    CHECK_EQ(count_queries(), 0);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);

    /* The millisecond clock wrapping round during a look-up and a cache lifetime */
    fresh();
    g_now = 0xFFFFFFFFu - 500u;
    net_poll(&g_net, g_now);
    q = ask("wrap.example.com");
    capture_reset(&g_cap);
    advance(1100);
    CHECK_EQ(count_queries(), 1);           /* the retransmission, after the wrap */
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 30, IP4(10, 0, 0, 6));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 0, 0, 6));
    advance(29000);
    capture_reset(&g_cap);
    lookup("wrap.example.com");
    CHECK_EQ(count_queries(), 0);
    advance(2000);
    lookup("wrap.example.com");
    CHECK_EQ(count_queries(), 1);
}

static void test_forgeries(void) {
    printf("dns: answers that must not be believed\n");
    struct query q;
    struct response r, good;

    fresh();
    q = ask("bank.example.com");
    resp_begin(&good, &q, RESP_OK);
    rr_a(&good, NULL, 60, IP4(10, 6, 6, 6));

    /* From another machine, from another port, to another port */
    deliver_from(good.m, good.len, IP_OTHER, 53, q.sport);
    deliver_from(good.m, good.len, IP_SERVER, 5353, q.sport);
    deliver_from(good.m, good.len, IP_SERVER, 53, (uint16_t)(q.sport + 1));
    /* Another query number */
    r = good; wr16(r.m, (uint16_t)(q.id + 1)); deliver(&r, &q);
    r = good; wr16(r.m, (uint16_t)~q.id); deliver(&r, &q);
    /* Not a response; not a standard query; no question; two questions */
    r = good; wr16(r.m + 2, 0x0100); deliver(&r, &q);
    r = good; wr16(r.m + 2, 0x8980); deliver(&r, &q);
    r = good; wr16(r.m + 4, 0); deliver(&r, &q);
    r = good; wr16(r.m + 4, 2); deliver(&r, &q);
    /* A question about another name, of another length, type or class */
    r = good; r.m[13] = 'x'; deliver(&r, &q);
    r = good; r.m[12 + q.question_len - 3] = 28; deliver(&r, &q);     /* AAAA */
    r = good; r.m[12 + q.question_len - 1] = 3; deliver(&r, &q);      /* class CHAOS */
    {   /* the same name with one more label; with one label fewer */
        struct query fake = q;
        memmove(fake.question + 4, fake.question, fake.question_len);
        memcpy(fake.question, "\x03www", 4);
        fake.question_len = (uint16_t)(fake.question_len + 4);
        resp_begin(&r, &fake, RESP_OK); rr_a(&r, NULL, 60, IP4(10, 6, 6, 6)); deliver(&r, &q);
        fake = q;
        memmove(fake.question, fake.question + 5, (size_t)(fake.question_len - 5));
        fake.question_len = (uint16_t)(fake.question_len - 5);
        resp_begin(&r, &fake, RESP_OK); rr_a(&r, NULL, 60, IP4(10, 6, 6, 6)); deliver(&r, &q);
    }
    /* Too short to be anything */
    for (uint16_t cut = 0; cut < 12 + q.question_len; cut++) deliver_from(good.m, cut, IP_SERVER, 53, q.sport);
    CHECK_EQ(g_results, 0);                 /* none of them ended the look-up */
    CHECK(g_net.dns.ignored >= 14);
    CHECK_EQ(g_net.dns.query[0].active, 1);

    /* The real answer still gets through */
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 1, 1, 1));
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4(10, 1, 1, 1));

    /* The question may come back in another mix of upper and lower case */
    fresh();
    q = ask("mixed.example.com");
    resp_begin(&r, &q, RESP_OK);
    r.m[13] = 'M'; r.m[20] = 'X';
    rr_a(&r, NULL, 60, IP4(10, 1, 1, 2));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 1, 1, 2));

    /* An address for some other name is not ours, wherever it stands */
    fresh();
    q = ask("victim.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, "evil.example.net", 60, IP4(10, 6, 6, 6));
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);
    /* nor is an alias chain that starts at another name */
    fresh();
    q = ask("victim.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_cname(&r, "other.example.com", 60, "evil.example.net");
    rr_a(&r, "evil.example.net", 60, IP4(10, 6, 6, 6));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);
    /* and a look-up for one name does not put another name in the cache */
    fresh();
    q = ask("victim.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 1, 1, 3));
    rr_a(&r, "bank.example.com", 600, IP4(10, 6, 6, 6));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 1, 1, 3));
    q = ask("bank.example.com");
    CHECK_EQ(q.found, 1);                   /* not remembered: it has to be asked */

    /* Records of another class are not addresses */
    fresh();
    q = ask("class.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 6, 6, 6));
    r.m[r.len - 4 - 2 - 4 - 1] = 3;         /* class CHAOS in the record */
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);
}

static void test_malformed(void) {
    printf("dns: malformed answers\n");
    struct query q;
    struct response r;

    /* A compression pointer that points at itself, and two that point at each other */
    fresh();
    q = ask("loop.example.com");
    resp_begin(&r, &q, RESP_OK);
    wr16(r.m + 6, 1);
    r.m[r.len] = 0xC0; r.m[r.len + 1] = (uint8_t)r.len;
    r.len = (uint16_t)(r.len + 2);
    memcpy(r.m + r.len, "\0\1\0\1\0\0\0\x3c\0\4\x0a\6\6\6", 14); r.len = (uint16_t)(r.len + 14);
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);

    fresh();
    q = ask("loop.example.com");
    resp_begin(&r, &q, RESP_OK);
    wr16(r.m + 6, 1);
    r.m[r.len] = 0xC0; r.m[r.len + 1] = (uint8_t)(r.len + 16);
    memcpy(r.m + r.len + 2, "\0\1\0\1\0\0\0\x3c\0\4\x0a\6\6\6", 14);
    r.m[r.len + 16] = 0xC0; r.m[r.len + 17] = (uint8_t)r.len;
    r.len = (uint16_t)(r.len + 18);
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);

    /* A pointer beyond the end; a label running past the end; a reserved label type */
    static const uint8_t owners[][3] = {{0xC3, 0xFF, 0}, {0x3F, 'a', 'b'}, {0x80, 1, 0}, {0x40, 1, 0}};
    for (unsigned i = 0; i < 4; i++) {
        fresh();
        q = ask("bad.example.com");
        resp_begin(&r, &q, RESP_OK);
        wr16(r.m + 6, 1);
        memcpy(r.m + r.len, owners[i], 3); r.len = (uint16_t)(r.len + 3);
        memcpy(r.m + r.len, "\0\1\0\1\0\0\0\x3c\0\4\x0a\6\6\6", 14); r.len = (uint16_t)(r.len + 14);
        deliver(&r, &q);
        CHECK_EQ(g_results, 1);
        CHECK_EQ(g_addr, IP4_ANY);
    }

    /* An address record whose length field lies: too long for the message,
     * or not four bytes */
    fresh();
    q = ask("len.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 6, 6, 6));
    wr16(r.m + r.len - 6, 400);
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);
    fresh();
    q = ask("len.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 6, 6, 6));
    r.m[r.len++] = 0;
    wr16(r.m + r.len - 7, 5);
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);

    /* An alias whose target runs out of its record */
    fresh();
    q = ask("alias.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_cname(&r, NULL, 60, "target.example.net");
    wr16(r.m + r.len - 20 - 2, 5);          /* the record claims to be 5 bytes */
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4_ANY);

    /* The header promises more answers than there are */
    fresh();
    q = ask("count.example.com");
    resp_begin(&r, &q, RESP_OK);
    wr16(r.m + 6, 65535);
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);
    fresh();
    q = ask("count.example.com");
    resp_begin(&r, &q, RESP_OK);
    rr_a(&r, NULL, 60, IP4(10, 1, 1, 9));
    wr16(r.m + 6, 65535);                   /* ... but the first one is good */
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 1, 1, 9));

    /* A long chain of aliases: followed as far as the limit on records looked at */
    fresh();
    q = ask("chain.example.com");
    resp_begin(&r, &q, RESP_OK);
    char a[32], b[32];
    snprintf(b, sizeof(b), "h0.x");
    rr_cname(&r, NULL, 60, b);
    for (int i = 0; i < 40; i++) {
        snprintf(a, sizeof(a), "h%d.x", i);
        snprintf(b, sizeof(b), "h%d.x", i + 1);
        rr_cname(&r, a, 60, b);
    }
    rr_a(&r, b, 60, IP4(10, 6, 6, 6));
    CHECK(r.len < 1400);
    deliver(&r, &q);
    CHECK_EQ(g_results, 1);
    CHECK_EQ(g_addr, IP4_ANY);
    /* a shorter chain, within the limit, is followed to its end */
    fresh();
    q = ask("chain.example.com");
    resp_begin(&r, &q, RESP_OK);
    snprintf(b, sizeof(b), "h0.x");
    rr_cname(&r, NULL, 60, b);
    for (int i = 0; i < 20; i++) {
        snprintf(a, sizeof(a), "h%d.x", i);
        snprintf(b, sizeof(b), "h%d.x", i + 1);
        rr_cname(&r, a, 60, b);
    }
    rr_a(&r, b, 60, IP4(10, 1, 1, 8));
    deliver(&r, &q);
    CHECK_EQ(g_addr, IP4(10, 1, 1, 8));

    /* Every truncation of a good answer either gives the address or a clean failure */
    {
        int got = 0, failed = 0;
        struct response good;
        fresh();
        q = ask("cut.example.com");
        resp_begin(&good, &q, RESP_OK);
        rr_cname(&good, NULL, 60, "real.example.net");
        rr_a(&good, "real.example.net", 60, IP4(10, 1, 1, 7));
        for (uint16_t cut = (uint16_t)(12 + q.question_len); cut <= good.len; cut++) {
            fresh();
            q = ask("cut.example.com");
            wr16(good.m, q.id);
            deliver_from(good.m, cut, IP_SERVER, 53, q.sport);
            CHECK_EQ(g_results, 1);
            if (g_addr == IP4(10, 1, 1, 7)) got++; else if (g_addr == IP4_ANY) failed++;
        }
        CHECK_EQ(got, 1);                   /* only the whole message */
        CHECK_EQ(got + failed, good.len - (12 + q.question_len) + 1);
    }

    /* Damaged and random answers, with the right number, port and question
     * so that they reach the parser */
    int rounds = 300000, answered = 0, failed = 0, pending = 0;
    srand(20261222);
    fresh();
    for (int i = 0; i < rounds; i++) {
        char name[40];
        snprintf(name, sizeof(name), "f%d.example.com", rand() % 1000);
        g_results = 0;
        capture_reset(&g_cap);
        if (lookup(name) != 0) { dns_flush(&g_net); advance(8000); continue; }
        if (g_results) { if (rand() % 4 == 0) dns_flush(&g_net); continue; }      /* from the cache */
        if (!last_query(&q)) { advance(8000); continue; }
        /* now and then random flags, but always a response to a standard query */
        resp_begin(&r, &q, rand() % 20 ? RESP_OK : (uint16_t)((rand() | 0x8000) & ~0x7800));
        int records = rand() % 5;
        for (int k = 0; k < records; k++) {
            switch (rand() % 4) {
                case 0: rr_a(&r, NULL, (uint32_t)rand(), (ip4_t)rand() * 3u); break;
                case 1: rr_cname(&r, NULL, (uint32_t)rand() % 100, "x.example.net"); break;
                case 2: rr_a(&r, "x.example.net", (uint32_t)rand() % 100, (ip4_t)rand() * 3u); break;
                default: rr_cname(&r, "x.example.net", 5, "y.example.org"); break;
            }
        }
        int damage = rand() % 6;
        for (int k = 0; k < damage; k++) {
            int at = 12 + q.question_len + rand() % (r.len - 12 - q.question_len + 1);
            if (at < r.len) r.m[at] = (uint8_t)(rand() % 3 ? rand() : 0xC0 | (rand() & 0x3F));
        }
        if (rand() % 10 == 0) wr16(r.m + 6, (uint16_t)rand());
        if (rand() % 8 == 0) r.len = (uint16_t)(12 + q.question_len + rand() % (r.len - 12 - q.question_len + 1));
        if (rand() % 25 == 0) { for (int k = 12 + q.question_len; k < r.len; k++) r.m[k] = (uint8_t)rand(); }
        deliver(&r, &q);
        if (g_results == 1) { if (g_addr) answered++; else failed++; }
        else if (g_results == 0) {
            pending++;
            advance(8000);                  /* let it time out */
        } else {
            CHECK(g_results <= 1);          /* never called twice */
        }
        if (sockets_in_use() != 0) { CHECK_EQ(sockets_in_use(), 0); break; }
        g_now += (uint32_t)(rand() % 2000);
        net_poll(&g_net, g_now);
    }
    CHECK(answered > 1000);
    CHECK(failed > 1000);
    CHECK_EQ(pending, 0);                   /* a matching response always ends the look-up */
    printf("  %d damaged answers: %d gave an address, %d a clean failure\n", rounds, answered, failed);

    /* Pure noise at the resolver's port */
    fresh();
    q = ask("noise.example.com");
    uint8_t noise[600];
    for (int i = 0; i < 100000; i++) {
        uint16_t len = (uint16_t)(rand() % sizeof(noise));
        for (int k = 0; k < len; k++) noise[k] = (uint8_t)rand();
        if (len >= 12 && rand() % 2) { wr16(noise, q.id); wr16(noise + 2, 0x8180); wr16(noise + 4, 1); }
        if (len >= 12 + q.question_len && rand() % 2) memcpy(noise + 12, q.question, q.question_len);
        deliver_from(noise, len, IP_SERVER, 53, q.sport);
        if (g_results) {
            g_results = 0;
            q = ask("noise.example.com");
            if (!q.found) { dns_flush(&g_net); q = ask("noise.example.com"); }
        }
    }
    CHECK(sockets_in_use() <= 1);
}

int main(void) {
    test_lookup();
    test_names_and_slots();
    test_failures();
    test_forgeries();
    test_malformed();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
