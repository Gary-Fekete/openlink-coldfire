#!/usr/bin/env python3
"""Exercise the firmware on a real board over the network.

usage: python3 tests/board_test.py <board-address> [--idle]

Tests ping, the UDP and TCP echo services (port 7), closed ports, many
clients at once and the limit on error replies. With --idle it also checks
that silent connections are reset after the firmware's 60 s idle timeout
(takes about 70 s). Needs no root. Exit status 0 if everything passed.
"""
import os
import select
import socket
import subprocess
import sys
import time


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    host = sys.argv[1]
    idle = "--idle" in sys.argv[2:]
    bad = 0

    # ---- ping
    out = subprocess.run(["ping", "-c", "1000", "-i", "0.005", "-W", "1", "-q", host],
                         capture_output=True, text=True).stdout
    line = [l for l in out.splitlines() if "packets transmitted" in l]
    print("ping, 1000 packets 5 ms apart:", line[0] if line else "no result")
    if not line or " 0% packet loss" not in line[0]:
        bad += 1
    out = subprocess.run(["ping", "-c", "3", "-i", "0.2", "-W", "1", "-s", "1472", "-M", "do", "-q", host],
                         capture_output=True, text=True).stdout
    line = [l for l in out.splitlines() if "packets transmitted" in l]
    print("ping, 1472-byte payload:", line[0] if line else "no result")
    if not line or " 0% packet loss" not in line[0]:
        bad += 1

    # ---- UDP echo
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.settimeout(1.0)
    lost = wrong = 0
    sizes = [0, 1, 2, 17, 512, 1000, 1471, 1472] + [1 + i * 4 for i in range(300)]
    for n in sizes:
        data = os.urandom(n)
        s.sendto(data, (host, 7))
        try:
            back, addr = s.recvfrom(4096)
            if back != data or addr != (host, 7):
                wrong += 1
        except socket.timeout:
            lost += 1
    print("UDP echo: %d datagrams, %d lost, %d wrong" % (len(sizes), lost, wrong))
    bad += lost + wrong
    time.sleep(1.2)     # let the error-reply allowance refill

    c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    c.settimeout(1.0)
    c.connect((host, 9999))
    c.send(b"x")
    try:
        c.recv(100)
        print("UDP closed port: unexpected data")
        bad += 1
    except ConnectionRefusedError:
        print("UDP closed port: refused, as it should be")
    except socket.timeout:
        print("UDP closed port: no ICMP came back")
        bad += 1

    # ---- TCP echo
    def echo(data, chunk):
        t = socket.create_connection((host, 7), timeout=5)
        t.setblocking(False)
        got = bytearray()
        sent = 0
        done = False
        try:
            while True:
                r, w, _ = select.select([t], [] if done else [t], [], 5)
                if not r and not w:
                    break
                if w:
                    sent += t.send(data[sent:sent + chunk])
                    if sent == len(data):
                        t.shutdown(socket.SHUT_WR)
                        done = True
                if r:
                    b = t.recv(65536)
                    if not b:
                        break
                    got += b
        finally:
            t.close()
        return bytes(got)

    problems = 0
    for n in [1, 2, 100, 536, 1000, 1024, 1025, 1460, 1461, 3000]:
        d = os.urandom(n)
        if echo(d, 700) != d:
            problems += 1
    print("TCP echo: 10 sizes, %d problems" % problems)
    bad += problems

    big = os.urandom(200000)
    t0 = time.time()
    back = echo(big, 4096)
    dt = time.time() - t0
    if back == big:
        print("TCP 200 kB stream echoed intact in %.1f s (%.0f kB/s each way)" % (dt, 200 / dt))
    else:
        print("TCP 200 kB stream: got %d bytes back, %s" % (len(back), "a correct prefix" if big.startswith(back) else "CORRUPT"))
        bad += 1

    problems = 0
    for i in range(40):
        d = os.urandom(50 + i)
        if echo(d, 64) != d:
            problems += 1
    print("TCP: 40 short connections, %d problems" % problems)
    bad += problems

    c = socket.socket()
    c.settimeout(2)
    try:
        c.connect((host, 9999))
        print("TCP closed port: connected?!")
        bad += 1
    except ConnectionRefusedError:
        print("TCP closed port: refused, as it should be")
    except Exception as e:
        print("TCP closed port:", type(e).__name__)
        bad += 1

    # ---- many clients at once (the board has three sockets)
    t0 = time.time()
    conns = []
    for i in range(20):
        c = socket.socket()
        c.setblocking(False)
        try:
            c.connect((host, 7))
        except BlockingIOError:
            pass
        conns.append({"s": c, "out": os.urandom(200), "sent": False, "got": bytearray(), "done": False})
    deadline = time.time() + 40
    while time.time() < deadline and not all(x["done"] for x in conns):
        live = [x for x in conns if not x["done"]]
        r, w, _ = select.select([x["s"] for x in live], [x["s"] for x in live if not x["sent"]], [], 1)
        for x in live:
            try:
                if x["s"] in w and not x["sent"]:
                    x["s"].send(x["out"])
                    x["sent"] = True
                if x["s"] in r:
                    x["got"] += x["s"].recv(4096)
                    if len(x["got"]) >= 200:
                        x["done"] = True
                        x["s"].close()
            except OSError:
                pass
    ok = sum(1 for x in conns if x["done"] and bytes(x["got"]) == x["out"])
    print("20 clients at once: %d served correctly in %.1f s" % (ok, time.time() - t0))
    if ok != 20:
        bad += 1
    for x in conns:
        if not x["done"]:
            x["s"].close()

    # ---- the limit on error replies
    time.sleep(1.2)
    socks = []
    for i in range(100):
        c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        c.setblocking(False)
        c.connect((host, 20000 + i))
        c.send(b"x")
        socks.append(c)
    time.sleep(0.5)
    refused = 0
    for c in socks:
        try:
            c.recv(10)
        except ConnectionRefusedError:
            refused += 1
        except BlockingIOError:
            pass
        c.close()
    print("100 datagrams to closed ports at once: %d error replies (the limit is 10 a second)" % refused)
    if not 1 <= refused <= 20:
        bad += 1

    # ---- silent connections are reset after the idle timeout
    if idle:
        held = [socket.create_connection((host, 7), timeout=3) for _ in range(3)]
        t0 = time.time()
        got_in = None
        while time.time() - t0 < 80:
            try:
                c = socket.create_connection((host, 7), timeout=2)
                c.sendall(b"hi")
                c.settimeout(2)
                if c.recv(10) == b"hi":
                    got_in = time.time() - t0
                c.close()
                if got_in is not None:
                    break
            except OSError:
                time.sleep(1)
        resets = 0
        for h in held:
            h.settimeout(1)
            try:
                h.recv(10)
            except ConnectionResetError:
                resets += 1
            except OSError:
                pass
            h.close()
        print("three silent connections: a new client got in after %s s; %d of 3 were reset by the board"
              % ("%.0f" % got_in if got_in is not None else "more than 80", resets))
        if got_in is None or resets != 3:
            bad += 1

    print("RESULT: %s" % ("all passed" if bad == 0 else "%d problem(s)" % bad))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
