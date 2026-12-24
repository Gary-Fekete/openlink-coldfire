/*
 * Runs the stack on a Linux TAP device, so that it can be exercised by
 * the kernel's own TCP/IP stack (ping, sockets) without any hardware.
 *
 * usage: tap_stack <tap-name> <ip> <netmask> [seconds-to-run]
 *        tap_stack <tap-name> dhcp [seconds-to-run [fallback-ip netmask]]
 *
 * With "dhcp" the address comes from a DHCP server; the fallback address,
 * if given, is used until a server answers.
 *
 * Environment: RESOLVE="name1 name2 ..." looks those names up, one after
 * the other, once there is an address, and prints the results. DNS_SERVER
 * sets the name server (otherwise the one from DHCP is used). GATEWAY sets
 * the router for a fixed address. HTTP_USER and HTTP_PASSWORD protect the
 * web server with a password. DROP_RX_PERCENT makes it lose that share of
 * the frames it receives, as a board does whose receive buffers overflow in
 * a burst. MQTT_BROKER (a name or an address) starts
 * the MQTT client, with MQTT_ID as its client id (default "tapdev") and
 * MQTT_USER, MQTT_PASSWORD to log in: it publishes ID/status once a second,
 * and what it receives on ID/cmd/echo it publishes on ID/echo (ID/cmd/echo1:
 * the same with QoS 1).
 *
 * Services: UDP echo on port 7, TCP echo on port 7, HTTP on port 80
 * (pages "/", "/big", "/api/status", "/api/add?a=1&b=2" and POST "/api/echo").
 */
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <linux/if_tun.h>
#include "net.h"
#include "tls.h"

static int g_fd = -1;

