/*
 * A small HTTP/1.1 server (RFC 9110, RFC 9112) on top of the TCP layer.
 *
 * One request per connection: the response says "Connection: close" and
 * the connection is closed after it. GET, HEAD and POST are understood. A
 * request, headers and body together, has to fit in NET_HTTP_REQ_MAX
 * bytes; responses may be any length and are sent as the client takes
 * them.
 *
 * Against clients that hold connections open, a request must be complete
 * within NET_HTTP_REQUEST_TIMEOUT_MS, the client must keep taking the
 * response, and the whole exchange is limited in time.
 *
 * Against web pages from elsewhere that use a visitor's browser to get at
 * the device (NET_HTTP_CHECK_ORIGIN):
 *  - A request whose Host header names neither our address nor our host
 *    name is refused. That stops "DNS rebinding", where a page makes its
 *    own site's name resolve to the device's address so that the browser
 *    lets it read the device's pages.
 *  - A POST whose Origin header names another site is refused. That stops
 *    a page from elsewhere submitting a form to the device (cross-site
 *    request forgery). Requests without the header, as tools like curl
 *    make them, are not affected.
 *  - Every response forbids being shown in a frame, so that the device's
 *    buttons cannot be put under a visitor's mouse by another page.
 * Against other devices on the network there is a password, if one is
 * set (http_set_password), and wrong guesses are slowed down. Clients that
 * are not on the device's own subnet are not served at all
 * (NET_HTTP_LOCAL_ONLY). Nothing is encrypted.
 *
 * Not implemented: keeping a connection for several requests, chunked
 * request bodies, compression, ranges, conditional requests, TLS.
 */
#include <string.h>
#include "net.h"
#if NET_WITH_TLS
#include "tls.h"
#endif

enum { HC_FREE = 0, HC_REQUEST, HC_RESPOND, HC_CLOSING };

/* ------------------------------------------------------------------ */
/* The connection underneath: TCP, or TLS over TCP                     */
/* ------------------------------------------------------------------ */

static uint16_t hc_send(struct net *n, struct http_conn *c, const void *data, uint16_t len) {
#if NET_WITH_TLS
    if (c->tls) {
        return tls_send(n, c->tls, data, len);
    }
#endif
    return tcp_send(n, c->sock, data, len);
}

static uint16_t hc_recv(struct net *n, struct http_conn *c, void *buf, uint16_t max) {
#if NET_WITH_TLS
    if (c->tls) {
        return tls_recv(n, c->tls, buf, max);
    }
#endif
    return tcp_recv(n, c->sock, buf, max);
}

static ip4_t hc_peer(const struct http_conn *c) {
#if NET_WITH_TLS
    if (c->tls) {
        return tls_peer(c->tls);
    }
#endif
    return c->sock ? c->sock->rip : IP4_ANY;
}

/* Drop the connection at once and free the slot */
static void hc_abort(struct net *n, struct http_conn *c) {
    struct tcp_sock *sock = c->sock;
    void *tls = c->tls;

    c->state = HC_FREE;
    c->sock = NULL;
    c->tls = NULL;
    c->body = NULL;
    c->body_left = 0;
#if NET_WITH_TLS
    if (tls) {
        tls_abort(n, tls);
    }
#else
    (void)tls;
#endif
    if (sock) {
        sock->user = NULL;
        tcp_abort(n, sock);
    }
}

/* ------------------------------------------------------------------ */
/* Text without printf                                                 */
/* ------------------------------------------------------------------ */

void http_text_begin(struct http_text *t, char *buf, uint16_t size) {
    t->buf = buf;
    t->size = size;
    t->len = 0;
    t->truncated = 0;
    if (size) {
        buf[0] = '\0';
    }
}

static void text_char(struct http_text *t, char c) {
    if ((uint32_t)t->len + 1u < t->size) {
        t->buf[t->len++] = c;
        t->buf[t->len] = '\0';
    } else {
        t->truncated = 1;
    }
}

void http_put(struct http_text *t, const char *s) {
    while (*s) {
        text_char(t, *s++);
    }
}

void http_put_uint(struct http_text *t, uint32_t value) {
    char digits[10];
    int count = 0;

    do {
        digits[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (count) {
        text_char(t, digits[--count]);
    }
}

void http_put_ip(struct http_text *t, ip4_t addr) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        http_put_uint(t, (addr >> shift) & 0xFFu);
        if (shift) {
            text_char(t, '.');
        }
    }
}

