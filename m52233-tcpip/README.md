# TCP/IP stack for the M52233DEMO (MCF52233 ColdFire)

A small TCP/IP stack written from scratch, with a driver for the MCF52233's
on-chip Ethernet controller (FEC) and PHY (EPHY).

Status on 2026-12-22: the stack passes its PC tests, works against Linux's own
networking on a virtual link, and runs on the board, where ping, UDP and TCP
all work over a real cable to a PC. It has been hardened against the common
network attacks; see "Security" for what that covers and what it does not.
A DHCP client was added the same day. It is tested against dnsmasq on a
virtual link and on the board: the board obtained a lease from dnsmasq over
the cable and kept it renewed, and falls back to its fixed address when no
server answers. A DNS resolver followed; it is tested against dnsmasq on a
virtual link and on the board, which looked a name up at the name server it
had been given by DHCP. An HTTP server followed; it is tested with curl and
Python clients on a virtual link and on the board, which serves a status
page. An MQTT client followed. It is tested against a scripted broker,
and, over Linux's TCP and on the board, against a small test broker written
for the purpose and against mosquitto.

TLS 1.3, for HTTPS, was added on 2026-12-23, cryptography and all written
for this stack. **Read the warning in the "TLS" section before using it.**
On a PC it works with OpenSSL, curl and Python and its cryptography agrees
with OpenSSL; on the board HTTPS was run the same day (`make firmware TLS=1`):
a connection takes 0.36 s to set up (3.3 s before the big-number arithmetic
was written in assembly for the chip, its EMAC unit doing the multiplying),
after which requests are served at about
118 a second, and the board goes on answering ping while it calculates.

**Building something with it?** [GUIDE.md](GUIDE.md) explains how to use
the chip and this stack for measuring (data acquisition) and for switching
things (a thermostat for a furnace or a water heater), with worked code,
the memory and time budget, and what to settle about safety and security
before anything is left running unattended.

## Layout

| Path | Contents |
|---|---|
| `stack/` | The stack, portable C11: `net_core.c` (Ethernet, checksum), `arp.c`, `ipv4.c` (IPv4 and ICMP), `udp.c`, `tcp.c`, `dhcp.c`, `dns.c`, `http.c`, `mqtt.c`, `tls.c` (TLS 1.3 server), `crypto.c` (its cryptography). Interface in `net.h`, sizes in `net_config.h` |
| `port/m52233/` | The board: `startup.S`, `m52233.ld`, `board.c` (clock, timer, LEDs), `fec.c` (Ethernet driver), `adc_noise.c` (randomness from the analogue converter), `libc_min.c`, `main.c` (demo); `pid.c` (a PID controller for the guide's heater example, not part of the firmware); `emac_mul.S` (big-number multiplication with the EMAC unit), `bn_addsub.S` (addition and subtraction with the carry flag), `asm_check.c` (compares both with the C versions), `bench_crypto.c` (benchmark firmware) |
| `host/tap_main.c` | Runs the stack on a Linux TAP device |
| `tests/` | Unit tests `test_net.c`, `test_tcp.c`, `test_dhcp.c`, `test_dns.c`, `test_http.c`, `test_mqtt.c`, `test_bignum.c`, `test_pid.c` (the PID controller against a simulated water tank); `fuzz_tls.c` (fuzz harness for the TLS server) with `fuzz_tls_seeds.py`; `test_wycheproof.py`; `mqtt_broker.py` (a test broker), `interop_mqtt.py`, `board_mqtt_test.py`; `crypto_tool.c` and `test_crypto.py` (the cryptography against OpenSSL), `interop_tls.py` (HTTPS against real clients); `interop.sh` (against Linux), `interop_dhcp.sh` (DHCP and DNS against dnsmasq); `board_test.py` (against a real board) |

## Building and testing

| Command | What it does | Needs |
|---|---|---|
| `make test` | Unit tests with address and undefined-behaviour sanitizers | gcc |
| `make interop` | Runs the stack on a TAP device in a private network namespace and exercises it with `ping`, Python sockets and HTTP clients (curl, Python) | gcc, no root |
| `make interop-dhcp` | The DHCP client and the DNS resolver against dnsmasq, the same way; about 80 s | gcc, dnsmasq, no root |
| `make test-crypto` | Every piece of the cryptography against OpenSSL and Python | gcc, openssl |
| `make interop-tls` | HTTPS against OpenSSL's `s_client`, curl and Python's `ssl`, including clients and records that must be refused; about half a minute | gcc, openssl, no root |
| `make flash-bench` | A firmware that times the cryptography on the board and checks its answers (read `g_bench` with a debugger, after `monitor halt`) | the board |
| `make tls-identity` | The board's TLS key and certificate (not for git), and `board-cert.pem` for the clients | openssl |
| `make interop-mqtt` | The MQTT client against the test broker (and mosquitto, if installed), the same way; about a minute | gcc, no root |
| `python3 tests/board_mqtt_test.py <address to listen on>` | Runs the test broker and checks what a board built with MQTT does | a board built with `MQTT_BROKER=...`, no root |
| `python3 tests/board_test.py <address> [--idle]` | Ping, UDP and TCP echo, many clients, the error-reply limit and the web server against a real board | a board on the network, no root |
| `make firmware` | Builds `build/firmware.elf` and `.s19` | `m68k-elf-gcc` |
| `make flash` | Programs the board | OpenLink ColdFire's `m68k-gdbserver` |

## What the stack does

- **Ethernet and ARP:** cache of 8 entries with ageing; one outgoing packet is
  held while its next hop is resolved.
- **IPv4:** no options sent, none interpreted; no fragmentation or reassembly
  (fragments are dropped).
- **ICMP:** answers echo requests; reports unreachable UDP ports.
- **UDP:** sockets bound to a port, with a receive callback.
- **TCP:** active and passive open (incoming connections use SYN cookies),
  graceful close and reset, retransmission with a measured timeout, fast
  retransmit, zero-window probing, the MSS option, an optional idle timeout.
  Out-of-order segments are not kept, and there is no congestion window,
  selective acknowledgement, window scaling or delayed acknowledgement.
- **DHCP client:** gets the address, subnet mask, router and name server,
  and renews the lease at the times the server gives; see "DHCP" below.
- **DNS resolver:** looks up the IPv4 address of a host name at a name
  server, follows aliases, and remembers answers; see "DNS" below.
- **HTTP server:** GET, HEAD and POST, one request per connection, pages
  of any length; see "HTTP server" below.
- **MQTT client:** version 3.1.1, QoS 0 and 1, stays connected by itself;
  see "MQTT client" below. `NET_WITH_MQTT=0` leaves it out.
- **TLS 1.3 server**, for HTTPS: see "TLS" below, and its warning.
- **Not there yet:** IPv6, TLS for the MQTT client.

All state is in one `struct net`; there is no dynamic memory. Headers are
read and written byte by byte, so the code does not depend on byte order: it
is tested on a little-endian PC and runs on the big-endian ColdFire.

## DHCP

```c
static void on_dhcp(struct net *n, int bound) { /* address obtained or lost */ }

dhcp_start(&net, on_dhcp);      /* when the link comes up */
```

- **Until a server answers** the interface keeps what it had: no address, or
  one set with `net_set_ip4()`, which then serves as a fallback and is
  replaced when a lease arrives. The client keeps asking, after 4, 8, 16, 32
  and then every 64 seconds.
- **With a lease** it renews at half the lease time (or when the server
  says), asks any server at seven eighths, and gives the address up when the
  lease runs out. The callback reports an address gained or lost.
- **When the link comes back up** call `dhcp_start()` again: it gives up the
  lease and asks anew, since it may be another network.
- **Results** are in `net->ip`, `net->netmask`, `net->gateway` and
  `net->dhcp.dns` (the name server is stored; nothing uses it yet).
- **It uses** one UDP socket and no memory beyond `struct net`. The host
  name it sends is `NET_DHCP_HOSTNAME` ("coldfire").
- **Not implemented:** remembering the address across restarts
  (INIT-REBOOT), checking that an offered address is unused before taking it
  and declining it if not (DHCPDECLINE), DHCPRELEASE, DHCPINFORM, and options
  stored in the `sname` and `file` fields (option overload).
- **Existing TCP connections** do not survive a change of address.

## DNS

```c
static void on_result(struct net *n, const char *name, ip4_t addr, void *user) {
    /* addr is the host's address, or IP4_ANY if there is none */
}

dns_resolve(&net, "example.com", on_result, NULL);
```

- **The answer comes through the callback:** at once if the name is an
  address written out ("192.168.1.10") or the answer is remembered, otherwise
  when the server answers. A query is sent three times (after 1 and 2 more
  seconds) and given up after 7 seconds.
- **The name server** is the one DHCP gave, unless `dns_set_server()` sets
  another.
- **Aliases** (CNAME records) in the answer are followed to the address.
- **Answers are remembered** for the lifetime the server gives them, at most
  an hour, in a cache of `NET_DNS_CACHE` (4) names. The cache is emptied when
  DHCP changes the address.
- **It uses** one UDP socket per look-up in progress, at most
  `NET_DNS_QUERIES` (2) at a time; `dns_resolve()` returns -1 if it cannot
  start. Names are limited to `NET_DNS_NAME_MAX` - 1 (63) characters.
- **Against forged answers** each query has an unpredictable number and its
  own unpredictable source port (about 30 bits together), and an answer is
  taken only from the server asked, to that port, with that number,
  repeating the question. Records about other names are not believed.
- **Not implemented:** IPv6 addresses (AAAA), answers over TCP (an answer too
  long for UDP is a failure), a second name server, search domains, EDNS,
  DNSSEC, and remembering that a name does not exist.

## HTTP server

```c
static void handler(struct net *n, struct http_conn *c, const struct http_request *req) {
    if (req->method == HTTP_GET && http_path_is(req, "/")) {
        http_reply(n, c, 200, "text/html; charset=utf-8", PAGE, sizeof(PAGE) - 1);
    }
    /* no reply: the server answers 404 */
}

http_start(&net, 80, handler);
```

- **The handler** gets the method (`HTTP_GET` or `HTTP_POST`; HEAD is shown
  as GET and the server leaves the body out), the path, the query and the
  body, and answers with `http_reply()` before it returns.
- **The body of a response** may be any length and is sent as the client
  takes it. It has to stay valid until then: constant data, or text made up
  in the request's own buffer (`http_scratch()`, `NET_HTTP_SCRATCH` = 512
  bytes).
