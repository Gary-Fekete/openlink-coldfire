/*
 * TCP/IP stack demonstration for the M52233DEMO board.
 *
 * Services: answers ping; UDP echo on port 7; TCP echo on port 7; a web
 * server on port 80 with a status page ("/"), the same figures as JSON
 * ("/api/status") and a switch for LED 3 (POST "/api/led", on=0 or 1).
 * The web server asks for a user name and password if the firmware was
 * built with one (make firmware WEB_PASSWORD=..., see the Makefile); without
 * one, anyone who can reach the board can read the status and switch the
 * LED. It serves only clients on the board's own subnet.
 *
 * Address: asked of a DHCP server when the Ethernet link comes up. If
 * none has answered after DHCP_FALLBACK_MS, the fixed address below is
 * used, and replaced if a server answers later.
 *
 * Name look-up: as a demonstration, each time a DHCP lease is obtained the
 * name DEMO_LOOKUP_NAME is looked up at the name server the DHCP server
 * gave. The result is in g_main, for a debugger.
 *
 * LEDs: 0 blinks once a second while the main loop runs, 1 shows the
 * Ethernet link, 2 toggles on every frame received or transmitted, 3 is
 * switched from the web page.
 */
#include <stdint.h>
#include "board.h"
#include "fec.h"
#include "net.h"

static const mac_t MAC = {{0x02, 0xCF, 0x52, 0x23, 0x30, 0x01}};

/* The address used when no DHCP server answers */
#define IP_ADDR     IP4(192, 168, 50, 2)
#define IP_NETMASK  IP4(255, 255, 255, 0)
#define IP_GATEWAY  IP4(192, 168, 50, 1)
#define DHCP_FALLBACK_MS    10000u

/* Looked up after each DHCP lease; remove the definition to leave it out */
#define DEMO_LOOKUP_NAME    "coldfire-test.lan"

struct net g_net;

/* Filled in by the fault handler in startup.S */
volatile uint32_t g_fault_frame;
volatile uint32_t g_fault_pc;

/* Main-loop state, for inspection with a debugger */
volatile struct {
    uint32_t uptime_ms;
    uint32_t loops;
    uint32_t fallback_at_ms;    /* when to give up waiting for a DHCP server */
    uint8_t fallback_armed;
    uint8_t fallback_in_use;    /* running on the fixed address */
    uint8_t dhcp_leases;        /* addresses obtained from a server so far */
    uint8_t lookup_state;       /* the demo name look-up: see LOOKUP_ below */
    uint32_t lookup_addr;       /* its result */
    uint32_t lookup_ms;         /* how long the answer took */
} g_main;

enum { LOOKUP_NONE, LOOKUP_RUNNING, LOOKUP_ANSWERED, LOOKUP_NO_ADDRESS, LOOKUP_NOT_STARTED };

/* ------------------------------------------------------------------ */
/* Web pages                                                           */
/* ------------------------------------------------------------------ */

#define USER_LED    3
static uint8_t g_user_led;

/* The status page. It asks for /api/status every two seconds and shows
 * what comes back; it loads nothing from anywhere else. */
static const char PAGE_ROOT[] =
    "<!doctype html>\n"
    "<html><head><meta charset=\"utf-8\">\n"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
    "<title>M52233DEMO</title>\n"
    "<style>body{font:16px sans-serif;margin:2em;max-width:36em}"
    "td{padding:.2em 1.5em .2em 0}button{font:inherit;padding:.4em 1em;margin-right:.5em}</style>\n"
    "</head><body>\n"
    "<h1>M52233DEMO</h1>\n"
    "<p>ColdFire MCF52233, running a TCP/IP stack written from scratch.</p>\n"
    "<table id=\"t\"></table>\n"
    "<p>LED 3: <button onclick=\"led(1)\">On</button><button onclick=\"led(0)\">Off</button></p>\n"
    "<script>\n"
    "function show(d){var t=document.getElementById('t');t.textContent='';"
    "for(var k in d){var r=t.insertRow();r.insertCell().textContent=k;r.insertCell().textContent=d[k]}}\n"
    "function get(){fetch('/api/status').then(function(r){return r.json()}).then(show).catch(function(){})}\n"
    "function led(on){fetch('/api/led',{method:'POST',"
    "headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'on='+on}).then(get)}\n"
    "get();setInterval(get,2000);\n"
    "</script>\n"
    "</body></html>\n";

