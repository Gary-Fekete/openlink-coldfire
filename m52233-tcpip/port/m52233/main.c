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
 * Built with TLS=1 (see the Makefile) the web server speaks HTTPS on port
 * 443 instead of HTTP on port 80, with the stack's own TLS 1.3 (see the
 * warning in stack/crypto.h) and the key and certificate made by
 * tools/make_tls_identity.sh. One connection at a time, and setting one up
 * takes a few seconds of calculating, during which the board goes on
 * answering everything else.
 *
 * Address: asked of a DHCP server when the Ethernet link comes up. If
 * none has answered after DHCP_FALLBACK_MS, the fixed address below is
 * used, and replaced if a server answers later.
 *
 * The firmware sends nothing of its own accord beyond what an address
 * needs (DHCP, ARP): it looks no names up and opens no connections.
 *
 * Unless it is built with an MQTT broker (make firmware MQTT_BROKER=...,
 * see the Makefile). Then it connects to that broker and nowhere else,
 * publishes the status as JSON on MQTT_ID/status every ten seconds and at
 * once when the LED changes, keeps MQTT_ID/online at "1" (the broker sets
 * it to "0" if the board vanishes), and switches LED 3 on a "1" or "0"
 * received on MQTT_ID/led. Nothing is encrypted.
 *
 * LEDs: 0 blinks once a second while the main loop runs, 1 shows the
 * Ethernet link, 2 toggles on every frame received or transmitted, 3 is
 * switched from the web page.
 */
#include <stdint.h>
#include <string.h>
#include "board.h"
#include "adc_noise.h"
#include "crypto.h"
#include "fec.h"
#include "net.h"
#if NET_WITH_TLS
#include "tls.h"
#include "tls_identity.h"       /* made by tools/make_tls_identity.sh; not in git */

static struct tls_server g_tls;
#endif

static const mac_t MAC = {{0x02, 0xCF, 0x52, 0x23, 0x30, 0x01}};

/* The address used when no DHCP server answers */
#define IP_ADDR     IP4(192, 168, 50, 2)
#define IP_NETMASK  IP4(255, 255, 255, 0)
#define IP_GATEWAY  IP4(192, 168, 50, 1)
#define DHCP_FALLBACK_MS    10000u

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
    uint32_t stack_used;        /* the deepest the stack has been, in bytes */
    uint32_t stack_room;        /* what there is for it */
    uint32_t noise_changes;     /* of 4088 converter readings at start, how many differed from the one before */
    uint32_t noise_timeouts;    /* scans the converter did not finish */
    uint8_t noise_ok;           /* 1 if the converter gave noise at start */
} g_main;

/* How deep the stack gets is measured, not guessed: the unused part is
 * filled with a pattern at start-up, and what is still there later was
 * never used. */
extern uint8_t _bss_end[], _stack_top[];
#define STACK_PAINT 0xA5C35A3Cu

static void stack_paint(void) {
    volatile uint32_t mark;
    uint32_t *p = (uint32_t *)(((uintptr_t)_bss_end + 3) & ~(uintptr_t)3);
    uint32_t *end = (uint32_t *)((uintptr_t)&mark - 64);

    g_main.stack_room = (uint32_t)((uintptr_t)_stack_top - (uintptr_t)p);
    while (p < end) {
        *p++ = STACK_PAINT;
    }
}

static uint32_t stack_used(void) {
    uint32_t *p = (uint32_t *)(((uintptr_t)_bss_end + 3) & ~(uintptr_t)3);

    while (*p == STACK_PAINT) {
        p++;
    }
    g_main.stack_used = (uint32_t)((uintptr_t)_stack_top - (uintptr_t)p);
    return g_main.stack_used;
}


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

/* The figures of the status page, as JSON, into buf. Returns the text. */
static struct http_text build_status(struct net *n, char *buf, uint16_t size) {
    struct http_text t;