- **Helpers**, since the firmware has no printf or string library:
  `http_path_is()`, `http_query_param()` and `http_form_param()` (with
  %-escapes decoded), and `http_text_begin()`, `http_put()`,
  `http_put_uint()`, `http_put_ip()` to put text together.
- **One request per connection:** every response says `Connection: close`.
  `NET_HTTP_CONNS` requests can be in progress at once (by default as many as
  there are TCP sockets; further clients are kept waiting by TCP, not turned
  away).
- **Limits:** a request, headers and body together, must fit in
  `NET_HTTP_REQ_MAX` bytes; longer ones get 431 or 413. The stack's default
  is 512, enough for curl and scripts; a browser's headers alone come to
  about 750 bytes (measured: 512 answered such a request with 431), so the
  firmware is built with 1024. Lines must end
  with CR LF. Other methods get 501, chunked request bodies 501, a
  malformed request 400.
- **Clients that stall:** a request must be complete within 5 seconds (else
  408); a client that takes nothing of the response for 10 seconds is
  dropped; no exchange may take longer than 60 seconds.
- **Every response** carries `Cache-Control: no-store`,
  `X-Content-Type-Options: nosniff` and `X-Frame-Options: DENY`.
- **Requests a browser was tricked into making are refused with 403**
  (`NET_HTTP_CHECK_ORIGIN`, on by default): a request whose `Host` header
  names neither the device's address nor its host name, which is what DNS
  rebinding looks like, and a POST whose `Origin` header names another
  site, which is what cross-site request forgery looks like. Requests
  without those headers, as curl and scripts make them, are not affected.
  Turn it off if the device is reached under other names, for example
  through a router's port forward.
- **Password** (`http_set_password(&net, "user", "password")`): every
  request then needs the user name and password (HTTP Basic authentication;
  a browser shows its log-in box), and the handler sees only requests that
  gave them. An address that gives a wrong password must wait before its
  next attempt is even looked at: one second, doubling with each further
  wrong one up to about a minute. Guessing from many addresses gains
  nothing: once the table of waiting addresses is full, addresses not in it
  wait as well. The password is not encrypted on the wire.
- **Local clients only** (`NET_HTTP_LOCAL_ONLY`, on by default): a
  connection from an address outside the device's own subnet is reset
  before a request is read. That is what a request from the internet looks
  like if a router forwards a port to the device.
- **Not implemented:** keeping a connection for several requests, chunked
  bodies, compression, ranges, conditional requests, and TLS.

## TLS

> **Warning.** The TLS here, and all the cryptography under it, was written
> by one author for this project and has been reviewed by nobody. It has
> been tested for correct results, against published attack vectors and by
> fuzzing, but not for what it leaks through timing, and no test replaces a
> review. It keeps a casual eavesdropper out. Do not rely on it against
> anyone who means it, and do not reuse it elsewhere.

