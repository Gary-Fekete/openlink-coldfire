/*
 * Host tests for the HTTP server. Two instances of the stack are joined by
 * a simulated wire: one runs the server, the other is the client, using
 * the stack's own TCP as a client (tcp_connect).
 *
 * Built with AddressSanitizer and UndefinedBehaviorSanitizer (make test).
 */
#include "test_util.h"

static const mac_t MAC_SRV = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x01}};
static const mac_t MAC_CLI = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x99}};
#define IP_SRV  IP4(192, 168, 50, 2)
#define IP_CLI  IP4(192, 168, 50, 1)
#define IP_MASK IP4(255, 255, 255, 0)

/* ------------------------------------------------------------------ */
/* The wire                                                            */
/* ------------------------------------------------------------------ */

#define WIRE_MAX 128
struct inbox {
    uint8_t frame[WIRE_MAX][NET_FRAME_MAX];
    uint16_t len[WIRE_MAX];
    int head, count;
};

static struct net g_srv, g_cli;
static struct inbox g_to_srv, g_to_cli;
static uint32_t g_now;
static long g_wire_dropped;

static int wire_tx(void *drv, const uint8_t *frame, uint16_t len) {
    struct inbox *box = drv;
    if (box->count == WIRE_MAX) {
        g_wire_dropped++;
        return 0;
    }
    int at = (box->head + box->count) % WIRE_MAX;
    memcpy(box->frame[at], frame, len);
    box->len[at] = len;
    box->count++;
    return 0;
}

/* Deliver everything that is on the wire, including what that sets off */
static void wire_settle(void) {
    for (int rounds = 0; rounds < 100000 && (g_to_srv.count || g_to_cli.count); rounds++) {
        struct inbox *boxes[2] = {&g_to_srv, &g_to_cli};
        struct net *nets[2] = {&g_srv, &g_cli};
        for (int b = 0; b < 2; b++) {
            if (boxes[b]->count) {
                int at = boxes[b]->head;
                boxes[b]->head = (boxes[b]->head + 1) % WIRE_MAX;
                boxes[b]->count--;
                net_input(nets[b], boxes[b]->frame[at], boxes[b]->len[at]);
            }
        }
    }
}

static void step(uint32_t ms) {
    wire_settle();
    g_now += ms;
    net_poll(&g_srv, g_now);
    net_poll(&g_cli, g_now);
    wire_settle();
}

static void run(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t++) {
        step(1);
    }
}

/* ------------------------------------------------------------------ */
/* The server's pages                                                  */
/* ------------------------------------------------------------------ */

static const char PAGE_ROOT[] = "<!doctype html><title>test</title><p>hello</p>\n";
static uint8_t g_big[40000];
static int g_handler_calls;

static void handler(struct net *n, struct http_conn *c, const struct http_request *req) {
    struct http_text t;
    char value[40];

    g_handler_calls++;
    if (req->method == HTTP_GET && http_path_is(req, "/")) {
        http_reply(n, c, 200, "text/html; charset=utf-8", PAGE_ROOT, sizeof(PAGE_ROOT) - 1);
    } else if (req->method == HTTP_GET && http_path_is(req, "/big")) {
        http_reply(n, c, 200, "application/octet-stream", g_big, sizeof(g_big));
    } else if (req->method == HTTP_GET && http_path_is(req, "/dyn")) {
        int len = http_query_param(req, "x", value, sizeof(value));
        http_text_begin(&t, http_scratch(c), NET_HTTP_SCRATCH);
        if (len < 0) {
            http_put(&t, "no x");
            http_reply(n, c, 400, "text/plain", t.buf, t.len);
        } else {
            http_put(&t, "x=[");
            http_put(&t, value);
            http_put(&t, "] query=[");
            http_put(&t, req->query);
            http_put(&t, "]");
            http_reply(n, c, 200, "text/plain", t.buf, t.len);
        }
    } else if (req->method == HTTP_POST && http_path_is(req, "/echo")) {
        memcpy(http_scratch(c), req->body, req->body_len);
        http_reply(n, c, 200, "application/octet-stream", http_scratch(c), req->body_len);
    } else if (req->method == HTTP_POST && http_path_is(req, "/form")) {
        char led[8], on[8];
        http_text_begin(&t, http_scratch(c), NET_HTTP_SCRATCH);
        if (http_form_param(req, "led", led, sizeof(led)) < 0 || http_form_param(req, "on", on, sizeof(on)) < 0) {
            http_reply(n, c, 400, "text/plain", "bad form", 8);
        } else {
            http_put(&t, "led "); http_put(&t, led); http_put(&t, " on "); http_put(&t, on);
            http_reply(n, c, 200, "text/plain", t.buf, t.len);
        }
    } else if (http_path_is(req, "/empty")) {
        http_reply(n, c, 204, "text/plain", NULL, 99);
    } else if (http_path_is(req, "/twice")) {
        http_reply(n, c, 200, "text/plain", "first", 5);
        http_reply(n, c, 500, "text/plain", "second", 6);
    } else if (http_path_is(req, "/echo") || http_path_is(req, "/form")) {
        http_reply(n, c, 405, "text/plain", "POST only\n", 10);
    }
    /* anything else: no reply, which the server turns into 404 */
}

/* ------------------------------------------------------------------ */
/* The clients                                                         */
/* ------------------------------------------------------------------ */

#define CLIENTS 4
struct client {
    struct tcp_sock *sock;
    const uint8_t *out;
    size_t out_len, out_pos;
    uint8_t in[70000];
    size_t in_len;
    int connected, closed, peer_closed;
    int reading;            /* 0: do not take what arrives (a stuck client) */
    size_t read_limit;      /* not 0: take only this much, and only when the test says so */
    int half_close;         /* send FIN once the request has gone out */
};
static struct client g_c[CLIENTS];

static void client_pump(struct client *c) {
    while (c->sock && c->out_pos < c->out_len) {
        size_t left = c->out_len - c->out_pos;
        uint16_t took = tcp_send(&g_cli, c->sock, c->out + c->out_pos, left > 1000 ? 1000 : (uint16_t)left);
        if (!took) break;
        c->out_pos += took;
    }
    if (c->sock && c->half_close && c->out_pos == c->out_len && c->out_len) {
        c->half_close = 0;
        tcp_close(&g_cli, c->sock);
    }
}

static void client_read(struct client *c) {
    while (c->sock && c->reading && tcp_rx_available(c->sock)) {
        size_t room = sizeof(c->in) - c->in_len;
        if (c->read_limit && room > c->read_limit) room = c->read_limit;
        uint16_t got = tcp_recv(&g_cli, c->sock, c->in + c->in_len, room > 60000 ? 60000 : (uint16_t)room);
        c->in_len += got;
        if (!got || c->read_limit) break;
    }
}

static void client_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    struct client *c = s->user;
    (void)n;
    switch (ev) {
        case TCP_EV_CONNECTED: c->connected = 1; client_pump(c); break;
        case TCP_EV_SENT: client_pump(c); break;
        case TCP_EV_DATA:
            if (!c->read_limit) client_read(c);
            break;
        case TCP_EV_PEER_CLOSED:
            c->peer_closed = 1;
            if (!c->read_limit) client_read(c);
            if (c->reading) tcp_close(&g_cli, s);
            break;
        case TCP_EV_CLOSED: c->closed = 1; c->sock = NULL; break;
    }
}