static int tap_tx(void *drv, const uint8_t *frame, uint16_t len) {
    (void)drv;
    return write(g_fd, frame, len) == (ssize_t)len ? 0 : -1;
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void echo_cb(struct net *n, struct udp_sock *s, ip4_t src, uint16_t sport,
                    const uint8_t *data, uint16_t len) {
    if (sport < 1024) {
        return;     /* never echo to a well-known port (echo loops) */
    }
    udp_send(n, s, src, sport, data, len);
}

/* TCP echo: send back whatever arrives, as fast as the send buffer takes it */
static void tcp_echo_pump(struct net *n, struct tcp_sock *s) {
    uint8_t buf[512];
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

static void tcp_echo_event(struct net *n, struct tcp_sock *s, enum tcp_event ev) {
    switch (ev) {
        case TCP_EV_CONNECTED:
            s->user = NULL;             /* not yet asked to close */
            break;
        case TCP_EV_DATA:
        case TCP_EV_SENT:
            tcp_echo_pump(n, s);
            if (s->user && tcp_rx_available(s) == 0) {
                tcp_close(n, s);        /* the peer finished and everything is echoed */
            }
            break;
        case TCP_EV_PEER_CLOSED:
            s->user = s;                /* close once the remaining data has gone back */
            tcp_echo_pump(n, s);
            if (tcp_rx_available(s) == 0) {
                tcp_close(n, s);
            }
            break;
        case TCP_EV_CLOSED:
            break;
    }
}

/* ---- HTTP pages ---- */

static const char PAGE_ROOT[] =
    "<!doctype html>\n<html><head><title>tap_stack</title></head>\n"
    "<body><h1>It works</h1><p>Served by the stack on a TAP device.</p></body></html>\n";
static uint8_t g_big[100000];
static uint32_t g_start_ms;

static void http_handler(struct net *n, struct http_conn *c, const struct http_request *req) {
    char *out = http_scratch(c);
    char a[16], b[16];

    if (req->method == HTTP_GET && http_path_is(req, "/")) {
        http_reply(n, c, 200, "text/html; charset=utf-8", PAGE_ROOT, sizeof(PAGE_ROOT) - 1);
    } else if (req->method == HTTP_GET && http_path_is(req, "/big")) {
        http_reply(n, c, 200, "application/octet-stream", g_big, sizeof(g_big));
    } else if (req->method == HTTP_GET && http_path_is(req, "/api/status")) {
        int len = snprintf(out, NET_HTTP_SCRATCH,
                           "{\"uptime_ms\": %u, \"requests\": %u, \"tcp_rx\": %u, \"tcp_tx\": %u}\n",
                           (unsigned)(n->now_ms - g_start_ms), (unsigned)n->http.requests,
                           (unsigned)n->stats.tcp_rx, (unsigned)n->stats.tcp_tx);
        http_reply(n, c, 200, "application/json", out, (uint32_t)len);
    } else if (req->method == HTTP_GET && http_path_is(req, "/api/add")) {
        if (http_query_param(req, "a", a, sizeof(a)) < 0 || http_query_param(req, "b", b, sizeof(b)) < 0) {
            http_reply(n, c, 400, "text/plain", "need a and b\n", 13);
        } else {
            int len = snprintf(out, NET_HTTP_SCRATCH, "%ld\n", atol(a) + atol(b));
            http_reply(n, c, 200, "text/plain", out, (uint32_t)len);
        }
    } else if (http_path_is(req, "/api/echo")) {
        if (req->method != HTTP_POST) {
            http_reply(n, c, 405, "text/plain", "POST only\n", 10);
        } else {
            memcpy(out, req->body, req->body_len);
            http_reply(n, c, 200, "application/octet-stream", out, req->body_len);
        }
    }
    /* anything else: the server answers 404 */
}

/* ---- MQTT demonstration ---- */

static char g_mqtt_id[40], g_topic_status[60], g_topic_online[60], g_topic_cmd[60], g_topic_echo[60];
static char g_topic_cmd_echo[60], g_topic_cmd_echo1[60];
static uint32_t g_status_ms;

static void mqtt_event(struct net *n, int connected) {
    printf("mqtt: %s\n", connected ? "connected" : "disconnected");
    fflush(stdout);
    if (connected) {
        mqtt_publish(n, g_topic_online, "1", 1, 1, 1);
        mqtt_subscribe(n, g_topic_cmd, 1);
    }
}

static void mqtt_message(struct net *n, const char *topic, const uint8_t *payload, uint16_t len) {
    if (strcmp(topic, g_topic_cmd_echo) == 0) {
        mqtt_publish(n, g_topic_echo, payload, len, 0, 0);
    } else if (strcmp(topic, g_topic_cmd_echo1) == 0) {
        mqtt_publish(n, g_topic_echo, payload, len, 1, 0);
    }
}

static void mqtt_setup(struct net *n) {
    static struct mqtt_config cfg;
    snprintf(g_mqtt_id, sizeof(g_mqtt_id), "%s", getenv("MQTT_ID") ? getenv("MQTT_ID") : "tapdev");
    snprintf(g_topic_status, sizeof(g_topic_status), "%s/status", g_mqtt_id);
    snprintf(g_topic_online, sizeof(g_topic_online), "%s/online", g_mqtt_id);
    snprintf(g_topic_cmd, sizeof(g_topic_cmd), "%s/cmd/#", g_mqtt_id);
    snprintf(g_topic_echo, sizeof(g_topic_echo), "%s/echo", g_mqtt_id);
    snprintf(g_topic_cmd_echo, sizeof(g_topic_cmd_echo), "%s/cmd/echo", g_mqtt_id);
    snprintf(g_topic_cmd_echo1, sizeof(g_topic_cmd_echo1), "%s/cmd/echo1", g_mqtt_id);
    cfg.host = getenv("MQTT_BROKER");
    cfg.client_id = g_mqtt_id;
    cfg.user = getenv("MQTT_USER");
    cfg.password = getenv("MQTT_PASSWORD");
    cfg.keepalive_s = 10;
    cfg.will_topic = g_topic_online;
    cfg.will_message = "0";
    cfg.will_retain = 1;
    if (mqtt_start(n, &cfg, mqtt_event, mqtt_message) != 0) {
        fprintf(stderr, "mqtt: configuration not usable\n");
        exit(1);
    }
}

/* Once a second while connected */
static void mqtt_tick(struct net *n, uint32_t now) {
    if (mqtt_connected(n) && now - g_status_ms >= 1000) {
        char text[80];
        int len = snprintf(text, sizeof(text), "uptime %u ms, received %u", (unsigned)(now - g_start_ms),
                           (unsigned)n->mqtt.received);
        g_status_ms = now;
        mqtt_publish(n, g_topic_status, text, (uint16_t)len, 0, 0);
    }
}

/* ---- HTTPS: the web server's pages over TLS ---- */

static struct tls_server g_tls;
static struct tls_identity g_tls_id;
static uint8_t g_tls_cert[2048], g_tls_key[32], g_tls_seed[32];

/* A test that is done with us sends SIGTERM: leave the loop and print the
 * statistics, as when the time is up */
static volatile sig_atomic_t g_stop;

static void on_term(int sig) {
    (void)sig;
    g_stop = 1;
}

static void tls_setup(struct net *n) {
    FILE *f = fopen(getenv("TLS_CERT"), "rb");
    const char *key = getenv("TLS_KEY");
    FILE *r = fopen("/dev/urandom", "rb");

    if (!f || !key || strlen(key) != 64 || !r || fread(g_tls_seed, 1, 32, r) != 32) {
        fprintf(stderr, "tls: need TLS_CERT (a DER file) and TLS_KEY (64 hex digits)\n");
        exit(1);
    }
    uint8_t fresh[32];
    if (fread(fresh, 1, sizeof(fresh), r) != sizeof(fresh)) {
        exit(1);
    }
    g_tls_id.cert_len = (uint16_t)fread(g_tls_cert, 1, sizeof(g_tls_cert), f);
    fclose(f);
    fclose(r);
    for (int i = 0; i < 32; i++) {
        unsigned v;
        sscanf(key + 2 * i, "%2x", &v);
        g_tls_key[i] = (uint8_t)v;
    }
    g_tls_id.cert = g_tls_cert;
    g_tls_id.key = g_tls_key;
    g_tls_id.seed = g_tls_seed;
    g_tls_id.seed_len = 32;
    if (https_start(n, &g_tls, 443, &g_tls_id, http_handler) != 0) {
        fprintf(stderr, "tls: could not start (certificate of %u bytes; the limit is %u)\n",
                (unsigned)g_tls_id.cert_len, (unsigned)NET_TLS_TX_MAX - 16);
        exit(1);
    }
    tls_add_entropy(&g_tls, fresh, sizeof(fresh));     /* as a port with a noise source does */
    if (getenv("TLS_THROTTLE") && atoi(getenv("TLS_THROTTLE")) == 0) {
        tls_set_throttle(&g_tls, 0);    /* for tests that make failing handshakes by the hundred */
    }
}

static ip4_t parse_ip(const char *text) {
    struct in_addr a;
    if (inet_pton(AF_INET, text, &a) != 1) {
        fprintf(stderr, "bad address: %s\n", text);
        exit(2);
    }
    return ntohl(a.s_addr);
}

static void show_ip(const char *label, ip4_t a) {
    printf("%s %u.%u.%u.%u", label, (unsigned)(a >> 24), (unsigned)((a >> 16) & 255),
           (unsigned)((a >> 8) & 255), (unsigned)(a & 255));
}

/* The names in RESOLVE, looked up one after the other */
static char g_names[512];
static char *g_next_name;

static void resolve_next(struct net *n);

static void dns_result(struct net *n, const char *name, ip4_t addr, void *user) {
    (void)user;
    if (addr != IP4_ANY) {
        printf("dns: %s ->", name);
        show_ip("", addr);
        printf("\n");
    } else {
        printf("dns: %s -> no address\n", name);
    }
    fflush(stdout);
    resolve_next(n);
}

static void resolve_next(struct net *n) {
    while (g_next_name && *g_next_name) {
        char *name = g_next_name;
        char *end = strchr(name, ' ');
        if (end) {
            *end = '\0';
            g_next_name = end + 1;
        } else {
            g_next_name = NULL;
        }
        if (*name == '\0') {
            continue;
        }
        if (dns_resolve(n, name, dns_result, NULL) == 0) {
            return;                 /* the callback carries on from here */
        }
        printf("dns: %s -> could not be looked up\n", name);
        fflush(stdout);
    }
}

static void resolve_start(struct net *n) {
    const char *names = getenv("RESOLVE");
    if (names && !g_names[0]) {
        snprintf(g_names, sizeof(g_names), "%s", names);
        g_next_name = g_names;
        resolve_next(n);
    }
}

static void dhcp_event(struct net *n, int bound) {
    if (bound) {
        show_ip("dhcp: bound", n->ip);
        show_ip(" mask", n->netmask);
        show_ip(" router", n->gateway);
        show_ip(" dns", n->dhcp.dns);
        show_ip(" server", n->dhcp.server);
        printf(" lease %u s (renew at %u s)\n", (unsigned)n->dhcp.lease_s, (unsigned)n->dhcp.t1_s);
        fflush(stdout);
        resolve_start(n);
    } else {
        printf("dhcp: address lost\n");
    }
    fflush(stdout);
}

int main(int argc, char **argv) {
    static struct net net;
    static const mac_t mac = {{0x02, 0x00, 0x00, 0x00, 0x00, 0x02}};

    int use_dhcp = argc >= 3 && strcmp(argv[2], "dhcp") == 0;
    if (argc < (use_dhcp ? 3 : 4)) {
        fprintf(stderr, "usage: %s <tap-name> <ip> <netmask> [seconds]\n"
                        "       %s <tap-name> dhcp [seconds [fallback-ip netmask]]\n", argv[0], argv[0]);
        return 2;
    }
    int seconds_arg = use_dhcp ? 3 : 4;
    signal(SIGTERM, on_term);
    int seconds = argc > seconds_arg ? atoi(argv[seconds_arg]) : 0;

    g_fd = open("/dev/net/tun", O_RDWR);
    if (g_fd < 0) {
        perror("/dev/net/tun");
        return 1;
    }
    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
    strncpy(ifr.ifr_name, argv[1], IFNAMSIZ - 1);
    if (ioctl(g_fd, TUNSETIFF, &ifr) < 0) {
        perror("TUNSETIFF");
        return 1;
    }

    net_init(&net, &mac, tap_tx, NULL);
    udp_bind(&net, 7, echo_cb, NULL);
    tcp_listen(&net, 7, tcp_echo_event, NULL);
    for (size_t i = 0; i < sizeof(g_big); i++) {
        g_big[i] = (uint8_t)(i * 7 + i / 251);
    }
    http_start(&net, 80, http_handler);

    int drop_percent = getenv("DROP_RX_PERCENT") ? atoi(getenv("DROP_RX_PERCENT")) : 0;
    unsigned dropped = 0;
    uint32_t start = now_ms();
    g_start_ms = start;
    net_poll(&net, start);
    if (use_dhcp) {
        /* as the firmware does: the start-up time is the first entropy */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        net_add_entropy(&net, (uint32_t)ts.tv_nsec ^ (uint32_t)getpid());
        net_poll(&net, start);
        if (argc > 5) {
            net_set_ip4(&net, parse_ip(argv[4]), parse_ip(argv[5]), IP4_ANY);
        }
        if (dhcp_start(&net, dhcp_event) != 0) {
            fprintf(stderr, "dhcp: no UDP socket free\n");
            return 1;
        }
    } else {
        net_set_ip4(&net, parse_ip(argv[2]), parse_ip(argv[3]),
                    getenv("GATEWAY") ? parse_ip(getenv("GATEWAY")) : IP4_ANY);
    }
    if (getenv("HTTP_PASSWORD")) {
        http_set_password(&net, getenv("HTTP_USER") ? getenv("HTTP_USER") : "admin", getenv("HTTP_PASSWORD"));
    }
    if (getenv("DNS_SERVER")) {
        dns_set_server(&net, parse_ip(getenv("DNS_SERVER")));
    }
    if (!use_dhcp) {
        resolve_start(&net);
    }
    if (getenv("MQTT_BROKER")) {
        mqtt_setup(&net);
    }
    if (getenv("TLS_CERT")) {
        tls_setup(&net);
    }

    for (;;) {
        struct pollfd pfd = {g_fd, POLLIN, 0};
        /* do not sleep while TLS has calculating to do */
        if (poll(&pfd, 1, tls_busy(&g_tls) ? 0 : 10) > 0 && (pfd.revents & POLLIN)) {
            uint8_t frame[2048];
            ssize_t len = read(g_fd, frame, sizeof(frame));
            if (drop_percent && rand() % 100 < drop_percent) {
                dropped++;
                len = 0;
            }
            if (len > 0 && len <= NET_FRAME_MAX) {
                /* as the firmware does: the arrival time of every frame is entropy */
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                net_add_entropy(&net, (uint32_t)ts.tv_nsec);
                net_input(&net, frame, (uint16_t)len);
            }
        }
        uint32_t t = now_ms();
        net_poll(&net, t);
        tls_poll(&net, &g_tls);
        mqtt_tick(&net, t);
        if (g_stop || (seconds > 0 && t - start >= (uint32_t)seconds * 1000u)) {
            break;
        }
    }

    if (use_dhcp) {
        printf("dhcp: state %u, lease renewed %u times\n", (unsigned)net.dhcp.state,
               (unsigned)net.dhcp.renewals);
    }
    if (drop_percent) {
        printf("dropped %u received frames on purpose (%d%%)\n", dropped, drop_percent);
    }
    printf("http: %u requests, %u refused as bad, %u timed out, %u turned away\n",
           (unsigned)net.http.requests, (unsigned)net.http.bad_requests, (unsigned)net.http.timeouts,
           (unsigned)net.http.refused);
    printf("http: %u forbidden, %u from outside the subnet, %u asked for a password, %u wrong passwords, "
           "%u held off, %u on a kept connection\n", (unsigned)net.http.forbidden, (unsigned)net.http.not_local,
           (unsigned)net.http.unauthorized, (unsigned)net.http.wrong_password, (unsigned)net.http.held_off,
           (unsigned)net.http.kept);
    if (g_tls.port) {
        printf("tls: %u handshakes, %u failed, %u timed out, %u bad records, %u refused, %u alerts received, "
               "%u made to wait\n",
               (unsigned)g_tls.handshakes, (unsigned)g_tls.failed, (unsigned)g_tls.timeouts,
               (unsigned)g_tls.bad_records, (unsigned)g_tls.refused, (unsigned)g_tls.alerts_rx,
               (unsigned)g_tls.throttled);
    }
    if (net.mqtt.connects || net.mqtt.refused) {
        printf("mqtt: connected %u times, lost %u, refused %u, published %u, received %u, skipped %u, "
               "protocol errors %u\n", (unsigned)net.mqtt.connects, (unsigned)net.mqtt.disconnects,
               (unsigned)net.mqtt.refused, (unsigned)net.mqtt.published, (unsigned)net.mqtt.received,
               (unsigned)net.mqtt.skipped, (unsigned)net.mqtt.protocol_errors);
    }
    if (net.dns.sent) {
        printf("dns: %u queries sent, %u answered, %u failed, %u timed out, %u ignored, %u from the cache\n",
               (unsigned)net.dns.sent, (unsigned)net.dns.answered, (unsigned)net.dns.failed,
               (unsigned)net.dns.timeouts, (unsigned)net.dns.ignored, (unsigned)net.dns.cache_hits);
    }
    const struct net_stats *st = &net.stats;
    printf("stack: rx %u, tx %u, dropped %u, checksum errors %u, pings answered %u, "
           "udp rx %u tx %u, arp req rx %u, arp replies tx %u, tcp rx %u tx %u retransmits %u resets %u\n",
           (unsigned)st->rx_frames, (unsigned)st->tx_frames, (unsigned)st->rx_dropped,
           (unsigned)st->rx_cksum_errors, (unsigned)st->icmp_echo_rx, (unsigned)st->udp_rx,
           (unsigned)st->udp_tx, (unsigned)st->arp_requests_rx, (unsigned)st->arp_replies_tx,
           (unsigned)st->tcp_rx, (unsigned)st->tcp_tx, (unsigned)st->tcp_retransmits,
           (unsigned)st->tcp_resets_tx);
    return 0;
}
