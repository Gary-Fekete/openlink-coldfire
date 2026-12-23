/*
 * TCP/IP stack demonstration for the M52233DEMO board.
 *
 * Services: answers ping; UDP echo on port 7; TCP echo on port 7.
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
 * Ethernet link, 2 toggles on every received frame, 3 toggles on every
 * transmitted frame.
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
        if (g_fec.rx_frames != seen_rx) {
            seen_rx = g_fec.rx_frames;
            board_led_toggle(2);
        }
        if (g_fec.tx_frames != seen_tx) {
            seen_tx = g_fec.tx_frames;
            board_led_toggle(3);
        }

        g_main.uptime_ms = now;
        g_main.loops++;
    }
}