    http_text_begin(&t, buf, size);
    http_put(&t, "{\n\"address\": \"");
    http_put_ip(&t, n->ip);
    http_put(&t, "\",\n\"address_from\": \"");
    http_put(&t, dhcp_bound(n) ? "DHCP" : "fixed (no DHCP server answered)");
    http_put(&t, "\",\n\"link\": \"");
    http_put(&t, g_fec.speed100 ? "100 Mbit/s " : "10 Mbit/s ");
    http_put(&t, g_fec.full_duplex ? "full duplex" : "half duplex");
    http_put(&t, "\",\n\"mqtt\": \"");
#ifdef MQTT_BROKER
    http_put(&t, mqtt_connected(n) ? "connected to " MQTT_BROKER : "not connected to " MQTT_BROKER);
#else
    http_put(&t, "not built in");
#endif
    http_put(&t, "\",\n\"https\": \"");
#if NET_WITH_TLS
    http_put(&t, "TLS 1.3\",\n");
    put_field(&t, "tls_handshakes", g_tls.handshakes, 0);
    put_field(&t, "tls_failed", g_tls.failed, 0);
    put_field(&t, "tls_throttled", g_tls.throttled, 0);
    put_field(&t, "tls_last_handshake_ms", g_tls.handshake_ms, 0);
#else
    http_put(&t, "not built in\",\n");
#endif
    put_field(&t, "stack_used", stack_used(), 0);
    put_field(&t, "stack_room", g_main.stack_room, 0);
    http_put(&t, g_main.noise_ok ? "\"noise_source\": \"analogue converter, working\",\n"
                                 : "\"noise_source\": \"analogue converter, QUIET\",\n");
    put_field(&t, "noise_changes", g_main.noise_changes, 0);
    put_field(&t, "uptime_s", n->now_ms / 1000u, 0);
    put_field(&t, "frames_received", g_fec.rx_frames, 0);
    put_field(&t, "frames_sent", g_fec.tx_frames, 0);
    put_field(&t, "pings_answered", n->stats.icmp_echo_rx, 0);
    put_field(&t, "http_requests", n->http.requests, 0);
    put_field(&t, "led3", g_user_led, 1);
    return t;
}

static void reply_status(struct net *n, struct http_conn *c) {
    struct http_text t = build_status(n, http_scratch(c), NET_HTTP_SCRATCH);
    http_reply(n, c, t.truncated ? 500 : 200, "application/json", t.buf, t.len);
}

/* ------------------------------------------------------------------ */
/* MQTT (only if built with a broker)                                  */
/* ------------------------------------------------------------------ */

#ifdef MQTT_BROKER
#ifndef MQTT_ID
#define MQTT_ID             "m52233demo"
#endif
#define MQTT_STATUS_MS      10000u

static uint32_t g_mqtt_status_ms;
static uint8_t g_mqtt_status_due;

