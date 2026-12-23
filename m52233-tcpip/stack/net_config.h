/*
 * Compile-time sizes of the TCP/IP stack.
 *
 * Everything is statically allocated inside struct net. These values are
 * chosen for a 32 KB RAM microcontroller; a port may override any of them
 * with -D on the compiler command line.
 */
#ifndef NET_CONFIG_H
#define NET_CONFIG_H

/* Largest Ethernet frame handled, without the 4-byte CRC */
#ifndef NET_FRAME_MAX
#define NET_FRAME_MAX       1514
#endif

/* ARP cache entries */
#ifndef NET_ARP_ENTRIES
#define NET_ARP_ENTRIES     8
#endif

/* Lifetime of a resolved ARP entry, and of an unanswered request */
#ifndef NET_ARP_TTL_MS
#define NET_ARP_TTL_MS      (5u * 60u * 1000u)
#endif
#ifndef NET_ARP_PENDING_MS
#define NET_ARP_PENDING_MS  1000u
#endif

/* UDP sockets */
#ifndef NET_UDP_SOCKETS
#define NET_UDP_SOCKETS     4
#endif

/* Host name sent to the DHCP server (option 12). Undefine to send none. */
#ifndef NET_DHCP_HOSTNAME
#define NET_DHCP_HOSTNAME   "coldfire"
#endif

/* DNS resolver: look-ups that can be in progress at once (each uses a UDP
 * socket while it runs), answers remembered, and the longest host name
 * including its terminating zero */
#ifndef NET_DNS_QUERIES
#define NET_DNS_QUERIES     2
#endif
#ifndef NET_DNS_CACHE
#define NET_DNS_CACHE       4
#endif
#ifndef NET_DNS_NAME_MAX
#define NET_DNS_NAME_MAX    64
#endif
/* A query is sent NET_DNS_TRIES times, waiting NET_DNS_TIMEOUT_MS after
 * the first and twice as long after each further one (1 + 2 + 4 = 7 s) */
#ifndef NET_DNS_TRIES
#define NET_DNS_TRIES       3
#endif
#ifndef NET_DNS_TIMEOUT_MS
#define NET_DNS_TIMEOUT_MS  1000u
#endif
/* Answers are remembered for as long as the server allows, but no longer than this */
#ifndef NET_DNS_TTL_MAX_S
#define NET_DNS_TTL_MAX_S   3600u
#endif

/* Set to 0 to leave the MQTT client out altogether (code and memory) */
#ifndef NET_WITH_MQTT
#define NET_WITH_MQTT       1
#endif

/* MQTT client: the largest packet taken from the broker (larger ones are
 * skipped), and the largest packet that can be published with delivery
 * confirmed (QoS 1), of which a copy is kept until the broker has it */
#ifndef NET_MQTT_RX_MAX
#define NET_MQTT_RX_MAX     256
#endif
#ifndef NET_MQTT_TX_MAX
#define NET_MQTT_TX_MAX     256
#endif
/* How long the broker may take to answer (the log-in, a ping), and the
 * longest pause between attempts to reach it; the pause starts at one
 * second and doubles */
#ifndef NET_MQTT_TIMEOUT_MS
#define NET_MQTT_TIMEOUT_MS         10000u
#endif
#ifndef NET_MQTT_RETRY_MAX_MS
#define NET_MQTT_RETRY_MAX_MS       60000u
#endif

/* HTTP server: the longest request including its headers and body, and
 * the room a handler has for a page it makes up on the spot. (The number
 * of requests at once, NET_HTTP_CONNS, is set further down.) */
#ifndef NET_HTTP_REQ_MAX
#define NET_HTTP_REQ_MAX    512
#endif
#ifndef NET_HTTP_SCRATCH
#define NET_HTTP_SCRATCH    512
#endif
/* Set to 0 to leave HTTPS (the web server over TLS, see tls.h) out of the
 * web server: then no cryptography is linked in */
#ifndef NET_WITH_TLS
#define NET_WITH_TLS                1
#endif
/* An HTTPS connection is kept open for further requests (setting one up
 * is expensive) until nothing has come for this long */
#ifndef NET_HTTP_KEEPALIVE_MS
#define NET_HTTP_KEEPALIVE_MS       15000u
#endif

/* Refuse requests a web browser was tricked into making (see http.c):
 * those whose Host header names neither this device's address nor
 * NET_DHCP_HOSTNAME, and POSTs that come from a page of another site.
 * Set to 0 if the device is reached under other names, for example
 * through a port forwarded by a router. */
#ifndef NET_HTTP_CHECK_ORIGIN
#define NET_HTTP_CHECK_ORIGIN       1
#endif

/* Serve only clients on the device's own subnet. A connection from any
 * other address, which is what a request from the internet looks like when
 * a router forwards a port to the device, is reset before a request is
 * read. Set to 0 to serve routed networks too. */