static void fresh(void) {
    memset(&g_to_srv, 0, sizeof(g_to_srv));
    memset(&g_to_cli, 0, sizeof(g_to_cli));
    memset(g_c, 0, sizeof(g_c));
    g_now = 1000;
    g_handler_calls = 0;
    net_init(&g_srv, &MAC_SRV, wire_tx, &g_to_cli);
    net_init(&g_cli, &MAC_CLI, wire_tx, &g_to_srv);
    net_set_ip4(&g_srv, IP_SRV, IP_MASK, IP4_ANY);
    net_set_ip4(&g_cli, IP_CLI, IP_MASK, IP4_ANY);
    net_add_entropy(&g_cli, 0xC11E0001u);
    net_poll(&g_srv, g_now);
    net_poll(&g_cli, g_now);
    /* Let each learn the other's MAC address first: the stack holds only
     * one outgoing frame while it asks, so two connections opened at the
     * same moment would otherwise cost one of them a retransmission */
    uint8_t f[NET_FRAME_MAX];
    uint16_t len = build_arp(f, &MAC_BCAST, &MAC_CLI, 1, &MAC_CLI, IP_CLI, &MAC_SRV, IP_SRV);
    net_input(&g_srv, f, len);
    wire_settle();
    CHECK_EQ(http_start(&g_srv, 80, handler), 0);
}

/* Open a connection and queue the request on it */
static struct client *client_open(int idx, const void *request, size_t len) {
    struct client *c = &g_c[idx];
    memset(c, 0, offsetof(struct client, in));
    c->in_len = 0;
    c->connected = c->closed = c->peer_closed = 0;
    c->reading = 1;
    c->read_limit = 0;
    c->half_close = 0;
    c->out = request;
    c->out_len = len;
    c->sock = tcp_connect(&g_cli, IP_SRV, 80, client_event, c);
    return c;
}