```c
static struct tls_server tls;
static const struct tls_identity identity = { cert, cert_len, key, seed, seed_len };

https_start(&net, &tls, 443, &identity, handler);   /* the handler of the web server */
...
net_poll(&net, now);
tls_poll(&net, &tls);                               /* in the main loop */
```

- **What it speaks:** TLS 1.3 only, with one cipher suite
  (TLS_CHACHA20_POLY1305_SHA256), one key exchange (X25519) and one
  signature scheme (ECDSA with P-256 and SHA-256). Current browsers, curl
  and OpenSSL all offer these.
- **Identity:** a P-256 key and a self-signed certificate, made by
  `tools/make_tls_identity.sh`. A client has to be given the certificate
  (`curl --cacert board-cert.pem`, or imported into the browser) to be sure
  it is talking to the board; without that it can only warn.
- **One connection at a time** (`NET_TLS_CONNS`), about 3.4 kB of RAM. A
  second client is turned away while one is connected.
- **A connection takes seconds to set up** on the board (see the table),
  so HTTPS connections are kept open for further requests, until none has
  come for 15 seconds.
- **The board stays responsive meanwhile:** the long calculations are done
  a few milliseconds at a time from `tls_poll()`, and the key pair for the
  next connection is made ahead of time while nothing else is going on.
- **The ClientHello is read as a stream**, never stored: with today's
  post-quantum key shares it is 1.5 kB and more, of which 32 bytes matter
  here.
- **Limits on what a client may send:** records of up to `NET_TLS_RX_MAX`
  (1280) bytes; longer ones are refused with an alert.
- **Random numbers:** the chip has no hardware random number generator
  (only the MCF52235 has one). The generator is seeded with 32 random bytes
  made on the PC and stored in the firmware, then stirred at every start
  with electrical noise from the chip's analogue-to-digital converter, and
  afterwards with more of it and with the timing of network events. See
  "Randomness" below. Someone who reads the flash gets the seed.
- **Clients that do not finish their handshakes are made to wait.** A
  handshake costs the board a third of a second of calculation and the
  client next to nothing, and one connection is served at a time. An
  address whose handshake did not complete, for whatever reason, is not
  taken again for a second; after the next one in a row for two seconds,
  then four, up to about a minute. A completed handshake clears the
  record, and so does two minutes of quiet. Four addresses are remembered
  (`NET_TLS_THROTTLE_TRACK`); when unfinished handshakes come from more
  than that, addresses not seen before wait a second too, so that
  changing address does not get round it. The same scheme as for wrong
  passwords. A browser that shows its certificate warning has made one
  unfinished handshake; by the time the warning has been read the second
  is over.
- **Not implemented:** HelloRetryRequest (a client must send an X25519 key
  share in its first message), session resumption, client certificates,
  TLS 1.2 and older, and TLS for the stack's own outgoing connections
  (the MQTT client is still unencrypted).

Timed on the board (60 MHz, no cryptographic hardware), with every answer
checked against the PC's:

| Operation | In C | 1: multiplication with the EMAC | 2: plus addition and subtraction in assembly | 3: plus squaring and the P-256 reduction |
|---|---|---|---|---|
| A 256 x 256 bit product | 159 µs | 15.4 µs | 15.4 µs | 15.4 µs |
| A 256-bit square | 159 µs | 15.4 µs | 15.4 µs | 10.5 µs |
| A Montgomery reduction, any modulus | 175 µs | 20.5 µs | 20.5 µs | 20.5 µs |
| A Montgomery reduction for the P-256 prime | 175 µs | 20.5 µs | 20.5 µs | 5.5 µs |
| A 256-bit addition | 5.2 µs | 5.2 µs | 1.8 µs | 1.8 µs |
| "Subtract the modulus if not below it" | 10.1 µs | 10.1 µs | 3.0 µs | 3.0 µs |
| X25519, once per connection plus once ahead of time | 585 ms | 123 ms | 104 ms | 98 ms |
| ECDSA signature, once per connection | 2569 ms | 380 ms | 270 ms | 189 ms |
| A whole TLS handshake, on the board's clock | 3,244 ms | 569 ms | 450 ms | 358 ms |

SHA-256 (3.4 ms for 1000 bytes) and ChaCha20-Poly1305 (7.0 ms for 1000
bytes) are not affected. The times of single routines vary by about a
tenth from one build to the next, with where the code lands in memory.

### The assembly routines: the EMAC unit and the carry flag

The ColdFire has no instruction for the 64-bit product of two 32-bit
numbers, so the portable C builds each one from four 16 x 16 bit
multiplications and a dozen additions. The chip's multiply-accumulate
unit (EMAC) multiplies two 16-bit halves of two registers and adds the
product to a 48-bit accumulator in one clock cycle. `port/m52233/emac_mul.S`
uses it for the three routines in which the public-key calculations spend
nearly all their time: the 256-bit product, the Montgomery reduction, and
"add a number times a limb".

The additions and subtractions around them are in assembly too
(`port/m52233/bn_addsub.S`): in C the carry from one limb to the next has
to be found by comparisons, and the processor has it in a flag that its
ADDX and SUBX instructions use and set. Six routines: add, subtract, add
or subtract one limb, "subtract the modulus if not below it", and "add the
modulus if the subtraction borrowed". They do the same work whatever the
numbers are, and none of the assembly branches.

Two further routines save work where the numbers allow it:

- **Squaring** (`crypto_sqr256` in `emac_mul.S`). In a square every
  product of two different limbs comes twice; the EMAC can add a product
  shifted left by a bit, so each is multiplied once: 36 limb products
  instead of 64.
- **The reduction for the P-256 prime** (`crypto_redc_p256` in
  `bn_addsub.S`). The prime is 2^256 - 2^224 + 2^192 + 2^96 - 1, and
  multiplying by it is shifting, adding and subtracting. The reduction
  becomes one pass over 16 limbs with five additions or subtractions each
  and no multiplication at all. Its C version is checked against the
  general reduction on the PC (`tests/test_bignum.c`, a million numbers),
  and the assembly against the general reduction on the chip.

The firmware is built with all of them unless `ASM=0` is given; a build
for another processor uses the C versions in `stack/crypto.c`, which
compute exactly the same.

- **How it is checked:** on the chip, by the benchmark firmware
  (`make flash-bench`): 20,000 rounds of random and extreme numbers through
  both versions of all eleven routines, with no difference; and the X25519
  and ECDSA answers, computed through the assembly routines, equal the
  PC's.
- **The reference manual is wrong about one register layout.** Figures 4-5
  and 4-6 of the MCF52235 manual (rev. 7) show the upper 16 bits of
  accumulators 0 and 2 in the upper half of `ACCext01` and `ACCext23`. On
  the chip they are in the lower half, and those of accumulators 1 and 3
  in the upper. The benchmark firmware records what the chip does.
