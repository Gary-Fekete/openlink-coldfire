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
server answers.

## Layout

| Path | Contents |
|---|---|
| `stack/` | The stack, portable C11: `net_core.c` (Ethernet, checksum), `arp.c`, `ipv4.c` (IPv4 and ICMP), `udp.c`, `tcp.c`, `dhcp.c`. Interface in `net.h`, sizes in `net_config.h` |
| `port/m52233/` | The board: `startup.S`, `m52233.ld`, `board.c` (clock, timer, LEDs), `fec.c` (Ethernet driver), `libc_min.c`, `main.c` (demo) |
| `host/tap_main.c` | Runs the stack on a Linux TAP device |
| `tests/` | Unit tests `test_net.c`, `test_tcp.c`, `test_dhcp.c`; `interop.sh` (against Linux), `interop_dhcp.sh` (against dnsmasq); `board_test.py` (against a real board) |

## Building and testing

| Command | What it does | Needs |
|---|---|---|
| `make test` | Unit tests with address and undefined-behaviour sanitizers | gcc |
| `make interop` | Runs the stack on a TAP device in a private network namespace and exercises it with `ping` and Python sockets | gcc, no root |
| `make interop-dhcp` | The DHCP client against dnsmasq, the same way; about 80 s | gcc, dnsmasq, no root |
| `python3 tests/board_test.py <address> [--idle]` | Ping, UDP and TCP echo, many clients and the error-reply limit against a real board | a board on the network, no root |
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
- **Not there yet:** DNS, IPv6.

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

## Test results (2026-12-22)

On the PC:

| Test | Result |
|---|---|
| `make test`, link layer to UDP (`test_net`) | 492 checks, 0 failures; 80,000 malformed frames with no sanitizer report |
| `make test`, TCP (`test_tcp`) | 258 checks, 0 failures; 300,000 hostile segments against an open connection with no fault |
| `make test`, idle timeout (`test_tcp_idle`) | 13 checks, 0 failures |
| `make test`, DHCP against a simulated server (`test_dhcp`) | 254 checks, 0 failures; 300,000 damaged replies and 100,000 of pure noise with no fault |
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
| DHCP server stopped | Board kept the address until the lease ran out (18:35:23), then stopped answering on it; fixed address in use 10 s later; board tests pass on it |

Not tested: a renewal refused by a real server (simulated server only); a
network with more than one DHCP server or with a relay; a connection opened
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
- **Weak randomness at power-up.** The secret key is made from the arrival
  times of frames and of the link coming up, measured to 33 ns. No hardware
  random number generator is used. Before any traffic has arrived the key
  depends only on the MAC address.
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
- **Services:** ping, UDP echo on port 7, TCP echo on port 7.
- **LEDs:** 0 blinks while the main loop runs, 1 shows the link, 2 and 3
  toggle on received and transmitted frames.
- **Polled, no interrupts.** Time comes from PIT0 read as a free-running
  counter.
- **Size:** 17.5 kB of flash, 19.2 kB of the 32 kB RAM (three TCP connections).
  The largest twelve stack frames add up to 828 bytes of the 2 kB reserved.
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