static int server_idle(void) {
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        if (g_srv.http.conn[i].state != 0) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Reading a response                                                  */
/* ------------------------------------------------------------------ */

struct response {
    int status;
    long content_length;        /* -1 if there is no such header */
    char type[64];
    int connection_close;
    const uint8_t *body;
    size_t body_len;
    int well_formed;
};

static struct response parse_response(const struct client *c) {
    struct response r;
    memset(&r, 0, sizeof(r));
    r.content_length = -1;
    const char *in = (const char *)c->in;
    size_t len = c->in_len;
    size_t end = 0;
    for (; end + 3 < len; end++) {
        if (memcmp(in + end, "\r\n\r\n", 4) == 0) break;
    }
    if (end + 3 >= len || len < 12 || memcmp(in, "HTTP/1.1 ", 9) != 0) return r;
    r.status = atoi(in + 9);
    r.body = c->in + end + 4;
    r.body_len = len - end - 4;
    r.well_formed = 1;
    /* header lines */
    size_t pos = 0;
    while (pos < end) {
        size_t eol = pos;
        while (eol < end && in[eol] != '\r') eol++;
        if (eol - pos > 16 && memcmp(in + pos, "Content-Length: ", 16) == 0) r.content_length = atol(in + pos + 16);
        if (eol - pos > 14 && memcmp(in + pos, "Content-Type: ", 14) == 0) {
            size_t l = eol - pos - 14;
            if (l >= sizeof(r.type)) l = sizeof(r.type) - 1;
            memcpy(r.type, in + pos + 14, l);
        }
        if (eol - pos == 17 && memcmp(in + pos, "Connection: close", 17) == 0) r.connection_close = 1;
        for (size_t i = pos; i < eol; i++) {
            if ((unsigned char)in[i] < 0x20 || (unsigned char)in[i] > 0x7E) r.well_formed = 0;
        }
        pos = eol + 2;
    }
    return r;
}

/* One whole exchange: connect, send the request, read until the server closes */
static struct response fetch(const char *request) {
    struct client *c = client_open(0, request, strlen(request));
    for (int ms = 0; ms < 20000 && !c->closed; ms++) step(1);
    return parse_response(c);
}

static int body_is(const struct response *r, const char *text) {
    return r->body_len == strlen(text) && memcmp(r->body, text, r->body_len) == 0;
}

/* ------------------------------------------------------------------ */

static void test_requests(void) {
    printf("http: requests and responses\n");
    struct response r;

    fresh();
    r = fetch("GET / HTTP/1.1\r\nHost: 192.168.50.2\r\nUser-Agent: test\r\nAccept: */*\r\n\r\n");
    CHECK(r.well_formed);
    CHECK_EQ(r.status, 200);
    CHECK(strcmp(r.type, "text/html; charset=utf-8") == 0);
    CHECK_EQ(r.content_length, (long)sizeof(PAGE_ROOT) - 1);
    CHECK(r.connection_close);
    CHECK(body_is(&r, PAGE_ROOT));
    CHECK_EQ(g_c[0].closed, 1);             /* the server closed the connection */
    CHECK(server_idle());
    CHECK_EQ(g_srv.http.requests, 1);
    CHECK(strstr((const char *)g_c[0].in, "\r\nX-Content-Type-Options: nosniff\r\n") != NULL);
    CHECK(strstr((const char *)g_c[0].in, "\r\nCache-Control: no-store\r\n") != NULL);

    /* HTTP/1.0, and a request with no headers at all */
    r = fetch("GET / HTTP/1.0\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, PAGE_ROOT));

    /* HEAD: the same headers, no body */
    r = fetch("HEAD / HTTP/1.1\r\nHost: 192.168.50.2\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.content_length, (long)sizeof(PAGE_ROOT) - 1);
    CHECK_EQ(r.body_len, 0);

    /* A body much larger than TCP's buffers, taken through the client's
     * small receive window */
    r = fetch("GET /big HTTP/1.1\r\nHost: 192.168.50.2\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.content_length, (long)sizeof(g_big));
    CHECK_EQ(r.body_len, sizeof(g_big));
    CHECK(r.body_len == sizeof(g_big) && memcmp(r.body, g_big, sizeof(g_big)) == 0);
    r = fetch("HEAD /big HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.content_length, (long)sizeof(g_big));
    CHECK_EQ(r.body_len, 0);

    /* Unknown paths, and a handler that does not answer */
    r = fetch("GET /nothing-here HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 404);
    CHECK(body_is(&r, "404 Not Found\n"));
    CHECK(strcmp(r.type, "text/plain") == 0);
    r = fetch("GET /BIG HTTP/1.1\r\n\r\n");          /* paths are case-sensitive */
    CHECK_EQ(r.status, 404);
    r = fetch("GET /big/ HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 404);
    r = fetch("GET /%62ig HTTP/1.1\r\n\r\n");        /* escapes in the path are not decoded */
    CHECK_EQ(r.status, 404);

    /* No body, and a handler that answers twice */
    r = fetch("GET /empty HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 204);
    CHECK_EQ(r.content_length, 0);
    CHECK_EQ(r.body_len, 0);
    r = fetch("GET /twice HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, "first"));

    /* The query: split off the path, parameters decoded */
    r = fetch("GET /dyn?x=a%20b+c%21&y=1 HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, "x=[a b c!] query=[x=a%20b+c%21&y=1]"));
    r = fetch("GET /dyn?y=1&x=second HTTP/1.1\r\n\r\n");
    CHECK(body_is(&r, "x=[second] query=[y=1&x=second]"));
    r = fetch("GET /dyn?x= HTTP/1.1\r\n\r\n");
    CHECK(body_is(&r, "x=[] query=[x=]"));
    r = fetch("GET /dyn HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 400);
    r = fetch("GET /dyn? HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 400);
    r = fetch("GET /dyn?xx=1 HTTP/1.1\r\n\r\n");     /* another name that starts the same */
    CHECK_EQ(r.status, 400);
    r = fetch("GET /dyn?x=%zz HTTP/1.1\r\n\r\n");    /* not an escape */
    CHECK_EQ(r.status, 400);
    r = fetch("GET /dyn?x=%4 HTTP/1.1\r\n\r\n");     /* an escape cut short */
    CHECK_EQ(r.status, 400);
    r = fetch("GET /dyn?x=a%00b HTTP/1.1\r\n\r\n");  /* a zero byte */
    CHECK_EQ(r.status, 400);
    r = fetch("GET /dyn?x=0123456789012345678901234567890123456789 HTTP/1.1\r\n\r\n");  /* too long for the handler's buffer */
    CHECK_EQ(r.status, 400);

    /* POST with a body */
    r = fetch("POST /echo HTTP/1.1\r\nHost: 192.168.50.2\r\nContent-Type: text/plain\r\nContent-Length: 11\r\n\r\nhello world");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, "hello world"));
    r = fetch("POST /echo HTTP/1.1\r\ncontent-length:   3  \r\n\r\nabc");   /* any case, spaces round the value */
    CHECK(body_is(&r, "abc"));
    r = fetch("POST /echo HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body_len, 0);
    r = fetch("POST /echo HTTP/1.1\r\n\r\n");        /* no length: no body */
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body_len, 0);
    r = fetch("POST /echo HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc");
    CHECK(body_is(&r, "abc"));
    r = fetch("POST /form HTTP/1.1\r\nContent-Type: application/x-www-form-urlencoded\r\nContent-Length: 11\r\n\r\nled=3&on=1+");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, "led 3 on 1 "));
    r = fetch("GET /form HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 405);
    {   /* the largest body that fits */
        static char req[NET_HTTP_REQ_MAX + 200];
        const char *head = "POST /echo HTTP/1.1\r\nContent-Length: ";
        int room = NET_HTTP_REQ_MAX - 1 - (int)strlen(head) - 3 - 4;
        int n = snprintf(req, sizeof(req), "%s%d\r\n\r\n", head, room);
        for (int i = 0; i < room; i++) req[n + i] = (char)('A' + i % 26);
        req[n + room] = 0;
        CHECK_EQ(n + room, NET_HTTP_REQ_MAX - 1);
        r = fetch(req);
        CHECK_EQ(r.status, 200);
        CHECK(r.body_len == (size_t)room && memcmp(r.body, req + n, (size_t)room) == 0);
        /* one byte more is too much */
        n = snprintf(req, sizeof(req), "%s%d\r\n\r\n", head, room + 1);
        for (int i = 0; i < room + 1; i++) req[n + i] = 'B';
        req[n + room + 1] = 0;
        r = fetch(req);
        CHECK_EQ(r.status, 413);
    }

    /* The request arriving one byte at a time */
    {
        const char *req = "POST /echo HTTP/1.1\r\nHost: 192.168.50.2\r\nContent-Length: 5\r\n\r\n12345";
        struct client *c = client_open(0, NULL, 0);
        for (int ms = 0; ms < 100 && !c->connected; ms++) step(1);
        CHECK(c->connected);
        for (size_t i = 0; i < strlen(req); i++) {
            CHECK_EQ(tcp_send(&g_cli, c->sock, (const uint8_t *)req + i, 1), 1);
            step(1);
        }
        for (int ms = 0; ms < 2000 && !c->closed; ms++) step(1);
        r = parse_response(c);
        CHECK_EQ(r.status, 200);
        CHECK(body_is(&r, "12345"));
    }

    /* A client that closes its side right after the request is still
     * answered. (This stack, as the client, throws away what arrives after
     * its own close, so the answer is looked for on the server's side; a
     * client that reads it is in the interoperability test.) */
    {
        const char *req = "GET / HTTP/1.1\r\n\r\n";
        uint32_t requests = g_srv.http.requests, sent = g_srv.stats.tcp_tx;
        struct client *c = client_open(0, req, strlen(req));
        c->half_close = 1;
        for (int ms = 0; ms < 5000 && !c->closed; ms++) step(1);
        CHECK(c->closed);
        CHECK_EQ(g_srv.http.requests, requests + 1);
        CHECK(g_srv.stats.tcp_tx >= sent + 3);
        CHECK(server_idle());
    }

    /* A second request on the same connection is not answered */
    r = fetch("GET / HTTP/1.1\r\n\r\nGET /big HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, PAGE_ROOT));

    /* Many requests one after the other: nothing is used up. (The server
     * closes first each time, so its sockets linger; they are reused.) */
    fresh();
    int ok = 0;
    for (int i = 0; i < 300; i++) {
        r = fetch(i % 3 ? "GET / HTTP/1.1\r\n\r\n" : "GET /dyn?x=7 HTTP/1.1\r\n\r\n");
        ok += r.status == 200;
    }
    CHECK_EQ(ok, 300);
    CHECK(server_idle());
    CHECK_EQ(g_srv.http.refused, 0);
    CHECK(g_now < 1000 + 20000);            /* without waiting for the lingering to end */
    run(NET_TCP_TIME_WAIT_MS + 100);
    {
        int used = 0;
        for (int i = 0; i < NET_TCP_SOCKETS; i++) used += g_srv.tcp[i].state != 0;
        CHECK_EQ(used, 0);
    }

    /* Starting twice, stopping, starting again */
    CHECK_EQ(http_start(&g_srv, 8080, handler), -1);
    http_stop(&g_srv);
    {
        struct client *c = client_open(0, "GET / HTTP/1.1\r\n\r\n", 18);
        for (int ms = 0; ms < 3000 && !c->closed; ms++) step(1);
        CHECK_EQ(c->connected, 0);              /* refused */
    }
    CHECK_EQ(http_start(&g_srv, 80, handler), 0);
    r = fetch("GET / HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 200);
}

static void test_bad_requests(void) {
    printf("http: requests that are refused\n");
    struct response r;
    static char longreq[2000];

    fresh();
    static const struct { const char *req; int status; } cases[] = {
        {"GET\r\n\r\n", 400},
        {"GET /\r\n\r\n", 400},                                  /* no version */
        {"GET  / HTTP/1.1\r\n\r\n", 400},                        /* two spaces */
        {" GET / HTTP/1.1\r\n\r\n", 400},
        {"GET / HTTP/1.1 \r\n\r\n", 400},
        {"GET / HTTP/1.1 extra\r\n\r\n", 400},
        {"GET / HTTX/1.1\r\n\r\n", 400},
        {"GET / http/1.1\r\n\r\n", 400},
        {"GET / HTTP/11\r\n\r\n", 400},
        {"GET / HTTP/2.0\r\n\r\n", 505},
        {"GET / HTTP/0.9\r\n\r\n", 505},
        {"GET index.html HTTP/1.1\r\n\r\n", 400},                /* no leading slash */
        {"GET http://board/ HTTP/1.1\r\n\r\n", 400},             /* a proxy request */
        {"GET * HTTP/1.1\r\n\r\n", 400},
        {"GET /a\tb HTTP/1.1\r\n\r\n", 400},                     /* a control character in the path */
        {"GET /a\x7f HTTP/1.1\r\n\r\n", 400},
        {"GET /caf\xc3\xa9 HTTP/1.1\r\n\r\n", 400},              /* not ASCII */
        {"GET / HTTP/1.1\rX: y\r\n\r\n", 400},                   /* a bare CR */
        {"get / HTTP/1.1\r\n\r\n", 501},                         /* methods are case-sensitive */
        {"PUT / HTTP/1.1\r\n\r\n", 501},
        {"DELETE / HTTP/1.1\r\n\r\n", 501},
        {"OPTIONS / HTTP/1.1\r\n\r\n", 501},
        {"CONNECT / HTTP/1.1\r\n\r\n", 501},
        {"GETX / HTTP/1.1\r\n\r\n", 501},
        {"GET / HTTP/1.1\r\nno colon here\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\n: no name\r\n\r\n", 400},
        {"GET / HTTP/1.1\r\nA: b\rC: d\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: abc\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: 3 4\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length:\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: 0x10\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabcd", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: 4000000000\r\n\r\n", 400},
        {"POST /echo HTTP/1.1\r\nContent-Length: 600\r\n\r\n", 413},
        {"POST /echo HTTP/1.1\r\nContent-Length: 65536\r\n\r\n", 413},
        {"POST /echo HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n0\r\n\r\n", 501},
        {"POST /echo HTTP/1.1\r\ntransfer-encoding: identity\r\nContent-Length: 3\r\n\r\nabc", 501},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int before = g_handler_calls;
        r = fetch(cases[i].req);
        if (r.status != cases[i].status) printf("  case %u: \"%.30s...\"\n", i, cases[i].req);
        CHECK_EQ(r.status, cases[i].status);
        CHECK(r.well_formed && r.connection_close);
        CHECK_EQ(g_handler_calls, before);      /* the handler never sees them */
        CHECK(server_idle());
    }
    CHECK_EQ(g_srv.http.bad_requests, sizeof(cases) / sizeof(cases[0]));

    /* Headers longer than the buffer: refused as soon as the buffer is full */
    int n = snprintf(longreq, sizeof(longreq), "GET / HTTP/1.1\r\nCookie: ");
    memset(longreq + n, 'x', 1200);
    strcpy(longreq + n + 1200, "\r\n\r\n");
    r = fetch(longreq);
    CHECK_EQ(r.status, 431);
    /* ... and a path longer than the buffer */
    n = snprintf(longreq, sizeof(longreq), "GET /");
    memset(longreq + n, 'a', 1500);
    strcpy(longreq + n + 1500, " HTTP/1.1\r\n\r\n");
    r = fetch(longreq);
    CHECK_EQ(r.status, 431);
    /* A request that just fits */
    n = snprintf(longreq, sizeof(longreq), "GET / HTTP/1.1\r\nX: ");
    memset(longreq + n, 'x', (size_t)(NET_HTTP_REQ_MAX - 1 - n - 4));
    strcpy(longreq + NET_HTTP_REQ_MAX - 1 - 4, "\r\n\r\n");
    r = fetch(longreq);
    CHECK_EQ(r.status, 200);

    /* Lines ended with LF only never make a complete request: timed out */
    {
        uint32_t t0 = g_now;
        r = fetch("GET / HTTP/1.1\nHost: x\n\n");
        CHECK_EQ(r.status, 408);
        CHECK(g_now - t0 >= NET_HTTP_REQUEST_TIMEOUT_MS && g_now - t0 < NET_HTTP_REQUEST_TIMEOUT_MS + 1000);
    }
    CHECK(server_idle());
}

static void test_cross_site(void) {
    printf("http: requests a browser was tricked into making\n");
    struct response r;
    char req[300];

    fresh();
    /* The Host header must name the device: its address or its host name */
    static const struct { const char *host; int status; } hosts[] = {
        {"192.168.50.2", 200}, {"192.168.50.2:80", 200}, {"192.168.50.2:8080", 200},
        {NET_DHCP_HOSTNAME, 200}, {"COLDFIRE", 200}, {"coldfire:80", 200},
        {"evil.example", 403}, {"evil.example:80", 403},
        {"192.168.50.20", 403}, {"192.168.50.2.evil.example", 403}, {"192.168.50", 403},
        {"coldfire.evil.example", 403}, {"coldfir", 403}, {"xcoldfire", 403},
        {"192.168.50.2:", 403}, {":80", 403}, {"192.168.50.2:80:80", 403}, {"192.168.50.2 x", 403},
        {"0.0.0.0", 403}, {"localhost", 403}, {"192.168.50.1", 403},
    };
    for (unsigned i = 0; i < sizeof(hosts) / sizeof(hosts[0]); i++) {
        int before = g_handler_calls;
        snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nHost: %s\r\n\r\n", hosts[i].host);
        r = fetch(req);
        if (r.status != hosts[i].status) printf("  Host: %s\n", hosts[i].host);
        CHECK_EQ(r.status, hosts[i].status);
        CHECK_EQ(g_handler_calls, before + (hosts[i].status == 200));
    }
    r = fetch("GET / HTTP/1.1\r\nHost:\r\n\r\n");               /* empty */
    CHECK_EQ(r.status, 403);
    CHECK(body_is(&r, "403 Forbidden\n"));
    r = fetch("GET / HTTP/1.1\r\nHost: 192.168.50.2\r\nHost: evil.example\r\n\r\n");
    CHECK_EQ(r.status, 400);                                    /* two of them */
    r = fetch("GET / HTTP/1.1\r\nHost: evil.example\r\nHost: 192.168.50.2\r\n\r\n");
    CHECK_EQ(r.status, 400);
    r = fetch("GET / HTTP/1.0\r\n\r\n");                          /* none: not a browser */
    CHECK_EQ(r.status, 200);
    r = fetch("GET / HTTP/1.1\r\nhOsT:   192.168.50.2  \r\n\r\n");
    CHECK_EQ(r.status, 200);

    /* A POST must come from one of the device's own pages, if the browser says where from */
    static const struct { const char *host; const char *origin; int status; } posts[] = {
        {"192.168.50.2", "http://192.168.50.2", 200},
        {"192.168.50.2:8080", "http://192.168.50.2:8080", 200},
        {"coldfire", "http://coldfire", 200},
        {"coldfire", "HTTP://COLDFIRE", 200},
        {"192.168.50.2", "http://evil.example", 403},
        {"192.168.50.2", "https://192.168.50.2", 403},
        {"192.168.50.2", "http://192.168.50.2:8080", 403},
        {"192.168.50.2:8080", "http://192.168.50.2", 403},
        {"192.168.50.2", "http://192.168.50.2.evil.example", 403},
        {"192.168.50.2", "http://192.168.50.20", 403},
        {"192.168.50.2", "http://192.168.50.", 403},
        {"192.168.50.2", "null", 403},
        {"192.168.50.2", "", 403},
        {"192.168.50.2", "192.168.50.2", 403},
        {"coldfire", "http://192.168.50.2", 403},     /* another name for us is still another origin */
    };
    for (unsigned i = 0; i < sizeof(posts) / sizeof(posts[0]); i++) {
        int before = g_handler_calls;
        snprintf(req, sizeof(req), "POST /echo HTTP/1.1\r\nHost: %s\r\nOrigin: %s\r\nContent-Length: 2\r\n\r\nhi",
                 posts[i].host, posts[i].origin);
        r = fetch(req);
        if (r.status != posts[i].status) printf("  Host: %s  Origin: %s\n", posts[i].host, posts[i].origin);
        CHECK_EQ(r.status, posts[i].status);
        CHECK_EQ(g_handler_calls, before + (posts[i].status == 200));
        if (posts[i].status == 200) CHECK(body_is(&r, "hi"));
    }
    /* the order of the two headers does not matter */
    r = fetch("POST /echo HTTP/1.1\r\nOrigin: http://evil.example\r\nHost: 192.168.50.2\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 403);
    r = fetch("POST /echo HTTP/1.1\r\nOrigin: http://192.168.50.2\r\nHost: 192.168.50.2\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 200);
    /* an Origin without a Host to compare it with is refused; two Origins are malformed */
    r = fetch("POST /echo HTTP/1.1\r\nOrigin: http://192.168.50.2\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 403);
    r = fetch("POST /echo HTTP/1.1\r\nHost: 192.168.50.2\r\nOrigin: http://192.168.50.2\r\nOrigin: http://evil.example\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 400);
    /* no Origin at all (curl, a script): allowed */
    r = fetch("POST /echo HTTP/1.1\r\nHost: 192.168.50.2\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 200);
    /* reading (GET) from another site's page is not refused here: the
     * browser itself keeps that page from seeing the answer */
    r = fetch("GET / HTTP/1.1\r\nHost: 192.168.50.2\r\nOrigin: http://evil.example\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK(g_srv.http.forbidden >= 25);

    /* Every response forbids framing */
    CHECK(strstr((const char *)g_c[0].in, "\r\nX-Frame-Options: DENY\r\n") != NULL);
    r = fetch("GET /nothing HTTP/1.1\r\n\r\n");
    CHECK(strstr((const char *)g_c[0].in, "\r\nX-Frame-Options: DENY\r\n") != NULL);

    /* The address check follows the address */
    net_set_ip4(&g_srv, IP4(192, 168, 50, 77), IP_MASK, IP4_ANY);
    r = fetch("GET / HTTP/1.1\r\nHost: 192.168.50.2\r\n\r\n");
    CHECK_EQ(r.status, 0);                  /* nobody at the old address */
}

/* ---- helpers for the password tests ---- */

/* Base64, written independently of the stack's decoder */
static void b64(const char *in, char *out) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t len = strlen(in), o = 0;
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = (unsigned char)in[i] << 16;
        if (i + 1 < len) v |= (unsigned char)in[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned char)in[i + 2];
        out[o++] = tbl[v >> 18];
        out[o++] = tbl[(v >> 12) & 63];
        out[o++] = i + 1 < len ? tbl[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? tbl[v & 63] : '=';
    }
    out[o] = 0;
}

/* GET / with the given user:password (NULL: no Authorization header) */
static struct response get_as(const char *credentials) {
    static char req[1500], enc[1000];      /* room for the over-long credentials below */
    if (credentials) {
        b64(credentials, enc);
        snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nHost: 192.168.50.2\r\nAuthorization: Basic %s\r\n\r\n", enc);
    } else {
        snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nHost: 192.168.50.2\r\n\r\n");
    }
    return fetch(req);
}

/* GET / with a literal Authorization header value */
static struct response get_with_header(const char *value) {
    static char req[1200];
    snprintf(req, sizeof(req), "GET / HTTP/1.1\r\nAuthorization: %s\r\n\r\n", value);
    return fetch(req);
}

/* Give the client another address (it keeps its MAC address) */
static void client_address(ip4_t ip) {
    net_set_ip4(&g_cli, ip, IP_MASK, IP4_ANY);
    wire_settle();
}

#define USER "admin"
#define PASS "s3cret-Pass"
#define GOOD USER ":" PASS

static void test_password(void) {
    printf("http: password\n");
    struct response r;
    int calls;

    fresh();
    http_set_password(&g_srv, USER, PASS);

    /* Without a password: asked for one, in the way browsers understand */
    calls = g_handler_calls;
    r = get_as(NULL);
    CHECK_EQ(r.status, 401);
    CHECK(r.well_formed && r.connection_close);
    CHECK(body_is(&r, "401 Unauthorized\n"));
    CHECK(strstr((const char *)g_c[0].in, "\r\nWWW-Authenticate: Basic realm=\"" NET_HTTP_REALM "\", charset=\"UTF-8\"\r\n") != NULL);
    CHECK_EQ(g_handler_calls, calls);
    CHECK_EQ(g_srv.http.unauthorized, 1);
    r = fetch("HEAD / HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 401);
    CHECK_EQ(r.body_len, 0);
    r = fetch("POST /echo HTTP/1.1\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 401);
    r = fetch("GET /nothing HTTP/1.1\r\n\r\n");      /* not even which pages exist is told */
    CHECK_EQ(r.status, 401);
    CHECK_EQ(g_handler_calls, calls);
    /* asking costs nothing: the right password works straight afterwards */

    /* With it */
    r = get_as(GOOD);
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, PAGE_ROOT));
    CHECK(strstr((const char *)g_c[0].in, "WWW-Authenticate") == NULL);
    CHECK_EQ(g_handler_calls, calls + 1);
    {   /* the scheme in any case, several spaces, and no padding */
        char enc[64], value[100];
        b64(GOOD, enc);
        snprintf(value, sizeof(value), "basic    %s", enc);
        r = get_with_header(value);
        CHECK_EQ(r.status, 200);
        snprintf(value, sizeof(value), "BASIC %s", enc);
        while (value[strlen(value) - 1] == '=') value[strlen(value) - 1] = 0;
        r = get_with_header(value);
        CHECK_EQ(r.status, 200);
    }

    /* Everything that is not exactly the user and the password is refused.
     * (The table of addresses is cleared before each, so that none has to wait.) */
    static const char *wrong[] = {
        "admin:wrong", "admin:", ":" PASS, "admin", "", ":", "admin:s3cret-Pas", "admin:s3cret-Pass1",
        "admin:s3cret-pass", "Admin:" PASS, "admin :" PASS, "admin: " PASS, "admin:" PASS " ",
        "root:" PASS, "admi:n" PASS, "admin:" PASS ":" PASS, "admin:" PASS "\n", PASS ":admin",
        "admin:s3cret-PasT", "bdmin:" PASS,
    };
    for (unsigned i = 0; i < sizeof(wrong) / sizeof(wrong[0]); i++) {
        http_set_password(&g_srv, USER, PASS);
        calls = g_handler_calls;
        r = get_as(wrong[i]);
        if (r.status != 401) printf("  credentials \"%s\"\n", wrong[i]);
        CHECK_EQ(r.status, 401);
        CHECK_EQ(g_handler_calls, calls);
    }
    static const char *bad_headers[] = {
        "Basic", "Basic ", "Basic !!!!", "Basic YWRtaW46czNjcmV0LVBhc3M*", "Basic Y", "Basic =", "Basic ====",
        "Bearer YWRtaW46czNjcmV0LVBhc3M=", "Digest username=\"admin\"", "YWRtaW46czNjcmV0LVBhc3M=",
        "Basic,YWRtaW46czNjcmV0LVBhc3M=", "BasicYWRtaW46czNjcmV0LVBhc3M=", "Basic YWRtaW46 czNjcmV0LVBhc3M=",
    };
    for (unsigned i = 0; i < sizeof(bad_headers) / sizeof(bad_headers[0]); i++) {
        http_set_password(&g_srv, USER, PASS);
        calls = g_handler_calls;
        r = get_with_header(bad_headers[i]);
        if (r.status != 401) printf("  header \"%s\"\n", bad_headers[i]);
        CHECK_EQ(r.status, 401);
        CHECK_EQ(g_handler_calls, calls);
    }
    {   /* credentials far longer than any we would take */
        static char longcred[700];
        memset(longcred, 'a', sizeof(longcred) - 1);
        memcpy(longcred, GOOD, strlen(GOOD));
        http_set_password(&g_srv, USER, PASS);
        r = get_as(longcred);
        CHECK(r.status == 401 || r.status == 431);
    }
    /* two Authorization headers are malformed */
    http_set_password(&g_srv, USER, PASS);
    r = fetch("GET / HTTP/1.1\r\nAuthorization: Basic YWRtaW46czNjcmV0LVBhc3M=\r\nAuthorization: Basic eDp5\r\n\r\n");
    CHECK_EQ(r.status, 400);

    /* A password may contain a colon; a user name of nothing is possible */
    http_set_password(&g_srv, "u", "p:w:d");
    r = get_as("u:p:w:d");
    CHECK_EQ(r.status, 200);
    http_set_password(&g_srv, "", "only");
    r = get_as(":only");
    CHECK_EQ(r.status, 200);

    /* The checks on where a request comes from are made first: the right
     * password does not get a tricked browser in */
    http_set_password(&g_srv, USER, PASS);
    r = fetch("GET / HTTP/1.1\r\nHost: evil.example\r\nAuthorization: Basic YWRtaW46czNjcmV0LVBhc3M=\r\n\r\n");
    CHECK_EQ(r.status, 403);
    r = fetch("POST /echo HTTP/1.1\r\nHost: 192.168.50.2\r\nOrigin: http://evil.example\r\n"
              "Authorization: Basic YWRtaW46czNjcmV0LVBhc3M=\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 403);
    r = fetch("POST /echo HTTP/1.1\r\nHost: 192.168.50.2\r\nOrigin: http://192.168.50.2\r\n"
              "Authorization: Basic YWRtaW46czNjcmV0LVBhc3M=\r\nContent-Length: 2\r\n\r\nhi");
    CHECK_EQ(r.status, 200);
    CHECK(body_is(&r, "hi"));

    /* ---- Guessing is slowed down ---- */
    http_set_password(&g_srv, USER, PASS);
    calls = g_handler_calls;
    r = get_as("admin:guess1");
    CHECK_EQ(r.status, 401);
    CHECK_EQ(g_srv.http.track[0].ip, IP_CLI);
    /* now this address has to wait a second: nothing it sends is looked
     * at, not even the right password */
    r = get_as(GOOD);
    CHECK_EQ(r.status, 429);
    CHECK(body_is(&r, "429 Too Many Requests\n"));
    r = get_as("admin:guess2");
    CHECK_EQ(r.status, 429);
    CHECK_EQ(g_handler_calls, calls);
    CHECK_EQ(g_srv.http.track[0].fails, 1);         /* the unread guess did not count */
    r = get_as(NULL);                               /* asking is still answered */
    CHECK_EQ(r.status, 401);
    run(1100);
    r = get_as(GOOD);
    CHECK_EQ(r.status, 200);
    CHECK_EQ(g_srv.http.track[0].ip, IP4_ANY);      /* and all is forgiven */

    /* each further wrong one doubles the wait: 1, 2, 4 ... seconds */
    uint32_t waits[9];
    for (int i = 0; i < 9; i++) {
        r = get_as("admin:nope");
        CHECK_EQ(r.status, 401);
        waits[i] = g_srv.http.track[0].until_ms - g_now;
        /* just before the wait is over: still held off; just after: looked at again */
        run(waits[i] > 300 ? waits[i] - 300 : 0);
        r = get_as(GOOD);
        if (waits[i] > 600) CHECK_EQ(r.status, 429);
        run(600);
    }
    CHECK(waits[0] > 900 && waits[0] <= 1000);
    CHECK(waits[1] > 1900 && waits[1] <= 2000);
    CHECK(waits[2] > 3900 && waits[2] <= 4000);
    CHECK(waits[6] > 63000 && waits[6] <= 64000);
    CHECK(waits[8] > 63000 && waits[8] <= 64000);   /* no longer than about a minute */
    r = get_as(GOOD);
    CHECK_EQ(r.status, 200);

    /* An address that stops guessing is forgotten after a while */
    r = get_as("admin:nope");
    CHECK_EQ(g_srv.http.track[0].ip, IP_CLI);
    run(1000 + 120000 + 200);
    CHECK_EQ(g_srv.http.track[0].ip, IP4_ANY);

    /* The wait is per address: another one is not held up */
    http_set_password(&g_srv, USER, PASS);
    r = get_as("admin:nope");
    CHECK_EQ(r.status, 401);
    client_address(IP4(192, 168, 50, 30));
    r = get_as(GOOD);
    CHECK_EQ(r.status, 200);
    client_address(IP_CLI);
    r = get_as(GOOD);
    CHECK_EQ(r.status, 429);                        /* the first is still waiting */

    /* Somebody guessing from more addresses than the table holds gains
     * nothing by it: addresses not in the table then wait as well */
    http_set_password(&g_srv, USER, PASS);
    for (int i = 0; i < NET_HTTP_AUTH_TRACK; i++) {
        client_address(IP4(192, 168, 50, (uint8_t)(100 + i)));
        r = get_as("admin:nope");
        CHECK_EQ(r.status, 401);
    }
    CHECK_EQ(g_srv.http.others_wait, 0);
    client_address(IP4(192, 168, 50, 150));
    r = get_as("admin:nope");                       /* one more: pushes one out */
    CHECK_EQ(r.status, 401);
    CHECK_EQ(g_srv.http.others_wait, 1);
    client_address(IP4(192, 168, 50, 151));
    calls = g_handler_calls;
    r = get_as("admin:nope");                       /* a fresh address: not looked at */
    CHECK_EQ(r.status, 429);
    r = get_as(GOOD);
    CHECK_EQ(r.status, 429);
    CHECK_EQ(g_handler_calls, calls);
    run(1100);
    r = get_as(GOOD);                               /* after a second it is */
    CHECK_EQ(r.status, 200);
    client_address(IP_CLI);

    /* Many random Authorization headers: none gets in, nothing breaks */
    http_set_password(&g_srv, USER, PASS);
    srand(4711);
    int got_in = 0;
    static char value[700];
    for (int i = 0; i < 20000; i++) {
        int len = rand() % 600;
        int at = sprintf(value, rand() % 4 ? "Basic " : "");
        for (int k = 0; k < len; k++) {
            value[at + k] = rand() % 3 ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/="[rand() % 65]
                                       : (char)(33 + rand() % 94);
        }
        value[at + len] = 0;
        g_srv.http.track[0].ip = g_srv.http.track[1].ip = IP4_ANY;     /* no waiting in this test */
        r = get_with_header(value);
        if (r.status == 200) got_in++;
        if (r.status != 401 && r.status != 400 && r.status != 431) { CHECK_EQ(r.status, 401); break; }
    }
    CHECK_EQ(got_in, 0);

    /* The password taken away again: open as before */
    http_set_password(&g_srv, USER, NULL);
    r = get_as(NULL);
    CHECK_EQ(r.status, 200);
    r = get_as("any:thing");                        /* and an unneeded one does no harm */
    CHECK_EQ(r.status, 200);
}

static void test_local_only(void) {
    printf("http: clients from outside the subnet\n");
    struct response r;
    int calls;

    /* A client on another network, reaching the device through a router
     * (here: each is the other's gateway on the same wire) */
    fresh();
    net_set_ip4(&g_srv, IP_SRV, IP_MASK, IP4(10, 1, 1, 1));
    net_set_ip4(&g_cli, IP4(10, 1, 1, 1), IP4(255, 0, 0, 0), IP_SRV);
    calls = g_handler_calls;
    struct client *c = client_open(0, "GET / HTTP/1.1\r\n\r\n", 18);
    for (int ms = 0; ms < 5000 && !c->closed; ms++) step(1);
    CHECK(c->connected);                    /* TCP got through ... */
    CHECK(c->closed);                       /* ... and the web server hung up at once */
    CHECK_EQ(c->in_len, 0);
    CHECK_EQ(g_handler_calls, calls);
    CHECK_EQ(g_srv.http.not_local, 1);
    CHECK_EQ(g_srv.http.requests, 0);
    CHECK(server_idle());

    /* just outside the subnet, and just inside */
    net_set_ip4(&g_cli, IP4(192, 168, 51, 1), IP4(255, 255, 0, 0), IP4_ANY);
    net_set_ip4(&g_srv, IP_SRV, IP_MASK, IP4(192, 168, 51, 1));
    r = fetch("GET / HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 0);
    CHECK_EQ(g_srv.http.not_local, 2);
    net_set_ip4(&g_cli, IP4(192, 168, 50, 254), IP_MASK, IP4_ANY);
    r = fetch("GET / HTTP/1.1\r\n\r\n");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(g_srv.http.not_local, 2);

    /* the right password makes no difference to where one is */
    http_set_password(&g_srv, USER, PASS);
    net_set_ip4(&g_cli, IP4(10, 1, 1, 1), IP4(255, 0, 0, 0), IP_SRV);
    net_set_ip4(&g_srv, IP_SRV, IP_MASK, IP4(10, 1, 1, 1));
    r = get_as(GOOD);
    CHECK_EQ(r.status, 0);
    CHECK_EQ(g_srv.http.not_local, 3);
}

static void test_timeouts(void) {
    printf("http: clients that stall\n");
    struct response r;
    struct client *c;

    /* Connects and says nothing */
    fresh();
    c = client_open(0, NULL, 0);
    run(NET_HTTP_REQUEST_TIMEOUT_MS - 200);
    CHECK(c->connected && !c->closed);
    CHECK(!server_idle());
    run(2000);
    CHECK(c->closed);
    r = parse_response(c);
    CHECK_EQ(r.status, 408);
    CHECK(server_idle());
    CHECK_EQ(g_srv.http.timeouts, 1);

    /* Sends its request in dribbles: the time limit is for the whole request */
    fresh();
    c = client_open(0, NULL, 0);
    run(50);
    const char *slow = "GET / HTTP/1.1\r\nX-A: 1\r\nX-B: 2\r\nX-C: 3\r\nX-D: 4\r\n";
    for (size_t i = 0; i < strlen(slow) && c->sock; i++) {
        tcp_send(&g_cli, c->sock, (const uint8_t *)slow + i, 1);
        run(200);
    }
    CHECK(c->closed);
    r = parse_response(c);
    CHECK_EQ(r.status, 408);
    CHECK(server_idle());

    /* Starts a request, then closes: the server gives up at once */
    fresh();
    c = client_open(0, "GET / HT", 8);
    c->half_close = 1;
    run(500);
    CHECK(c->closed);
    CHECK_EQ(c->in_len, 0);
    CHECK(server_idle());

    /* Asks for a big page and does not read it: dropped when no progress
     * has been made for NET_HTTP_SEND_TIMEOUT_MS */
    fresh();
    c = client_open(0, "GET /big HTTP/1.1\r\n\r\n", 21);
    c->reading = 0;
    run(NET_HTTP_SEND_TIMEOUT_MS - 1000);
    CHECK(!server_idle());
    CHECK(!c->closed);
    run(3000);
    CHECK(server_idle());
    CHECK(c->closed);                       /* reset by the server */
    CHECK_EQ(g_srv.http.timeouts, 1);
    {
        int used = 0;
        for (int i = 0; i < NET_TCP_SOCKETS; i++) used += g_srv.tcp[i].state != 0;
        CHECK_EQ(used, 0);
    }

    /* Reads a little now and then, so there is always progress: dropped
     * when the exchange as a whole has taken NET_HTTP_TOTAL_TIMEOUT_MS */
    fresh();
    c = client_open(0, "GET /big HTTP/1.1\r\n\r\n", 21);
    c->read_limit = 400;
    uint32_t t0 = g_now;
    while (!c->closed && g_now - t0 < NET_HTTP_TOTAL_TIMEOUT_MS + 5000) {
        run(1000);
        if (c->sock) client_read(c);
    }
    CHECK(c->closed);
    if (!(g_now - t0 >= NET_HTTP_TOTAL_TIMEOUT_MS && g_now - t0 < NET_HTTP_TOTAL_TIMEOUT_MS + 3000)) {
        printf("  dropped after %u ms with %zu bytes read\n", (unsigned)(g_now - t0), c->in_len);
    }
    CHECK(g_now - t0 >= NET_HTTP_TOTAL_TIMEOUT_MS && g_now - t0 < NET_HTTP_TOTAL_TIMEOUT_MS + 3000);
    CHECK(c->in_len < sizeof(g_big));
    CHECK(server_idle());

    /* Stalled clients take up the request slots; one more is turned away
     * at once, and gets in when a slot frees up */
    fresh();
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        client_open(i, "GET / HTTP/1.1\r\n", 16);       /* incomplete */
    }
    run(100);
    CHECK(!server_idle());
    c = client_open(NET_HTTP_CONNS, "GET / HTTP/1.1\r\n\r\n", 18);
    run(500);
    CHECK(c->closed);
    CHECK_EQ(c->in_len, 0);
    CHECK_EQ(g_srv.http.refused, 1);
    run(NET_HTTP_REQUEST_TIMEOUT_MS + 500);             /* the stalled ones time out */
    CHECK(server_idle());
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        r = parse_response(&g_c[i]);
        CHECK_EQ(r.status, 408);
    }
    c = client_open(NET_HTTP_CONNS, "GET / HTTP/1.1\r\n\r\n", 18);
    for (int ms = 0; ms < 3000 && !c->closed; ms++) step(1);
    r = parse_response(c);
    CHECK_EQ(r.status, 200);

    /* As many requests at once as there are slots are all served */
    fresh();
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        client_open(i, "GET /big HTTP/1.1\r\n\r\n", 21);
    }
    for (int ms = 0; ms < 20000; ms++) {
        int done = 1;
        for (int i = 0; i < NET_HTTP_CONNS; i++) done &= g_c[i].closed;
        if (done) break;
        step(1);
    }
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        r = parse_response(&g_c[i]);
        CHECK_EQ(r.status, 200);
        CHECK(r.body_len == sizeof(g_big) && memcmp(r.body, g_big, sizeof(g_big)) == 0);
    }
    CHECK(server_idle());
}

static void test_helpers(void) {
    printf("http: text and parameter helpers\n");
    struct http_text t;
    char buf[16], out[8];
    struct http_request req;

    http_text_begin(&t, buf, sizeof(buf));
    http_put(&t, "n=");
    http_put_uint(&t, 0);
    http_put(&t, ",");
    http_put_uint(&t, 4294967295u);
    CHECK(strcmp(buf, "n=0,4294967295") == 0);
    CHECK_EQ(t.len, 14);
    CHECK_EQ(t.truncated, 0);
    http_put(&t, "x");
    CHECK_EQ(t.truncated, 0);
    CHECK(strcmp(buf, "n=0,4294967295x") == 0);     /* exactly full */
    http_put(&t, "yz");
    CHECK_EQ(t.truncated, 1);
    CHECK(strcmp(buf, "n=0,4294967295x") == 0);     /* nothing written past the end */
    CHECK_EQ(t.len, 15);

    http_text_begin(&t, buf, sizeof(buf));
    http_put_ip(&t, IP4(192, 168, 50, 2));
    CHECK(strcmp(buf, "192.168.50.2") == 0);
    http_text_begin(&t, buf, sizeof(buf));
    http_put_ip(&t, IP4(255, 255, 255, 255));
    CHECK(strcmp(buf, "255.255.255.255") == 0);
    http_text_begin(&t, buf, 1);
    http_put(&t, "abc");
    CHECK(buf[0] == '\0' && t.truncated);
    http_text_begin(&t, buf, 0);                    /* no room at all: nothing is written */
    http_put(&t, "abc");
    CHECK_EQ(t.len, 0);

    memset(&req, 0, sizeof(req));
    req.path = "/x";
    req.query = "a=1&bb=two&c=&d&e=x%3Dy%26z&f=1234567&g=12345678&a=again";
    CHECK(http_path_is(&req, "/x") && !http_path_is(&req, "/") && !http_path_is(&req, "/xy"));
    CHECK_EQ(http_query_param(&req, "a", out, sizeof(out)), 1);
    CHECK(strcmp(out, "1") == 0);                   /* the first one counts */
    CHECK_EQ(http_query_param(&req, "bb", out, sizeof(out)), 3);
    CHECK(strcmp(out, "two") == 0);
    CHECK_EQ(http_query_param(&req, "b", out, sizeof(out)), -1);
    CHECK_EQ(http_query_param(&req, "c", out, sizeof(out)), 0);
    CHECK_EQ(http_query_param(&req, "d", out, sizeof(out)), 0);     /* a name without a value */
    CHECK_EQ(http_query_param(&req, "e", out, sizeof(out)), 5);
    CHECK(strcmp(out, "x=y&z") == 0);
    CHECK_EQ(http_query_param(&req, "f", out, sizeof(out)), 7);     /* just fits */
    CHECK_EQ(http_query_param(&req, "g", out, sizeof(out)), -1);    /* one too long */
    CHECK_EQ(http_query_param(&req, "zz", out, sizeof(out)), -1);
    CHECK_EQ(http_query_param(&req, "", out, sizeof(out)), -1);
    CHECK_EQ(http_query_param(&req, "a", out, 0), -1);
    req.query = "";
    CHECK_EQ(http_query_param(&req, "a", out, sizeof(out)), -1);
    req.query = "=v&&&x=%";
    CHECK_EQ(http_query_param(&req, "x", out, sizeof(out)), -1);
    req.body = (const uint8_t *)"k=v+w&n=5";
    req.body_len = 9;
    CHECK_EQ(http_form_param(&req, "k", out, sizeof(out)), 3);
    CHECK(strcmp(out, "v w") == 0);
    CHECK_EQ(http_form_param(&req, "n", out, sizeof(out)), 1);
    req.body_len = 0;
    CHECK_EQ(http_form_param(&req, "k", out, sizeof(out)), -1);
}

static void test_hostile(void) {
    printf("http: damaged and random requests\n");
    static const char *seeds[] = {
        "GET / HTTP/1.1\r\nHost: 192.168.50.2\r\n\r\n",
        "GET /dyn?x=abc&y=%41 HTTP/1.1\r\nAccept: */*\r\n\r\n",
        "POST /echo HTTP/1.1\r\nContent-Length: 10\r\n\r\n0123456789",
        "POST /form HTTP/1.1\r\nContent-Length: 10\r\n\r\nled=1&on=0",
        "HEAD /big HTTP/1.0\r\n\r\n",
    };
    static uint8_t req[1200];
    int rounds = 60000, answered = 0, statuses[6] = {0}, malformed = 0;

    srand(20261222);
    fresh();
    for (int i = 0; i < rounds; i++) {
        size_t len;
        if (rand() % 8 == 0) {
            len = (size_t)(rand() % 700);
            for (size_t k = 0; k < len; k++) req[k] = (uint8_t)rand();
            if (rand() % 2 && len > 30) memcpy(req, "GET / HTTP/1.1\r\n", 16);
            if (rand() % 2 && len > 30) memcpy(req + len - 4, "\r\n\r\n", 4);
        } else {
            const char *seed = seeds[rand() % 5];
            len = strlen(seed);
            memcpy(req, seed, len);
            int damage = 1 + rand() % 4;
            for (int k = 0; k < damage; k++) {
                size_t at = (size_t)rand() % len;
                switch (rand() % 5) {
                    case 0: req[at] = (uint8_t)rand(); break;
                    case 1: req[at] = "\r\n :?&=%/"[rand() % 9]; break;
                    case 2: memmove(req + at + 1, req + at, len - at); len++; break;     /* a byte doubled */
                    case 3: if (len > 4) { memmove(req + at, req + at + 1, len - at - 1); len--; } break;
                    default: len = at + 1; break;                                         /* cut short */
                }
            }
        }
        struct client *c = client_open(0, req, len);
        int waited = 0;
        while (!c->closed && waited < 400) { step(1); waited++; }
        if (!c->closed) {
            /* an incomplete request: let it time out rather than wait it out in real steps */
            g_now += NET_HTTP_REQUEST_TIMEOUT_MS;
            for (int k = 0; k < 3000 && !c->closed; k++) step(1);
        }
        if (!c->closed) { CHECK(c->closed); break; }
        if (c->in_len) {
            struct response r = parse_response(c);
            answered++;
            if (!r.well_formed || !r.connection_close || r.status < 200 || r.status > 599 ||
                (r.content_length >= 0 && r.body_len != (size_t)r.content_length && r.body_len != 0)) {
                malformed++;
            }
            statuses[r.status / 100]++;
        }
        if (!server_idle()) { CHECK(server_idle()); break; }
    }
    CHECK_EQ(malformed, 0);
    CHECK(answered > rounds * 9 / 10);
    CHECK(statuses[2] > 1000 && statuses[4] > 1000 && statuses[5] > 100);
    CHECK_EQ(g_wire_dropped, 0);
    printf("  %d damaged requests: %d answered (%d with 2xx, %d with 4xx, %d with 5xx), every response well formed\n",
           rounds, answered, statuses[2], statuses[4], statuses[5]);
}

int main(void) {
    (void)capture_tx;       /* test_util.h's capturing driver is not used here */
    for (size_t i = 0; i < sizeof(g_big); i++) g_big[i] = (uint8_t)(i * 7 + i / 251);
    test_requests();
    test_bad_requests();
    test_cross_site();
    test_password();
    test_local_only();
    test_timeouts();
    test_helpers();
    test_hostile();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