- **QEMU cannot check it.** `qemu-m68k` 11.2 gives other products for the
  same instructions (it takes the operands as signed in the mode that the
  manual and the chip treat as unsigned).
- **Nothing else may use the EMAC without saving it.** The routines leave
  the accumulators and the mode register as they are. The firmware has no
  interrupt handlers and no other EMAC code; anything added must save and
  restore them.
- **What is left:** of the 358 ms, about 290 are the two public-key
  operations (X25519 98, the signature 189). Further gains would have to
  come from the methods and not the arithmetic: a table of multiples of
  the base point for the signature, or a faster inversion. Neither has
  been tried.

### Fuzzing

`make fuzz-tls` runs clang's libFuzzer on the TLS server for five minutes
on every processor (`FUZZ_SECONDS`, `FUZZ_JOBS` to change that). The fuzzer
watches which code each input reaches and keeps and varies the inputs that
reach something new, so it works its way into code that random bytes never
get to.

- **The harness** (`tests/fuzz_tls.c`) is a small TCP client that knows
  the server's secrets: it includes `tls.c` and reads the connection's
  keys. So the fuzzer's bytes are not only thrown at the port; they are
  also put inside correctly encrypted records, of any content type, and
  reach the code behind the encryption (the Finished check, key updates,
  alerts, and the web server's request parser), where a stranger's bytes
  never arrive. An input is a script: start at a new connection, at the
  point where the client's Finished is awaited, or with the connection
  open; then send bytes as they are, or inside a record, or the right
  ClientHello or Finished; let time pass; close.
- **What stops a run**, besides the sanitizers: the connection becoming
  open without the right Finished having been sent, or the web handler
  being called on a connection that is not open (either would be a way
  past the handshake); and any of the lengths and positions the code keeps
  about its buffers leaving its buffer (the sanitizers do not see one
  field of a structure overflowing into the next).
- **Result (2026-12-24):** 1.92 million executions, no failure. Measured
  afterwards with a coverage build: the kept inputs execute 91.5 % of the
  lines of `tls.c` (82 % of its branches), 93 % of `crypto.c`, 70 % of
  `http.c`.
- **What that does not show.** Ten minutes is short; fuzzing campaigns
  run for days. The harness has one connection per input, so nothing that
  needs two clients is reached. It finds crashes, overruns and the two
  logic faults it checks for; it cannot find a weakness in the
  cryptography or a wrong answer that breaks no rule it knows.
- **A fault in the tool, not the stack:** libFuzzer's `-fork` mode crashes
  in its own code after a few seconds with clang 23.1, so the target uses
  `-jobs`/`-workers` instead.

### Randomness

TLS needs numbers nobody can predict, new ones at every start. The stored
seed alone cannot give that: it is the same at every start, and until
network traffic had arrived there was nothing to tell one start from the
next. Since 2026-12-24 the firmware gathers electrical noise before it
starts the network.

- **The source** (`port/m52233/adc_noise.c`): the 12-bit analogue-to-digital
  converter, scanning its eight inputs AN0 to AN7 as they are. No
  converter gives the same number twice for the same voltage; the lowest
  bits flicker. Every reading is hashed (SHA-256), so it does not matter
  which bits of which input carry the noise.
- **How much:** 512 scans at start (about 50 ms) for the TLS generator, 64
  more for the stack's own secrets (TCP sequence numbers, SYN cookies,
  ports), and 8 scans every second after that.
- **Measured on the M52233DEMO** (two runs of 600 scans, the first 100
  left out because the inputs were still settling):

  | Inputs | Step from one reading to the next | Most common step |
  |---|---|---|
  | AN1, AN2, AN3, AN7 | spread of 46 to 56 counts | 2 to 4 % of the steps |
  | AN0, AN4, AN5, AN6 | spread of 1 to 2 counts | "no change", 32 to 46 % of the steps |

  A step is only weakly related to the step before it (correlation -0.1 to
  -0.2 on the lively inputs, -0.4 to -0.6 on the quiet ones) and steps of
  different inputs hardly at all (0.17 at most). Part of the large
  movement on the lively inputs may be interference from the board and
  not noise, and that cannot be told apart with 600 scans, so it is not
  relied on: counting no more than one bit for a whole scan of eight
  readings, 512 scans give 512 bits, twice what a 256-bit key needs.
- **Shown to work:** over three starts, read with the debugger, the
  generator was in the same state every time before the noise was
  gathered, and in a different state every time after it, before the
  network had started. The board HTTPS test
  (`board_tls_test.py`) passes with this firmware, and the status reports
  about 3,000 of 4,088 readings changing at start.
- **A check at every start:** of the 4,088 reading-to-reading comparisons
  about 3,000 differ. If fewer than one in eight do, or the converter does
  not answer, the status page says `"noise_source": "analogue converter,
  QUIET"`. The generators then work as they did before this was added.
- **What this is not.** It is a measurement on one board at room
  temperature, not an entropy assessment of the kind standards ask for
  (a million samples and a battery of tests), and nobody has reviewed it.
- **The proper way to build a noise source** is a reverse-biased diode or
  transistor junction in avalanche breakdown, amplified: that is what
  hardware random number generators use, and its noise is far stronger
  than a converter's flicker. A board designed for this would have one. Its
  output can go to any of the AN inputs: the firmware hashes all eight, so
  it is used without a change to the code, and the survey in the benchmark
  firmware (`make flash-bench`, which records 600 raw scans) shows what it
  adds.
- **Not done: a seed that is rewritten in flash at every start.** It would
  guarantee that no two starts are alike even if the noise failed. The
  firmware would have to program its own flash, and the manual warns that
  a wrong clock setting for that "can destroy the flash memory"; the right
  setting for this firmware could not be established with certainty, so it
  was left out.

## MQTT client

```c
static void on_event(struct net *n, int connected) {
    if (connected) mqtt_subscribe(n, "device/led", 1);
}
static void on_message(struct net *n, const char *topic, const uint8_t *payload, uint16_t len) { ... }

static const struct mqtt_config config = {
    .host = "192.168.1.10", .client_id = "device", .keepalive_s = 30,
};
mqtt_start(&net, &config, on_event, on_message);
...
mqtt_publish(&net, "device/temperature", "21.5", 4, 0, 0);
```

- **It stays connected by itself.** When the broker cannot be reached or the
  connection is lost, it tries again after 1, 2, 4 ... seconds, at most a
  minute. The broker may be given by name; the name is looked up at every
  attempt. Subscriptions do not survive a reconnection (every connection
  starts clean): make them in the callback, as above.