static void put_field(struct http_text *t, const char *name, uint32_t value, int last) {
    http_put(t, "\"");
    http_put(t, name);
    http_put(t, "\": ");
    http_put_uint(t, value);
    http_put(t, last ? "\n}\n" : ",\n");
}

/* The figures of the status page, as JSON */
static void reply_status(struct net *n, struct http_conn *c) {
    struct http_text t;

    http_text_begin(&t, http_scratch(c), NET_HTTP_SCRATCH);
    http_put(&t, "{\n\"address\": \"");
    http_put_ip(&t, n->ip);
    http_put(&t, "\",\n\"address_from\": \"");
    http_put(&t, dhcp_bound(n) ? "DHCP" : "fixed (no DHCP server answered)");
    http_put(&t, "\",\n\"link\": \"");
    http_put(&t, g_fec.speed100 ? "100 Mbit/s " : "10 Mbit/s ");
    http_put(&t, g_fec.full_duplex ? "full duplex" : "half duplex");
    http_put(&t, "\",\n");
    put_field(&t, "uptime_s", n->now_ms / 1000u, 0);
    put_field(&t, "frames_received", g_fec.rx_frames, 0);
    put_field(&t, "frames_sent", g_fec.tx_frames, 0);
    put_field(&t, "pings_answered", n->stats.icmp_echo_rx, 0);
    put_field(&t, "http_requests", n->http.requests, 0);
    put_field(&t, "led3", g_user_led, 1);
    http_reply(n, c, t.truncated ? 500 : 200, "application/json", t.buf, t.len);
}

static void web_handler(struct net *n, struct http_conn *c, const struct http_request *req) {
    char value[4];

    if (http_path_is(req, "/")) {
        if (req->method == HTTP_GET) {
            http_reply(n, c, 200, "text/html; charset=utf-8", PAGE_ROOT, sizeof(PAGE_ROOT) - 1);
        } else {
            http_reply(n, c, 405, "text/plain", "GET only\n", 9);
        }
    } else if (http_path_is(req, "/api/status")) {
        if (req->method == HTTP_GET) {
            reply_status(n, c);
        } else {
            http_reply(n, c, 405, "text/plain", "GET only\n", 9);
        }
    } else if (http_path_is(req, "/api/led")) {
        /* Changing something is done with POST, never with GET */
        if (req->method != HTTP_POST) {
            http_reply(n, c, 405, "text/plain", "POST only\n", 10);
        } else if (http_form_param(req, "on", value, sizeof(value)) == 1 &&
                   (value[0] == '0' || value[0] == '1')) {
            g_user_led = (uint8_t)(value[0] == '1');
            board_led(USER_LED, g_user_led);
            reply_status(n, c);
        } else {
            http_reply(n, c, 400, "text/plain", "on=0 or on=1\n", 13);
        }
    }
    /* anything else: the server answers 404 */
}

static void fallback_arm(uint32_t now) {
    g_main.fallback_at_ms = now + DHCP_FALLBACK_MS;
    g_main.fallback_armed = 1;
}

#ifdef DEMO_LOOKUP_NAME
static void on_lookup(struct net *n, const char *name, ip4_t addr, void *user) {
    (void)name;
    (void)user;
    g_main.lookup_addr = addr;
    g_main.lookup_ms = n->now_ms - g_main.lookup_ms;
    g_main.lookup_state = addr != IP4_ANY ? LOOKUP_ANSWERED : LOOKUP_NO_ADDRESS;
}
#endif