/* ------------------------------------------------------------------ */
/* Small string helpers (the firmware links no C library)              */
/* ------------------------------------------------------------------ */

static char lower(char c) {
    return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static int str_equal(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* 1 if the len characters at s are, without regard to case, the lower-case text */
static int is_word(const char *s, uint16_t len, const char *text) {
    for (uint16_t i = 0; i < len; i++) {
        if (text[i] == '\0' || lower(s[i]) != text[i]) {
            return 0;
        }
    }
    return text[len] == '\0';
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = lower(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

int http_path_is(const struct http_request *req, const char *path) {
    return str_equal(req->path, path);
}

/*
 * Find name=value in "a=1&b=2" text of the given length and decode the
 * value into out.
 */
static int param_find(const char *text, uint16_t len, const char *name, char *out, uint16_t size) {
    uint16_t i = 0;

    while (i < len) {
        /* one "name=value" piece, up to the next '&' */
        uint16_t start = i;
        while (i < len && text[i] != '&') {
            i++;
        }
        uint16_t end = i;
        if (i < len) {
            i++;
        }

        uint16_t k = start;
        const char *want = name;
        while (k < end && *want && text[k] == *want) {
            k++;
            want++;
        }
        if (*want != '\0' || (k < end && text[k] != '=')) {
            continue;                   /* another name */
        }
        if (k < end) {
            k++;                        /* past the '=' */
        }

        uint16_t o = 0;
        while (k < end) {
            char c = text[k++];
            if (c == '+') {
                c = ' ';
            } else if (c == '%') {
                if (k + 2 > end) {
                    return -1;          /* an escape cut short */
                }
                int hi = hex_value(text[k]), lo = hex_value(text[k + 1]);
                if (hi < 0 || lo < 0) {
                    return -1;
                }
                c = (char)(hi * 16 + lo);
                k = (uint16_t)(k + 2);
                if (c == '\0') {
                    return -1;          /* would cut the value short unnoticed */
                }
            }
            if ((uint32_t)o + 1u >= size) {
                return -1;              /* does not fit */
            }
            out[o++] = c;
        }
        if (size == 0) {
            return -1;
        }
        out[o] = '\0';
        return o;
    }
    return -1;
}

int http_query_param(const struct http_request *req, const char *name, char *out, uint16_t size) {
    uint16_t len = 0;
    while (req->query[len]) {
        len++;
    }
    return param_find(req->query, len, name, out, size);
}

int http_form_param(const struct http_request *req, const char *name, char *out, uint16_t size) {
    return param_find((const char *)req->body, req->body_len, name, out, size);
}

/* ------------------------------------------------------------------ */
/* Responses                                                           */
/* ------------------------------------------------------------------ */

static const char *reason(uint16_t status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 303: return "See Other";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 429: return "Too Many Requests";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 413: return "Content Too Large";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 503: return "Service Unavailable";
        case 505: return "HTTP Version Not Supported";
        default:  return "Status";
    }
}

static void conn_free(struct http_conn *c) {
    c->state = HC_FREE;
    c->sock = NULL;
    c->tls = NULL;
    c->body = NULL;
    c->body_left = 0;
}

/* A fresh slot for a new connection, or NULL if all are busy */
static struct http_conn *conn_new(struct net *n) {
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        struct http_conn *c = &n->http.conn[i];
        if (c->state == HC_FREE) {
            c->state = HC_REQUEST;
            c->sock = NULL;
            c->tls = NULL;
            c->head_only = c->replied = c->challenge = 0;
            c->can_keep = c->keep = c->reparse = 0;
            c->req_len = c->req_used = 0;
            c->head_len = c->head_sent = 0;
            c->body = NULL;
            c->body_left = 0;
            c->started_ms = c->progress_ms = n->now_ms;
            return c;
        }
    }
    return NULL;
}

/* The response is with the transport: close, or get ready for the next request */
static void http_done(struct net *n, struct http_conn *c) {
    if (c->keep) {
        /* what has arrived beyond this request is the start of the next */
        uint16_t rest = (uint16_t)(c->req_len - c->req_used);
        memmove(c->req, c->req + c->req_used, rest);
        c->req_len = rest;
        c->req_used = 0;
        c->state = HC_REQUEST;
        /* (c->replied stays set: whoever is answering this request, some
         * way up the call stack, must still see that it has been answered) */
        c->head_only = c->challenge = 0;
        c->can_keep = c->keep = 0;
        c->head_len = c->head_sent = 0;
        c->body = NULL;
        c->body_left = 0;
        c->started_ms = c->progress_ms = n->now_ms;
        c->reparse = rest != 0;         /* looked at from http_poll(), not from in here */
        n->http.kept++;
        return;
    }
    c->state = HC_CLOSING;
#if NET_WITH_TLS
    if (c->tls) {
        if (tls_can_send(c->tls)) {
            tls_close(n, c->tls);       /* says goodbye, then closes */
            conn_free(c);
        }
        return;                         /* else: when the last record has gone out */
    }
#endif
    tcp_close(n, c->sock);
}

/* Hand as much of the response to the transport as it will take */
static void http_pump(struct net *n, struct http_conn *c) {
    while (c->head_sent < c->head_len) {
        uint16_t took = hc_send(n, c, c->head + c->head_sent, (uint16_t)(c->head_len - c->head_sent));
        if (took == 0) {
            return;
        }
        c->head_sent = (uint16_t)(c->head_sent + took);
    }
    while (c->body_left) {
        uint16_t chunk = c->body_left > 0x4000u ? 0x4000u : (uint16_t)c->body_left;
        uint16_t took = hc_send(n, c, c->body, chunk);
        if (took == 0) {
            return;
        }
        c->body += took;
        c->body_left -= took;
    }
    http_done(n, c);
}

void http_reply(struct net *n, struct http_conn *c, uint16_t status, const char *type,
                const void *body, uint32_t len) {
    struct http_text t;

    if (!c || c->state != HC_REQUEST || c->replied) {
        return;                         /* answered already, or no request to answer */
    }
    if (!body) {
        len = 0;
    }

    http_text_begin(&t, c->head, sizeof(c->head));
    http_put(&t, "HTTP/1.1 ");
    http_put_uint(&t, status);
    http_put(&t, " ");
    http_put(&t, reason(status));
    http_put(&t, "\r\nContent-Type: ");
    http_put(&t, type ? type : "application/octet-stream");
    http_put(&t, "\r\nContent-Length: ");
    http_put_uint(&t, len);
    if (c->challenge) {
        http_put(&t, "\r\nWWW-Authenticate: Basic realm=\"" NET_HTTP_REALM "\", charset=\"UTF-8\"");
    }
    /* An HTTPS connection is kept for the next request if this one allows
     * it: setting up another costs seconds. Plain ones are not. */
    c->keep = (uint8_t)(c->tls != NULL && c->can_keep);
    http_put(&t, c->keep ? "\r\nConnection: keep-alive" : "\r\nConnection: close");
    http_put(&t, "\r\nCache-Control: no-store\r\n"
                 "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\n\r\n");
    if (t.truncated) {
        /* The content type was absurdly long: answer without one */
        http_text_begin(&t, c->head, sizeof(c->head));
        http_put(&t, "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\n"
                     "Connection: close\r\n\r\n");
        len = 0;
        c->keep = 0;
    }

    c->head_len = t.len;
    c->head_sent = 0;
    c->body = body;
    c->body_left = c->head_only ? 0 : len;
    c->replied = 1;
    c->state = HC_RESPOND;
    c->progress_ms = n->now_ms;
    http_pump(n, c);
}

char *http_scratch(struct http_conn *c) {
    return c->scratch;
}

/* An error found by the server itself: a short text saying what */
static void http_error(struct net *n, struct http_conn *c, uint16_t status) {
    struct http_text t;

    if (status == 403) {
        n->http.forbidden++;
    } else if (status == 401) {
        c->challenge = 1;               /* tell the browser to ask for the password */
    } else if (status != 429) {
        n->http.bad_requests++;
    }
    http_text_begin(&t, c->scratch, sizeof(c->scratch));
    http_put_uint(&t, status);
    http_put(&t, " ");
    http_put(&t, reason(status));
    http_put(&t, "\n");
    http_reply(n, c, status, "text/plain", c->scratch, t.len);
}

/* ------------------------------------------------------------------ */
/* Requests                                                            */
/* ------------------------------------------------------------------ */

/* Offset of the first "\r\n\r\n" in the request so far, or -1 */
static int head_end(const struct http_conn *c) {
    for (uint16_t i = 0; i + 3 < c->req_len; i++) {
        if (c->req[i] == '\r' && c->req[i + 1] == '\n' && c->req[i + 2] == '\r' && c->req[i + 3] == '\n') {
            return i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Password                                                            */
/* ------------------------------------------------------------------ */

#define AUTH_MAX        96      /* longest "user:password" taken */
#define AUTH_WAIT_MS    1000u   /* after the first wrong password; doubles */
#define AUTH_WAIT_MAX   6       /* ... up to 1000 << 6 = 64 s */
#define AUTH_FORGET_MS  120000u /* an address that has kept quiet this long starts afresh */

static int base64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Decode base64. Returns the number of bytes, or -1 if it is not valid
 * base64 or does not fit in out. */
static int base64_decode(const char *in, uint16_t len, uint8_t *out, uint16_t size) {
    uint32_t bits = 0;
    int count = 0, o = 0;

    while (len > 0 && in[len - 1] == '=') {
        len--;                          /* padding carries nothing */
    }
    for (uint16_t i = 0; i < len; i++) {
        int v = base64_value(in[i]);
        if (v < 0) {
            return -1;
        }
        bits = (bits << 6) | (uint32_t)v;
        if (++count == 4) {
            if (o + 3 > size) return -1;
            out[o++] = (uint8_t)(bits >> 16);
            out[o++] = (uint8_t)(bits >> 8);
            out[o++] = (uint8_t)bits;
            bits = 0;
            count = 0;
        }
    }
    if (count == 1) {
        return -1;                      /* six bits do not make a byte */
    }
    if (count == 2) {
        if (o + 1 > size) return -1;
        out[o++] = (uint8_t)(bits >> 4);
    } else if (count == 3) {
        if (o + 2 > size) return -1;
        out[o++] = (uint8_t)(bits >> 10);
        out[o++] = (uint8_t)(bits >> 2);
    }
    return o;
}

/* 1 if the value of an Authorization header gives our user and password.
 * The comparison takes the same time whatever is wrong and wherever. */
static int credentials_match(const struct net *n, const char *value, uint16_t len) {
    uint8_t given[AUTH_MAX];
    uint16_t i = 0;

    if (len < 6 || !is_word(value, 5, "basic") || value[5] != ' ') {
        return 0;
    }
    i = 6;
    while (i < len && value[i] == ' ') {
        i++;
    }
    int glen = base64_decode(value + i, (uint16_t)(len - i), given, sizeof(given));
    if (glen < 0) {
        return 0;
    }

    const char *user = n->http.user, *pass = n->http.password;
    uint16_t ulen = 0, plen = 0;
    while (user[ulen]) ulen++;
    while (pass[plen]) plen++;

    uint32_t want_len = (uint32_t)ulen + 1u + plen;
    uint8_t diff = (uint8_t)((uint32_t)glen != want_len);
    for (uint32_t k = 0; k < (uint32_t)glen; k++) {
        uint8_t want = 0;
        if (k < ulen) {
            want = (uint8_t)user[k];
        } else if (k == ulen) {
            want = ':';
        } else if (k < want_len) {
            want = (uint8_t)pass[k - ulen - 1u];
        }
        diff |= (uint8_t)(given[k] ^ want);
    }
    return diff == 0;
}

static struct http_auth_track *track_find(struct net *n, ip4_t ip) {
    for (int i = 0; i < NET_HTTP_AUTH_TRACK; i++) {
        struct http_auth_track *t = &n->http.track[i];
        if (t->ip == ip && ip != IP4_ANY) {
            return t;
        }
    }
    return NULL;
}

/* Note a wrong password from ip, and make it wait longer each time */
static void track_failure(struct net *n, ip4_t ip) {
    struct http_auth_track *t = track_find(n, ip);

    if (!t) {
        /* A free place, else that of the address whose wait ends first */
        t = &n->http.track[0];
        for (int i = 0; i < NET_HTTP_AUTH_TRACK; i++) {
            struct http_auth_track *c = &n->http.track[i];
            if (c->ip == IP4_ANY) {
                t = c;
                break;
            }
            if ((int32_t)(c->until_ms - t->until_ms) < 0) {
                t = c;
            }
        }
        if (t->ip != IP4_ANY) {
            /* The table is full of addresses guessing: somebody is using
             * many. Whoever is not in the table waits a little as well,
             * so that changing address does not buy more guesses. */
            n->http.others_until_ms = n->now_ms + AUTH_WAIT_MS;
            n->http.others_wait = 1;
        }
        t->ip = ip;
        t->fails = 0;
    }
    if (t->fails <= AUTH_WAIT_MAX) {
        t->fails++;
    }
    t->until_ms = n->now_ms + (AUTH_WAIT_MS << (t->fails - 1));
}

/*
 * Decide about a request when a password is set. value is the content of
 * its Authorization header (len 0 if it has none). Returns 0 if it may
 * pass, else the status to answer with.
 */
static int http_authorise(struct net *n, ip4_t ip, const char *value, uint16_t len) {
    struct http_auth_track *t = track_find(n, ip);

    if (len == 0) {
        n->http.unauthorized++;
        return 401;                     /* no attempt made: ask, at no cost */
    }
    /* An address that guessed wrong has to wait; its attempts are not
     * even looked at meanwhile, right or wrong */
    if (t && (int32_t)(n->now_ms - t->until_ms) < 0) {
        n->http.held_off++;
        return 429;
    }
    if (!t && n->http.others_wait) {
        if ((int32_t)(n->now_ms - n->http.others_until_ms) < 0) {
            n->http.held_off++;
            return 429;
        }
        n->http.others_wait = 0;
    }

    if (credentials_match(n, value, len)) {
        if (t) {
            t->ip = IP4_ANY;            /* forgiven */
        }
        return 0;
    }
    n->http.wrong_password++;
    track_failure(n, ip);
    return 401;
}

#if NET_HTTP_CHECK_ORIGIN
/* 1 if the len characters at s are, without regard to case, exactly text */
static int same_text(const char *s, uint16_t len, const char *text) {
    for (uint16_t i = 0; i < len; i++) {
        if (text[i] == '\0' || lower(s[i]) != lower(text[i])) {
            return 0;
        }
    }
    return text[len] == '\0';
}

/*
 * 1 if the value of a Host header names this device: its address as
 * a.b.c.d, or its host name, with or without a port after it.
 */
static int host_is_ours(const struct net *n, const char *host, uint16_t len) {
    char ours[16];
    struct http_text t;

    /* take off ":port", if it is one */
    for (uint16_t i = len; i > 0; i--) {
        char ch = host[i - 1];
        if (ch == ':') {
            if (i == len) {
                return 0;               /* a colon with nothing after it */
            }
            len = (uint16_t)(i - 1);
            break;
        }
        if (ch < '0' || ch > '9') {
            break;
        }
    }
    if (len == 0) {
        return 0;
    }
    http_text_begin(&t, ours, sizeof(ours));
    http_put_ip(&t, n->ip);
    if (n->ip != IP4_ANY && same_text(host, len, ours)) {
        return 1;
    }
#ifdef NET_DHCP_HOSTNAME
    if (same_text(host, len, NET_DHCP_HOSTNAME)) {
        return 1;
    }
#endif
    return 0;
}
#endif /* NET_HTTP_CHECK_ORIGIN */

/*
 * Look at the request received so far. Returns 0 if more has to arrive,
 * 1 if it is complete and *req is filled in, or the HTTP status of the
 * error it contains.
 */
/* 1 if the len characters at s contain, without regard to case, the lower-case word */
static int has_word(const char *s, uint16_t len, const char *word) {
    uint16_t wl = 0;
    while (word[wl]) {
        wl++;
    }
    for (uint16_t i = 0; i + wl <= len; i++) {
        if (is_word(s + i, wl, word)) {
            return 1;
        }
    }
    return 0;
}

static int http_parse(struct net *n, struct http_conn *c, struct http_request *req) {
    int end = head_end(c);
    char *r = c->req;

    c->can_keep = 0;
    if (end < 0) {
        /* No end of the headers yet. If the buffer is full there never will be. */
        return c->req_len >= NET_HTTP_REQ_MAX - 1 ? 431 : 0;
    }

    /* ---- Request line: METHOD SP target SP HTTP/1.x ---- */
    uint16_t line_end = 0;
    while (r[line_end] != '\r') {
        line_end++;                     /* ends at the latest at the final CR LF CR LF */
    }
    if (r[line_end + 1] != '\n') {
        return 400;                     /* a bare CR */
    }
    uint16_t sp1 = 0;
    while (sp1 < line_end && r[sp1] != ' ') {
        sp1++;
    }
    uint16_t sp2 = (uint16_t)(sp1 + 1);
    while (sp2 < line_end && r[sp2] != ' ') {
        sp2++;
    }
    if (sp1 == 0 || sp1 >= line_end || sp2 >= line_end || sp2 == sp1 + 1) {
        return 400;
    }

    const char *version = r + sp2 + 1;
    uint16_t version_len = (uint16_t)(line_end - sp2 - 1);
    if (version_len != 8 || memcmp(version, "HTTP/", 5) != 0) {
        return 400;
    }
    if (memcmp(version + 5, "1.1", 3) != 0 && memcmp(version + 5, "1.0", 3) != 0) {
        return 505;
    }

    c->head_only = 0;
    if (sp1 == 3 && memcmp(r, "GET", 3) == 0) {
        req->method = HTTP_GET;
    } else if (sp1 == 4 && memcmp(r, "HEAD", 4) == 0) {
        req->method = HTTP_GET;
        c->head_only = 1;
    } else if (sp1 == 4 && memcmp(r, "POST", 4) == 0) {
        req->method = HTTP_POST;
    } else {
        return 501;
    }

    /* The target: a path, of visible characters only */
    if (r[sp1 + 1] != '/') {
        return 400;
    }
    for (uint16_t i = (uint16_t)(sp1 + 1); i < sp2; i++) {
        if (r[i] <= 0x20 || r[i] >= 0x7F) {
            return 400;
        }
    }

    /* ---- Headers: the length of the body, and who is asking ---- */
    uint32_t content_length = 0;
    int have_length = 0;
    uint16_t host_at = 0, host_len = 0, origin_at = 0, origin_len = 0;
    uint16_t auth_at = 0, auth_len = 0;
    int have_host = 0, have_origin = 0, have_auth = 0;
    int wants_close = memcmp(version + 5, "1.1", 3) != 0;   /* HTTP/1.0 closes unless told otherwise */
    uint16_t pos = (uint16_t)(line_end + 2);
    while (pos < (uint16_t)end + 2u) {
        uint16_t eol = pos;
        while (r[eol] != '\r') {
            eol++;                      /* as above */
        }
        if (r[eol + 1] != '\n') {
            return 400;
        }
        uint16_t colon = pos;
        while (colon < eol && r[colon] != ':') {
            colon++;
        }
        if (colon == pos || colon == eol) {
            return 400;                 /* no name, or no colon */
        }
        uint16_t v = (uint16_t)(colon + 1);
        while (v < eol && (r[v] == ' ' || r[v] == '\t')) {
            v++;
        }
        uint16_t vend = eol;
        while (vend > v && (r[vend - 1] == ' ' || r[vend - 1] == '\t')) {
            vend--;
        }

        if (is_word(r + pos, (uint16_t)(colon - pos), "content-length")) {
            uint32_t value = 0;
            if (v == vend) {
                return 400;
            }
            for (uint16_t i = v; i < vend; i++) {
                if (r[i] < '0' || r[i] > '9' || value > 100000u) {
                    return 400;
                }
                value = value * 10u + (uint32_t)(r[i] - '0');
            }
            if (have_length && value != content_length) {
                return 400;             /* two lengths that disagree */
            }
            content_length = value;
            have_length = 1;
        } else if (is_word(r + pos, (uint16_t)(colon - pos), "transfer-encoding")) {
            return 501;                 /* chunked bodies are not taken */
        } else if (is_word(r + pos, (uint16_t)(colon - pos), "host")) {
            if (have_host) {
                return 400;             /* two of them: which would a browser have meant? */
            }
            have_host = 1;
            host_at = v;
            host_len = (uint16_t)(vend - v);
        } else if (is_word(r + pos, (uint16_t)(colon - pos), "origin")) {
            if (have_origin) {
                return 400;
            }
            have_origin = 1;
            origin_at = v;
            origin_len = (uint16_t)(vend - v);
        } else if (is_word(r + pos, (uint16_t)(colon - pos), "authorization")) {
            if (have_auth) {
                return 400;
            }
            have_auth = 1;
            auth_at = v;
            auth_len = (uint16_t)(vend - v);
        } else if (is_word(r + pos, (uint16_t)(colon - pos), "connection")) {
            if (has_word(r + v, (uint16_t)(vend - v), "close")) {
                wants_close = 1;
            }
        }
        pos = (uint16_t)(eol + 2);
    }

    /* From here on it is known where this request ends, if it has no body:
     * an answer given before the body is looked at (403, 401, 429) can
     * then be followed by another request on the same connection */
    c->can_keep = (uint8_t)(!wants_close && content_length == 0);
    c->req_used = (uint16_t)(end + 4);

#if NET_HTTP_CHECK_ORIGIN
    /* A browser always says which host it thinks it is talking to. If
     * that is not us, a page elsewhere is using it to reach us. */
    if (have_host && !host_is_ours(n, r + host_at, host_len)) {
        return 403;
    }
    /* A browser says which site's page makes a POST. It must be ours:
     * "http://" and then the very host it gave above. */
    if (have_origin && req->method == HTTP_POST) {
        const char *scheme = c->tls ? "https://" : "http://";
        uint16_t sl = c->tls ? 8 : 7;
        int same = have_host && origin_len == host_len + sl && same_text(r + origin_at, sl, scheme);
        for (uint16_t i = 0; same && i < host_len; i++) {
            same = lower(r[origin_at + sl + i]) == lower(r[host_at + i]);
        }
        if (!same) {
            return 403;
        }
    }
#else
    (void)n;
    (void)host_at; (void)host_len; (void)origin_at; (void)origin_len;
#endif

    /* ---- Password, if one is set ---- */
    if (n->http.password) {
        int status = http_authorise(n, hc_peer(c), r + auth_at, auth_len);
        if (status != 0) {
            return status;
        }
    }

    /* ---- Body ---- */
    uint32_t body_at = (uint32_t)end + 4u;
    if (body_at + content_length > NET_HTTP_REQ_MAX - 1u) {
        c->can_keep = 0;
        return 413;
    }
    if (c->req_len < body_at + content_length) {
        return 0;                       /* still arriving */
    }
    c->can_keep = (uint8_t)!wants_close;
    c->req_used = (uint16_t)(body_at + content_length);

    /* Split the target at '?' and end both parts with a zero */
    r[sp2] = '\0';
    req->path = r + sp1 + 1;
    req->query = r + sp2;               /* "" */
    for (uint16_t i = (uint16_t)(sp1 + 1); i < sp2; i++) {
        if (r[i] == '?') {
            r[i] = '\0';
            req->query = r + i + 1;
            break;
        }
    }
    req->body = (const uint8_t *)r + body_at;
    req->body_len = (uint16_t)content_length;
    return 1;
}

/* Look at what has arrived of the request, and answer it if it is complete */
static void http_request(struct net *n, struct http_conn *c) {
    struct http_request req;

    c->reparse = 0;
    c->replied = 0;                     /* this request has not been answered yet */
    int result = http_parse(n, c, &req);
    if (result == 0) {
        return;
    }
    if (result != 1) {
        http_error(n, c, (uint16_t)result);
        return;
    }

    n->http.requests++;
    if (n->http.handler) {
        n->http.handler(n, c, &req);
    }
    if (!c->replied) {
        http_error(n, c, 404);
    }
}

/* More of the request has arrived */
static void http_request_data(struct net *n, struct http_conn *c) {
    uint16_t room = (uint16_t)(NET_HTTP_REQ_MAX - 1 - c->req_len);
    uint16_t got = hc_recv(n, c, c->req + c->req_len, room);

    if (c->req_len == 0 && got) {
        c->started_ms = n->now_ms;      /* a request has begun: its time limit runs from here */
    }
    c->req_len = (uint16_t)(c->req_len + got);
    http_request(n, c);
}

static void http_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    struct http_conn *c = s->user;

    if (ev == TCP_EV_CONNECTED) {
#if NET_HTTP_LOCAL_ONLY
        /* Not from our own subnet: not served */
        if (((s->rip ^ n->ip) & n->netmask) != 0) {
            n->http.not_local++;
            s->user = NULL;
            tcp_abort(n, s);
            return;
        }
#endif
        c = conn_new(n);
        if (!c) {
            n->http.refused++;
            s->user = NULL;
            tcp_abort(n, s);            /* busy: the client may try again */
            return;
        }
        c->sock = s;
        s->user = c;
        return;
    }

    if (!c || c->sock != s || c->state == HC_FREE) {
        return;
    }

    switch (ev) {
        case TCP_EV_DATA:
            if (c->state == HC_REQUEST) {
                http_request_data(n, c);
            }
            break;                      /* anything after the request is not read */

        case TCP_EV_SENT:
            c->progress_ms = n->now_ms;
            if (c->state == HC_RESPOND) {
                http_pump(n, c);
            }
            break;

        case TCP_EV_PEER_CLOSED:
            /* The client stopped sending. If its request is not complete
             * it never will be; otherwise it still gets its response. */
            if (c->state == HC_REQUEST) {
                c->state = HC_CLOSING;
                tcp_close(n, s);
            }
            break;

        case TCP_EV_CLOSED:
            conn_free(c);
            break;

        default:
            break;
    }
}

#if NET_WITH_TLS
/* The same for a connection that came in over TLS */
static void http_tls_event(struct net *n, struct tls_conn *t, enum tls_event ev) {
    struct http_conn *c = t->user;

    if (ev == TLS_EV_OPEN) {
        c = conn_new(n);
        if (!c) {
            n->http.refused++;
            tls_abort(n, t);
            return;
        }
        c->tls = t;
        t->user = c;
        return;
    }
    if (!c || c->tls != t || c->state == HC_FREE) {
        return;
    }
    switch (ev) {
        case TLS_EV_DATA:
            if (c->state == HC_REQUEST) {
                http_request_data(n, c);
            }
            break;

        case TLS_EV_SENT:
            c->progress_ms = n->now_ms;
            if (c->state == HC_RESPOND) {
                http_pump(n, c);
            } else if (c->state == HC_CLOSING) {
                tls_close(n, t);
                conn_free(c);
            }
            break;

        case TLS_EV_CLOSED:
            conn_free(c);
            break;

        default:
            break;
    }
}

int https_start(struct net *n, struct tls_server *s, uint16_t port, const struct tls_identity *id,
                http_handler_fn handler) {
    if (n->http.tls_running || tls_listen(n, s, port, id, http_tls_event) != 0) {
        return -1;
    }
    n->http.tls_running = 1;
    n->http.handler = handler;
    return 0;
}
#endif /* NET_WITH_TLS */

void http_poll(struct net *n) {
    if (n->http.port == 0 && !n->http.tls_running) {
        return;
    }
    /* An address that has not guessed for a good while starts afresh */
    for (int i = 0; i < NET_HTTP_AUTH_TRACK; i++) {
        struct http_auth_track *t = &n->http.track[i];
        if (t->ip != IP4_ANY && (int32_t)(n->now_ms - t->until_ms) >= (int32_t)AUTH_FORGET_MS) {
            t->ip = IP4_ANY;
        }
    }
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        struct http_conn *c = &n->http.conn[i];
        if (c->state == HC_FREE) {
            continue;
        }
        uint32_t age = n->now_ms - c->started_ms;

        if (c->state == HC_REQUEST && c->reparse) {
            /* the start of a further request came in with the last one */
            http_request(n, c);
#if NET_WITH_TLS
        } else if (c->state == HC_REQUEST && c->tls && tls_rx_available(c->tls)) {
            /* ... or is still waiting in the TLS layer */
            http_request_data(n, c);
#endif
        } else if (c->state == HC_REQUEST && c->tls && c->req_len == 0) {
            /* an HTTPS connection waiting for its next request: closed
             * quietly when none has come for a while */
            if (age >= NET_HTTP_KEEPALIVE_MS) {
                c->keep = 0;
                http_done(n, c);
            }
        } else if (c->state == HC_REQUEST && age >= NET_HTTP_REQUEST_TIMEOUT_MS) {
            /* The request did not come in time: say so and close */
            n->http.timeouts++;
            c->replied = 0;
            c->can_keep = 0;
            http_error(n, c, 408);
        } else if (age >= NET_HTTP_TOTAL_TIMEOUT_MS ||
                   (c->state != HC_REQUEST &&
                    n->now_ms - c->progress_ms >= NET_HTTP_SEND_TIMEOUT_MS)) {
            /* The client does not take the response: drop the connection */
            n->http.timeouts++;
            hc_abort(n, c);
        }
    }
}

int http_start(struct net *n, uint16_t port, http_handler_fn handler) {
    if (n->http.port != 0 || port == 0 || tcp_listen(n, port, http_event, NULL) != 0) {
        return -1;
    }
    n->http.port = port;
    n->http.handler = handler;
    return 0;
}

void http_set_password(struct net *n, const char *user, const char *password) {
    n->http.user = (password && user) ? user : "";
    n->http.password = password;
    for (int i = 0; i < NET_HTTP_AUTH_TRACK; i++) {
        n->http.track[i].ip = IP4_ANY;
    }
    n->http.others_wait = 0;
}

void http_stop(struct net *n) {
    if (n->http.port == 0) {
        return;
    }
    tcp_unlisten(n, n->http.port);
    for (int i = 0; i < NET_HTTP_CONNS; i++) {
        struct http_conn *c = &n->http.conn[i];
        if (c->state != HC_FREE && c->sock) {
            hc_abort(n, c);             /* (HTTPS connections are not affected) */
        }
    }
    n->http.port = 0;
    if (!n->http.tls_running) {
        n->http.handler = NULL;
    }
}