static int same(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void mqtt_publish_status(struct net *n) {
    static char text[400];
    struct http_text t = build_status(n, text, sizeof(text));

    if (!t.truncated && mqtt_publish(n, MQTT_ID "/status", t.buf, t.len, 0, 0) == 0) {
        g_mqtt_status_ms = n->now_ms;
        g_mqtt_status_due = 0;
    }
}

static void on_mqtt(struct net *n, int connected) {
    if (connected) {
        mqtt_publish(n, MQTT_ID "/online", "1", 1, 1, 1);
        mqtt_subscribe(n, MQTT_ID "/led", 1);
        g_mqtt_status_due = 1;
    }
}

static void on_mqtt_message(struct net *n, const char *topic, const uint8_t *payload, uint16_t len) {
    (void)n;
    if (same(topic, MQTT_ID "/led") && len == 1 && (payload[0] == '0' || payload[0] == '1')) {
        g_user_led = (uint8_t)(payload[0] == '1');
        board_led(USER_LED, g_user_led);
        g_mqtt_status_due = 1;          /* say so at once (from the main loop) */
    }
}

static void mqtt_setup(struct net *n) {
    static const struct mqtt_config config = {
        .host = MQTT_BROKER,
        .client_id = MQTT_ID,
#ifdef MQTT_PASSWORD
        .user = MQTT_USER,
        .password = MQTT_PASSWORD,
#endif
        .keepalive_s = 30,
        .will_topic = MQTT_ID "/online",
        .will_message = "0",
        .will_retain = 1,
    };
    mqtt_start(n, &config, on_mqtt, on_mqtt_message);
}

static void mqtt_tick(struct net *n) {
    if (mqtt_connected(n) && (g_mqtt_status_due || n->now_ms - g_mqtt_status_ms >= MQTT_STATUS_MS)) {
        mqtt_publish_status(n);
    }
}
#endif /* MQTT_BROKER */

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

static void on_dhcp(struct net *n, int bound) {
    if (bound) {
        g_main.fallback_armed = 0;
        g_main.fallback_in_use = 0;
        g_main.dhcp_leases++;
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

/*
 * Randomness from the analogue converter (adc_noise.c). The chip has no
 * random number generator, and without this every start begins from the
 * same stored seed with only the timing of network events to tell one
 * from the next. At start: 512 scans of the eight inputs, about 50 ms,
 * for the TLS random generator, and 64 more for the stack's own secrets
 * (TCP sequence numbers, SYN cookies, ports). Afterwards a few scans
 * every second.
 *
 * What a scan is worth was measured (README): four of the M52233DEMO's
 * inputs move by dozens of counts from one reading to the next, the other
 * four by about one. Counting no more than one bit for a whole scan of
 * eight readings, the 512 scans still give twice what a 256-bit key needs.
 *
 * If the converter gives nothing (fewer than one reading in eight
 * changing, or scans timing out), the status says so. The generators then
 * work as they did before, which is weak at start-up but not broken.
 */
#define NOISE_SCANS_AT_START 512

static void noise_stir(unsigned scans) {
    uint8_t fresh[32];
    uint32_t w;

    adc_noise_gather(fresh, scans, 0);
#if NET_WITH_TLS
    tls_add_entropy(&g_tls, fresh, 16);
#endif
    for (int i = 16; i < 32; i += 4) {      /* the other half, for the stack: never the same bytes twice */
        memcpy(&w, fresh + i, 4);
        net_add_entropy(&g_net, w);
    }
    crypto_wipe(fresh, sizeof(fresh));
}

static void noise_at_start(void) {
    uint8_t fresh[32];
    struct adc_noise_stats st;

    adc_noise_init();
    adc_noise_gather(fresh, NOISE_SCANS_AT_START, &st);
#if NET_WITH_TLS
    tls_add_entropy(&g_tls, fresh, sizeof(fresh));
#endif
    crypto_wipe(fresh, sizeof(fresh));
    noise_stir(64);

    g_main.noise_changes = st.changes;
    g_main.noise_timeouts = st.timeouts;
    g_main.noise_ok = st.timeouts == 0 && st.changes >= 8u * (NOISE_SCANS_AT_START - 1) / 8u;
}

int main(void) {
    board_init();
    stack_paint();

    net_init(&g_net, &MAC, fec_send, 0);
    udp_bind(&g_net, 7, udp_echo, 0);
    tcp_listen(&g_net, 7, tcp_echo, 0);
#if NET_WITH_TLS
    {
        static const struct tls_identity identity = {
            TLS_CERT, sizeof(TLS_CERT), TLS_KEY, TLS_SEED, sizeof(TLS_SEED),
        };
        https_start(&g_net, &g_tls, 443, &identity, web_handler);
    }
#else
    http_start(&g_net, 80, web_handler);
#endif
#ifdef WEB_PASSWORD
    http_set_password(&g_net, WEB_USER, WEB_PASSWORD);
#endif
#ifdef MQTT_BROKER
    mqtt_setup(&g_net);
#endif

    noise_at_start();
    fec_init(&MAC);

    uint32_t noise_ms = 0;
    uint32_t blink_ms = 0;
    uint32_t seen_rx = 0, seen_tx = 0;
    uint8_t link_was = 0;

    for (;;) {
        uint32_t now = board_millis();

        fec_poll(&g_net, now);
        net_poll(&g_net, now);
#if NET_WITH_TLS
        tls_poll(&g_net, &g_tls);
#endif

        /* The link came up: ask for an address (again; this may be another network) */
        if (g_fec.link && !link_was) {
            if (dhcp_start(&g_net, on_dhcp) == 0 && !dhcp_bound(&g_net) && !g_main.fallback_in_use) {
                fallback_arm(now);
            }
        }
        link_was = g_fec.link;

#ifdef MQTT_BROKER
        mqtt_tick(&g_net);
#endif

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
        if (now - noise_ms >= 1000) {
            noise_ms = now;
            noise_stir(8);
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