- **Publishing:** QoS 0 (sent once; up to about 1400 bytes) or QoS 1
  (confirmed by the broker; a copy is kept until then and sent again after a
  reconnection; it must fit in `NET_MQTT_TX_MAX`, 256 bytes, and only one
  can be unconfirmed at a time). `mqtt_publish()` returns -1 if it cannot
  take the message now.
- **Receiving:** messages on subscribed topics come through the callback,
  QoS 0 or 1. Messages longer than `NET_MQTT_RX_MAX` (256 bytes, topic
  included) are skipped and counted.
- **Log-in:** client id, optional user name and password, optional last
  will. A refused log-in is tried again like any other failure; the
  broker's reason is in `net.mqtt.refusal`.
- **Keep-alive:** a ping when nothing was sent for half the keep-alive time;
  a ping unanswered for 10 seconds ends the connection.
- **A packet goes out in one TCP segment** (`tcp_queue()` and `tcp_flush()`
  were added to the TCP interface for that).
- **What the broker sends is not trusted:** every length is checked, and
  anything a broker may not send ends the connection, which is then set up
  afresh.
- **Not implemented:** QoS 2, persistent sessions, several unconfirmed QoS 1
  messages, MQTT 5, TLS.

Two changes in the TCP layer came with the HTTP server, because an HTTP
server is the side that closes first:

- **A closed connection is reported at once.** `TCP_EV_CLOSED` now comes when
  both sides have closed, not two seconds later when the socket's lingering
  time is over; and a socket that is only lingering is taken for a new
  connection when no other is free. Before, three sockets could serve only
  about one request a second.
- **A reset reaches a peer whose window is closed.** When the stack drops a
  connection it now sends the reset at both sequence numbers the peer may be
  expecting. Before, a client that had stopped reading could miss it.

## Test results (2026-12-22)

On the PC:

| Test | Result |
|---|---|
| `make test`, link layer to UDP (`test_net`) | 492 checks, 0 failures; 80,000 malformed frames with no sanitizer report |
| `make test`, TCP (`test_tcp`) | 275 checks, 0 failures; 300,000 hostile segments against an open connection with no fault |
| `make test`, idle timeout (`test_tcp_idle`) | 13 checks, 0 failures |
| `make test`, DHCP against a simulated server (`test_dhcp`) | 254 checks, 0 failures; 300,000 damaged replies and 100,000 of pure noise with no fault |
| `make test`, DNS against a simulated name server (`test_dns`) | 23,844 checks, 0 failures (most are per-iteration checks); 300,000 damaged answers and 100,000 datagrams of noise with no fault; 14 kinds of forged answer ignored |
| `make test`, HTTP between two instances of the stack (`test_http`) | 642 checks, 0 failures; password: 33 kinds of wrong or malformed credentials refused, guessing slowed down as designed, 20,000 random credentials never let in; a client outside the subnet reset; 39 kinds of bad request refused with the right status; 21 `Host` values and 15 `Host`/`Origin` pairs accepted or refused as they should be; stalled clients timed out; 60,000 damaged requests, every one answered with a well-formed response or dropped cleanly |
| `make interop`, HTTP with curl | Pages, HEAD, a 100 kB download (checksum matches), a query, POST, and 404, 405 and 501 all as they should be; a foreign `Host` and a cross-site POST refused with 403 |
| `make interop`, HTTP with Python clients | 300 requests in a row; 12 clients at once fetching 100 kB each, all intact; a request followed by a half-close answered; an unfinished request answered with 408 after 5.0 s; a TLS handshake on the port answered with an error |
| `make interop`, HTTP with a password | curl: 401 without, 200 with, 401 for a wrong one, 429 for the right one straight after a wrong one and 200 a second later; a browser-style challenge and log-in works; of 20 wrong guesses in 0.01 s one was looked at |
| `make interop`, a client on another network | Ping answered (so the route works); the web connection reset |
| `make test`, MQTT against a scripted broker (`test_mqtt`) | 0 failures; the log-in checked byte for byte; QoS 0 and 1 both ways; keep-alive; reconnection with growing pauses; 23 kinds of packet a broker may not send, each ending the connection; 150,000 damaged or random streams from the broker with no fault |
| `make interop-mqtt`, over Linux's TCP against the test broker `tests/mqtt_broker.py` | Connects when the broker appears; logs in as configured; subscribes; publishes each second; 300 messages in a burst answered in order; a message too long skipped; back 1.0 s after the connection was cut and 3.0 s after the broker returned; last will published; wrong password refused and retried, right one accepted; broker found by name through dnsmasq |
| `make test-crypto`: the cryptography against OpenSSL 4.1.1 and Python | 1,218 checks, 0 failures: SHA-256, HMAC and HKDF against Python; ChaCha20, Poly1305 and X25519 against OpenSSL; P-256 public keys against OpenSSL and, for values near the ends of the range, Python integers; every ECDSA signature accepted by OpenSSL, rejected with one bit changed, and equal to RFC 6979 done in Python; four test vectors from the RFCs |
| `make interop-tls`: HTTPS against OpenSSL `s_client`, curl and Python `ssl` | Certificate verified by all three; pages, a 100 kB download, POST; 200 requests on one kept connection; the web password, asked and answered on one connection; a second client turned away while one is connected |
| `make test-wycheproof`: the Project Wycheproof vectors (2026-12-24) | 1,350 checks, 0 failures. X25519: all 518 vectors (264 valid, 254 "acceptable", among them points of low order and on the twist; the 31 with an all-zero result are refused). ChaCha20-Poly1305: 256 valid vectors sealed and opened, 60 invalid ones refused (9 use a nonce length the functions cannot take). HMAC-SHA-256: 66 tags reproduced, 108 wrong ones differ. HKDF-SHA-256: 83 outputs reproduced. **One fault found and fixed:** HKDF gave output for lengths above 255 hashes, where it must refuse (nothing in the stack asks for more than 64 bytes). Wycheproof's ECDSA vectors are signatures to verify; the stack only signs, so they do not apply |
| `make fuzz-tls`: coverage-guided fuzzing of the TLS server (2026-12-24, clang 23 libFuzzer with the address and undefined-behaviour sanitizers) | 1.92 million executions in 10 minutes on 20 processors: no failure. The inputs the fuzzer kept reach 91.5 % of the lines and 82 % of the branches of `tls.c`, and 70 % of the lines of `http.c` behind it. See "Fuzzing" in the TLS section for what the harness does and what it cannot show |
| `make interop-tls`: unfinished handshakes are throttled (2026-12-24) | After one unfinished handshake the same address is turned away at once and served a second later; after two in a row the wait is two seconds; a completed handshake clears the record; with failures from five addresses (four are remembered) an address not seen before waits as well; the stack counted the three connections it made wait. The fuzzer ran another 555,000 executions over the changed code with no failure |
| `make interop-tls`: what must be refused | TLS 1.2 client: "protocol version" alert; clients without ChaCha20-Poly1305, X25519 or ECDSA: "handshake failure"; plain HTTP or random bytes on the port: alert; 400 damaged ClientHellos: only alerts, silence or a normal answer; a changed byte in ciphertext or tag, and a replayed record: "bad record MAC"; an oversized record: "record overflow"; no sanitizer report throughout |
| `make interop-mqtt`, against mosquitto 2.1.2 | Status messages arrive; the retained announcement is there; commands sent with QoS 0 and 1 are answered, also with QoS 1; mosquitto publishes the last will when the client dies |
| `make interop-dhcp`, DNS against dnsmasq 2.93 | Name server taken from DHCP; a host, an alias, a missing name, a name with only an IPv6 address and a written-out address all resolved as they should; repeats answered from the cache (the server saw four queries for seven look-ups) |
| `make interop-dhcp`, DHCP against dnsmasq 2.93 | Address, mask, router, name server and lease taken as given; fallback address in use before the server started and gone afterwards; ping, UDP and TCP on the leased address; lease renewed after 60 s; no refusals in the server's log |
| TCP echo between two stacks over a line with up to 30% loss, duplicates and reordering | 50 kB intact in every one of 26 runs |
| `make interop`: ping (default size, 1472 bytes, flood of 500) | No loss |
| `make interop`: UDP echo, 308 datagrams; TCP echo, 10 sizes, a 300 kB stream, 40 connections; closed ports | All intact; closed ports refused |