#ifndef NET_HTTP_LOCAL_ONLY
#define NET_HTTP_LOCAL_ONLY         1
#endif

/* Password protection (http_set_password): the name shown in the browser's
 * log-in box, and how many addresses that gave a wrong password are
 * remembered in order to slow them down */
#ifndef NET_HTTP_REALM
#define NET_HTTP_REALM              "device"
#endif
#ifndef NET_HTTP_AUTH_TRACK
#define NET_HTTP_AUTH_TRACK         4
#endif

/* A request has to be complete this long after the connection opened; the
 * client has to take some of the answer at least this often; and the whole
 * exchange may not take longer than the last */
#ifndef NET_HTTP_REQUEST_TIMEOUT_MS
#define NET_HTTP_REQUEST_TIMEOUT_MS 5000u
#endif
#ifndef NET_HTTP_SEND_TIMEOUT_MS
#define NET_HTTP_SEND_TIMEOUT_MS    10000u
#endif
#ifndef NET_HTTP_TOTAL_TIMEOUT_MS
#define NET_HTTP_TOTAL_TIMEOUT_MS   60000u
#endif

/* TCP connections that can be open at once, and listening ports */
#ifndef NET_TCP_SOCKETS
#define NET_TCP_SOCKETS     4
#endif
#ifndef NET_TCP_LISTENERS
#define NET_TCP_LISTENERS   4
#endif

/* HTTP requests that can be in progress at once. Each uses a TCP
 * connection. With as many as there are TCP sockets (the default), a
 * client that finds the server busy is simply kept waiting by TCP until a
 * socket is free; with fewer, the HTTP server keeps sockets free for other
 * services and turns the extra client away with a reset. */
#ifndef NET_HTTP_CONNS
#define NET_HTTP_CONNS      NET_TCP_SOCKETS
#endif

/* Per-connection TCP buffers, in bytes. The receive buffer bounds the
 * advertised window; the send buffer holds data until it is acknowledged. */
#ifndef NET_TCP_RXBUF
#define NET_TCP_RXBUF       1024
#endif
#ifndef NET_TCP_TXBUF
#define NET_TCP_TXBUF       1460
#endif

/* TCP timing, in milliseconds */
#ifndef NET_TCP_RTO_INITIAL_MS
#define NET_TCP_RTO_INITIAL_MS  1000u   /* before a round trip has been measured */
#endif
#ifndef NET_TCP_RTO_MIN_MS
#define NET_TCP_RTO_MIN_MS      200u
#endif
#ifndef NET_TCP_RTO_MAX_MS
#define NET_TCP_RTO_MAX_MS      30000u
#endif
#ifndef NET_TCP_TIME_WAIT_MS
#define NET_TCP_TIME_WAIT_MS    2000u   /* how long a closed connection lingers */
#endif

/* An empty segment outside the receive window is answered at most this
 * often per connection. Without a limit, two ends that disagree about
 * the sequence numbers answer each other for ever (an "ACK storm", which
 * an attacker can provoke by injecting data into a connection). */
#ifndef NET_TCP_REACK_MS
#define NET_TCP_REACK_MS        200u
#endif

/* A connection on which nothing has arrived for this long is reset, so
 * that a peer cannot occupy the few sockets for ever by connecting and
 * going silent. 0 turns the check off. */
#ifndef NET_TCP_IDLE_TIMEOUT_MS
#define NET_TCP_IDLE_TIMEOUT_MS 0u
#endif

/* Retransmissions of one segment before the connection is given up */
#ifndef NET_TCP_MAX_RETRIES
#define NET_TCP_MAX_RETRIES     8
#endif
#ifndef NET_TCP_SYN_RETRIES
#define NET_TCP_SYN_RETRIES     5       /* our own connection attempts */
#endif
/* Retransmissions of our SYN+ACK when both ends opened at once */
#ifndef NET_TCP_SYNACK_RETRIES
#define NET_TCP_SYNACK_RETRIES  2
#endif

/* How often, at most, the secret key is replaced by one that includes the
 * entropy gathered since. The previous key stays valid for checking, and
 * must outlive a SYN cookie (33 s). */
#ifndef NET_REKEY_MS
#define NET_REKEY_MS            60000u
#endif

/* ICMP errors and TCP resets sent per second, at most. They answer
 * packets nobody asked for, so an unlimited rate would let an attacker
 * use this host to bounce traffic at a forged source address. */
#ifndef NET_ERROR_RATE
#define NET_ERROR_RATE          10
#endif

/* Default time-to-live of transmitted IPv4 packets */
#ifndef NET_IP_TTL
#define NET_IP_TTL          64
#endif

#endif /* NET_CONFIG_H */