static void on_dhcp(struct net *n, int bound) {
    if (bound) {
        g_main.fallback_armed = 0;
        g_main.fallback_in_use = 0;
        g_main.dhcp_leases++;
#ifdef DEMO_LOOKUP_NAME
        if (g_main.lookup_state != LOOKUP_RUNNING) {
            g_main.lookup_addr = 0;
            g_main.lookup_ms = n->now_ms;
            g_main.lookup_state = LOOKUP_RUNNING;
            if (dns_resolve(n, DEMO_LOOKUP_NAME, on_lookup, 0) != 0) {
                g_main.lookup_state = LOOKUP_NOT_STARTED;   /* no name server was given */
            }
        }
#endif
    } else {
        fallback_arm(n->now_ms);    /* the lease is gone: wait again, then fall back */
    }
}

static void udp_echo(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                     const uint8_t *data, uint16_t len) {
    /* Never echo to a well-known port: a forged datagram "from" another
     * host's echo or chargen port would start an endless exchange */
    if (sport < 1024) {
        return;
    }
    udp_send(n, s, src, sport, data, len);
}

/* TCP echo: send back whatever arrives, as fast as the send buffer takes it */
static void tcp_echo_pump(struct net *n, struct tcp_sock *s) {
    static uint8_t buf[256];

    for (;;) {
        uint16_t space = tcp_tx_space(s);
        uint16_t want = tcp_rx_available(s);
        if (space == 0 || want == 0) {
            break;
        }
        if (want > space) want = space;
        if (want > sizeof(buf)) want = sizeof(buf);
        uint16_t got = tcp_recv(n, s, buf, want);
        tcp_send(n, s, buf, got);
    }
}

static void tcp_echo(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    switch (ev) {
        case TCP_EV_CONNECTED:
            s->user = 0;                /* the peer has not closed yet */
            break;
        case TCP_EV_DATA:
        case TCP_EV_SENT:
            tcp_echo_pump(n, s);
            if (s->user && tcp_rx_available(s) == 0) {
                tcp_close(n, s);
            }
            break;
        case TCP_EV_PEER_CLOSED:
            s->user = s;                /* close once everything has gone back */
            tcp_echo_pump(n, s);
            if (tcp_rx_available(s) == 0) {
                tcp_close(n, s);
            }
            break;
        case TCP_EV_CLOSED:
            break;
    }
}

int main(void) {
    board_init();

    net_init(&g_net, &MAC, fec_send, 0);
    udp_bind(&g_net, 7, udp_echo, 0);
    tcp_listen(&g_net, 7, tcp_echo, 0);
    http_start(&g_net, 80, web_handler);
#ifdef WEB_PASSWORD
    http_set_password(&g_net, WEB_USER, WEB_PASSWORD);
#endif

    fec_init(&MAC);

    uint32_t blink_ms = 0;
    uint32_t seen_rx = 0, seen_tx = 0;
    uint8_t link_was = 0;

    for (;;) {
        uint32_t now = board_millis();

        fec_poll(&g_net, now);
        net_poll(&g_net, now);

        /* The link came up: ask for an address (again; this may be another network) */
        if (g_fec.link && !link_was) {
            if (dhcp_start(&g_net, on_dhcp) == 0 && !dhcp_bound(&g_net) && !g_main.fallback_in_use) {
                fallback_arm(now);
            }
        }
        link_was = g_fec.link;

        /* Nobody answered in time: use the fixed address, keep asking */
        if (g_main.fallback_armed && (int32_t)(now - g_main.fallback_at_ms) >= 0) {
            g_main.fallback_armed = 0;
            if (!dhcp_bound(&g_net)) {
                net_set_ip4(&g_net, IP_ADDR, IP_NETMASK, IP_GATEWAY);
                net_announce(&g_net);
                g_main.fallback_in_use = 1;
            }
        }

        if (now - blink_ms >= 500) {
            blink_ms = now;
            board_led_toggle(0);
        }
        board_led(1, g_fec.link);
        if (g_fec.rx_frames != seen_rx || g_fec.tx_frames != seen_tx) {
            seen_rx = g_fec.rx_frames;
            seen_tx = g_fec.tx_frames;
            board_led_toggle(2);
        }

        g_main.uptime_ms = now;
        g_main.loops++;
    }
}