On the board, over a cable to a PC (100 Mbit/s full duplex):

| Test | Result |
|---|---|
| 1,000 pings 5 ms apart; 1472-byte pings | No loss |
| UDP echo, 308 datagrams of 0 to 1472 bytes | None lost, none wrong |
| TCP echo: 10 sizes, a 200 kB stream, 40 short connections | All intact; about 750 kB/s each way |
| 20 clients connecting at once (the board has 3 sockets) | All 20 served, in 2.7 s |
| 100 datagrams to closed ports at once | 8 to 10 error replies came back (the limit is 10 a second) |
| Three connections left silent | Reset after the 60 s idle timeout; a waiting client then got in |
| DHCP with no server on the cable | Three requests sent in 18 s; fixed address in use 11.8 s after reset (2 s for the link, 10 s of waiting); all the tests above pass again on it |
| DHCP server (dnsmasq 2.93, two-minute leases) started on the PC while the board was on its fixed address | Board took 192.168.50.123 within 16 s and stopped answering on the fixed address; the server recorded its MAC and the host name "coldfire" |
| `board_test.py --idle` on the leased address | All passed |
| Lease renewal on the board | Renewed 4 times in 260 s (every 55 to 60 s, as the server asked); address kept throughout |
| Name look-up on the board (dnsmasq as DHCP and name server on the cable; with the demonstration look-up the firmware had at the time, since removed) | After its lease the board asked the name server DHCP had named for `coldfire-test.lan` and got 10.20.30.40 in 1 ms; one query sent, one answered; answer in the cache; board tests pass on the leased address |
| Web server on the board (`board_test.py`) | Status page (984 bytes) and HEAD correct; JSON status parses; LED switched on and off by POST; 15 refusals as they should be, among them a foreign `Host` and a cross-site POST (which left the LED alone); 200 requests in a row in 0.4 s; 12 clients at once all served (3 sockets) in 2.5 s on that day (on 2026-12-23 repeated runs served between 6 and 12 of the 12, see below); unfinished request answered with 408 after 5.0 s; still serving afterwards |
| Web password on the board (`board_test.py --password ...`) | 401 without it, also for a POST (LED untouched); 200 with it; 401 for a wrong one; 429 for the right one straight after; 200 a second later; all other web checks pass with it |
| MQTT on the board (built with `MQTT_BROKER=192.168.50.1`), `board_mqtt_test.py` with the test broker on the PC | Connected 3 s after the broker started; log-in, subscription, retained announcement and status as they should be; status every 10.0 s; LED switched four times by QoS 1 messages, each confirmed, the status and the web server agreeing; other payloads ignored; still answering after 101 commands in a burst; back 1.0 s after the connection was cut and 2.0 s after the broker returned |
| MQTT on the board, against mosquitto 2.1.2 on the PC | Status through mosquitto; retained announcement `1`; LED switched four times with `mosquitto_pub`, status and web server agreeing; the whole of `board_test.py` passes while MQTT is connected; nothing objected to in mosquitto's log |
| MQTT on the board with the PC's firewall closed | Four connection attempts in 40 s with no answer; the client kept retrying with growing pauses and the rest of the firmware ran normally |
| Cryptography on the board (`make flash-bench`) | Every answer equal to the PC's (the chip is big-endian); timings in the "TLS" section; stack used from `main()`: X25519 1.1 kB, a signature 2.1 kB in one go (in the firmware both are done in small steps) |
| HTTPS on the board (`make firmware TLS=1`, `board_tls_test.py`, 2026-12-23) | TLS 1.3 handshake with the certificate verified by Python and by curl: 3.3 s (3,244 ms on the board's clock) with the arithmetic in C, 0.6 s (569 ms) with the EMAC multiplication, 0.45 s (450 ms) with the additions and subtractions in assembly as well, 0.36 s (358 ms) with the squaring routine and the P-256 reduction, each passing the whole test; with the throttling added, the board turns its own tester away after the TLS 1.2 attempt and counts it; 100 pings during a handshake: none lost, average 4 ms, slowest 22 ms in C, average 1 ms, slowest 44 ms with the EMAC; 100 requests on one connection in 0.9 s; LED switched; cross-site POST and foreign `Host` refused; password over HTTPS (401, 401, 429, 200 on one connection); a second client turned away without disturbing the first; a TLS 1.2 client refused; a client without the certificate refuses the board; no plain HTTP port; a request with a browser's headers (734 bytes) answered; stack used 1,560 bytes of the 7,676 between the variables and the top of RAM |
| Many clients in the same instant, on the board (2026-12-23) | Of 12 clients connecting at once, between 6 and 12 were served in nine runs; the others gave up after 5 s or were told 408. No wrong answer in any run, and the board served normally straight afterwards. Believed cause, reproduced on the PC build by dropping a quarter of the received frames but not confirmed on the board itself: the Ethernet driver has room for four received frames, a burst overflows it, and a Linux client whose request was lost repeats it only after 3 s. `board_test.py` now accepts 6 or more served and no wrong answers |
| DHCP server stopped | Board kept the address until the lease ran out (18:35:23), then stopped answering on it; fixed address in use 10 s later; board tests pass on it |

Not tested: HTTPS, like plain HTTP, in a real browser (requests were made
with curl and Python, one of them carrying a browser's request headers; a
browser also opens several connections at once, and the HTTPS firmware
serves one at a time); HTTPS on the board for hours or under hostile input
(that ran on the PC build); whether the cryptography really takes the same time for all secret
values, on the PC or the board; MQTT with a password against mosquitto (the password test ran
against the test broker), a broker on another network or on the internet,
and on the board the keep-alive ping (its status messages keep the
connection busy) and the last will (that needs the board to vanish); on the
board, a client from another subnet (that rule is tested
on the PC build; the board's only neighbour is on its subnet); on the
board, a response longer than one segment (its largest
page is 984 bytes; long responses are tested on the PC build), and the page
in a real browser (it was fetched with Python only); on the board, a name
that does not exist, an alias, or a name
server that does not answer (PC build only); a name server on the internet
or one that answers slowly; a
renewal refused by a real server (simulated server only); a network with
more than one DHCP server or with a relay; a connection opened
from the board (`tcp_connect`) against a real peer; a real connection flood
on the board (it needs raw packets, so it was run on the PC build only);
10 Mbit/s and half-duplex links.

## Security

Nobody can promise that a network stack cannot be broken into. What was done
is to remove the known ways in, and to test each defence.

| Attack | Defence | Tested |
|---|---|---|
| Malformed or truncated packets, to crash it or overrun memory | Every length is checked before use; no dynamic memory | 380,000 malformed frames and segments under address and undefined-behaviour sanitizers |
| Connection flood (SYN flood) | SYN cookies: a connection request is answered without keeping anything; a socket is taken only when the client proves it received the answer | 200 forged requests cost no sockets; a real client gets in during the flood |
| Forged resets, to cut a connection | A reset is obeyed only at exactly the expected sequence number (RFC 5961) | Yes |
| Forged data injected into a connection | Sequence number must be in the window and the acknowledgement plausible (RFC 5961); initial sequence numbers come from a keyed hash (RFC 6528), so they cannot be guessed | Yes |
| Acknowledgement storm between two ends | Out-of-window empty segments are answered at most every 200 ms | Found by the lossy-line test, then fixed |
| Using the board to bounce traffic at a victim | ICMP errors and TCP resets limited to 10 a second; broadcast pings not answered; the UDP echo service ignores well-known source ports | Yes, also on the board |
| Occupying all sockets by connecting and going silent | Idle timeout (60 s in the firmware) | Yes, also on the board |
| Malformed, oversized or never-ending HTTP requests | Fixed buffers with every length checked; 400, 413, 431 or 408; time limits on the request, on the response and on the whole exchange | 60,000 damaged requests under sanitizers; time-outs also on the board |
| A web page elsewhere using a visitor's browser against the device (DNS rebinding, cross-site POST, framing) | `Host` and `Origin` checked, framing forbidden | Yes, also on the board |
| Other devices on the network using the web server | User name and password on every request | Yes, also on the board |
| Guessing the password | Each wrong guess makes the address wait, doubling up to about a minute; many addresses gain nothing | Yes; the first step also on the board |
| Reaching the web server from the internet through a forwarded port | Connections from outside the device's subnet are reset | PC build only |
| A broker (or someone posing as one) sending malformed MQTT | Every length checked; what a broker may not send ends the connection | 150,000 damaged streams under sanitizers |
| Fragment, option and same-source-as-destination tricks | Fragments are dropped, options ignored, packets from our own or a broadcast address dropped | Yes |

What it does not protect against:

- **Anyone on the same network segment.** ARP has no authentication, so a
  neighbour can redirect the board's traffic to itself, and can see it.
- **Anyone who can see the traffic.** There is no encryption and no
  authentication. Such an attacker can read, reset and forge connections.
  That is true of plain TCP on any stack.
- **Sheer volume.** Enough traffic saturates the link or the processor, and
  three real, active connections use all three sockets.
- **A rogue DHCP server.** DHCP has no authentication: whoever answers
  first on the network decides the board's address, router and name server.
  The client only checks that a reply matches its own request (an
  unpredictable transaction number and its MAC address), which stops
  forgeries from outside the network segment, not from a machine on it.
- **Anyone who can see the web traffic, unless HTTPS is used.** Over plain
  HTTP the password and the pages can be read by a machine on the path, and
  on a shared network a neighbour can put itself on the path (see the first
  point). The firmware can be built to serve HTTPS instead (`TLS=1`), which
  encrypts both.
- **The TLS is home-made.** See the warning in the "TLS" section: unreviewed
  cryptography and protocol code, random numbers from a home-made noise source,
  timing behaviour unmeasured. It raises the bar from "anyone who can
  capture packets" to "someone prepared to attack the implementation"; it
  is not what a bank would call encryption. If the device is ever to be
  reached from outside a trusted network, put it behind something that
  does TLS with established software.
- **HTTPS can still be kept busy, but not cheaply by one address.** There
  is one connection at a time and a handshake costs the board a third of
  a second. An address that leaves handshakes unfinished is made to wait,
  longer each time (see the TLS section), so one device hammering the
  port gets nowhere. What remains: a device that completes its handshakes
  and holds the one connection; a device that can use many addresses on
  the network slows everybody down to one attempt a second; and somebody
  who can use another device's address can give that address a bad record.
- **A web server built without a password** is open to every device on
  its subnet.
- **MQTT is as trustworthy as the broker and the network.** Nothing is
  encrypted: the MQTT password and every message can be read on the way,
  and the broker is whoever answers at the configured address. Anybody who
  may publish on the board's LED topic at the broker switches the LED; who
  that is, is the broker's business (its accounts and access rules), not
  something the board can check.
- **A neighbour faking its address.** "Local clients only" looks at the
  address a connection comes from. That cannot be faked from the internet
  (the answers would not come back), but it is no defence against a machine
  on the local network.
- **The web server can be kept busy.** A device on the network that opens
  connections and stalls can occupy all three sockets for up to five
  seconds at a time, again and again; the time limits bound that, they do
  not prevent it.
- **Forged DNS answers from a machine that sees the query.** Plain DNS has
  no authentication. The query number and port keep out forgeries from
  machines that cannot see the query; anyone on the path, and the name
  server itself, can answer what they like.
- **Randomness without a hardware generator.** The stack's secret key and
  the TLS generator get electrical noise from the analogue converter at
  every start and every second after, besides the arrival times of frames
  measured to 33 ns (see "Randomness" in the TLS section). That is a
  measured but unreviewed noise source, not a hardware random number
  generator. Until 2026-12-24 there was none: before traffic arrived, the
  stack's key depended only on the MAC address and the TLS generator only
  on its stored seed.
- **Physical access.** The debug port is open, so the flash can be read and
  rewritten. The chip can be locked, but that gets in the way of development.
- **The services themselves.** The echo services answer anybody; they are a
  demonstration.

Also: the keyed hash is built like HalfSipHash-2-4 from memory and was not
checked against its published test vectors, and none of this has had an
independent review.

## The firmware

- **Address:** asked of a DHCP server when the link comes up. If none has
  answered after 10 seconds it uses 192.168.50.2/24, gateway 192.168.50.1,
  and keeps asking; a lease, when it comes, replaces that. MAC
  02:CF:52:23:30:01. All in `port/m52233/main.c`. `g_main` and `g_net.dhcp`
  show the state in a debugger.
- **Nothing sent unasked:** beyond what an address needs (DHCP, ARP) the
  firmware sends nothing of its own accord. It looks no names up and opens
  no connections; the DNS resolver is in the stack for applications to use.
  (An earlier version looked a name up after each DHCP lease, as a
  demonstration; that was taken out.)
- **MQTT only if asked for at build time:** `make firmware
  MQTT_BROKER=<address or name>` (optionally `MQTT_ID=`, `MQTT_USER=`,
  `MQTT_PASSWORD=`; in `local.mk` if it is to stay). The firmware then
  connects to that broker and nowhere else, publishes the status as JSON on
  `m52233demo/status` every ten seconds and when the LED changes, keeps
  `m52233demo/online` at `1` (the broker sets it to `0` if the board
  vanishes), and switches LED 3 on a `1` or `0` received on
  `m52233demo/led`. Without `MQTT_BROKER` the firmware contains no MQTT
  code and no code that opens connections.- **Services:** ping, UDP echo on port 7, TCP echo on port 7, and a web
  server on port 80: a status page at `/` that refreshes itself, the same
  figures as JSON at `/api/status`, and `POST /api/led` with `on=0` or
  `on=1` to switch LED 3. It serves only clients on the board's subnet.
- **Web password:** given when building, not in the sources:
  `make firmware WEB_PASSWORD=...` (user name `admin` unless `WEB_USER=...`),
  or a file `local.mk` with `WEB_PASSWORD = ...`, which git ignores. Without
  one the build says so and the web server has no password. The password is
  stored readable in the flash.
- **LEDs:** 0 blinks while the main loop runs, 1 shows the link, 2 toggles
  on every frame received or sent, 3 is switched from the web page.
- **Polled, no interrupts.** Time comes from PIT0 read as a free-running
  counter.
- **HTTPS only if asked for at build time:** `make tls-identity` once, then
  `make firmware TLS=1` (in `local.mk` if it is to stay). The web server is
  then on port 443 with TLS and there is no plain port 80. The status shows
  how deep the stack has been (`stack_used`), which is measured by filling
  it with a pattern at start-up.
- **Ethernet controller reset:** the driver waits a millisecond after
  resetting the controller before touching it again. Without the wait the
  HTTPS build took an illegal-instruction exception a few instructions
  later on every start and never brought the link up, while the plain
  build, with the same driver code laid out at other addresses, had always
  worked. The wait cured it; why touching the controller during its reset
  ends in that exception was not established.
- **Size:** 28.0 kB of flash, 25.3 kB of the 32 kB RAM (with MQTT built
  in: about 6 kB and 1 kB more; with HTTPS: 54.8 kB and 25.1 kB, leaving
  7.6 kB for the call stack and anything else, of which 1.6 kB was seen in
  use) (three TCP
  connections, three HTTP requests at once), plus 2 kB reserved for the
  stack. The build writes each function's stack frame size to
  `build/*.su`; the deepest path, a web request answered from inside the
  receive path, adds up to roughly 1 kB.
- **Flash configuration field:** `startup.S` places explicit zero words at
  0x400 to 0x417 and code after them. Never let code occupy that range: the
  value 0x4AC8 at 0x416 secures the chip and disables the debug port.
- **No toolchain libraries:** for `-mcpu=52235` the linker picks the plain
  68000 builds of newlib and libgcc. newlib's `memset` uses DBRA, which is an
  illegal instruction on ColdFire. `libc_min.c` supplies the four routines
  needed and the firmware links with `-nostdlib`.

Checked on the board through the debugger: the PLL locks and the timer keeps
correct time (5002 ms counted over 5 s, so the system clock is 60 MHz); the
PHY answers on its management interface (ID 0x002C, 0x1811); the main loop
runs about 109,000 times a second.

Over a cable to a PC port (Realtek, auto-negotiating), auto-negotiation
completes and both ends report 100 Mbit/s full duplex. The firmware announces
its address when it gets one. With no DHCP server on the cable, the PC port
needs an address on the fallback subnet, for example 192.168.50.1/24.

Variables worth reading with GDB while it runs: `g_board`, `g_fec`,
`g_main`, `g_net.stats`, and after a crash `g_fault_frame` and `g_fault_pc`.

## Bringing the board up from a PC

For a board connected by a cable straight to a spare Ethernet port of a
Linux PC with NetworkManager. `PORT` stands for that port's name (`ip -br
link` lists them), `PASSWORD` for the web password the firmware was built
with. None of this needs root.

1. **Plug in and power up.** Connect the cable, then power the board.
2. **Give the PC's port an address on the board's fallback subnet.** With
   `save no` the setting is gone at the next reboot; leave that out to keep
   it.

   ```
   nmcli connection add save no type ethernet ifname PORT con-name coldfire-board \
     ipv4.method manual ipv4.addresses 192.168.50.1/24 ipv4.never-default yes ipv6.method disabled
   nmcli connection up coldfire-board
   ```

3. **Check the address is there.** `ip -br -4 addr show PORT` should show
   `192.168.50.1/24`.
4. **Wait about 15 seconds, then ping the board.** It asks for an address by
   DHCP first and falls back to 192.168.50.2 when nobody answers.

   ```
   ping -c 3 192.168.50.2
   ```

5. **Open the status page:** `http://192.168.50.2/` in a browser, user
   `admin`. From a terminal:

   ```
   curl -u admin:PASSWORD http://192.168.50.2/api/status
   ```

6. **Optionally run the board test** (about 20 seconds; it ends with
   `RESULT: all passed`):

   ```
   WEB_PASSWORD=PASSWORD python3 tests/board_test.py 192.168.50.2
   ```

When done, `nmcli connection delete coldfire-board` removes the address
again.

- **No ping reply:** wait a few seconds more. When the board is reset the
  link drops, NetworkManager takes the port's address away for a moment, and
  both come back by themselves.
- **A firewall on the PC** does not get in the way of any of the above,
  which are all connections from the PC to the board. It does matter when
  the board has to reach the PC: a DHCP or DNS server (UDP 67 and 53) or an
  MQTT broker (TCP 1883) running there needs those ports let in on that
  network port.

