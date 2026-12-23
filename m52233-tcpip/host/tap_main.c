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
 * sets the name server (otherwise the one from DHCP is used).
 *
 * Services: UDP echo on port 7, TCP echo on port 7.
 */
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <poll.h>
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

    uint32_t start = now_ms();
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
        net_set_ip4(&net, parse_ip(argv[2]), parse_ip(argv[3]), IP4_ANY);
    }
    if (getenv("DNS_SERVER")) {
        dns_set_server(&net, parse_ip(getenv("DNS_SERVER")));
    }
    if (!use_dhcp) {
        resolve_start(&net);
    }

    for (;;) {
        struct pollfd pfd = {g_fd, POLLIN, 0};
        if (poll(&pfd, 1, 10) > 0 && (pfd.revents & POLLIN)) {
            uint8_t frame[2048];
            ssize_t len = read(g_fd, frame, sizeof(frame));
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
        if (seconds > 0 && t - start >= (uint32_t)seconds * 1000u) {
            break;
        }
    }

    if (use_dhcp) {
        printf("dhcp: state %u, lease renewed %u times\n", (unsigned)net.dhcp.state,
               (unsigned)net.dhcp.renewals);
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
