#!/usr/bin/env python3
"""Exercise the firmware on a real board over the network.

usage: python3 tests/board_test.py <board-address> [--idle] [--user NAME --password PASSWORD]

Tests ping, the UDP and TCP echo services (port 7), closed ports, many
clients at once, the limit on error replies and the web server (port 80:
the status page, the JSON status, the LED switch, refused requests, many
requests in a row and at once). With --idle it also checks
that silent connections are reset after the firmware's 60 s idle timeout
(takes about 70 s). If the firmware was built with a web password, give it
with --user and --password (or in the environment as WEB_USER and
WEB_PASSWORD); the password checks are then made as well. Needs no root.
Exit status 0 if everything passed.
"""
import base64
import http.client
import json
import os
import select
import socket
import subprocess
import sys
import threading
import time


def http_tests(host, user, password):
    """The firmware's web server. Returns the number of problems."""
    bad = 0
    login = {}
    if password is not None:
        login = {"Authorization": "Basic " + base64.b64encode(("%s:%s" % (user, password)).encode()).decode()}

    def request(method, path, body=None, headers=None, auth=True):
        c = http.client.HTTPConnection(host, 80, timeout=5)
        headers = dict(headers or {})
        if auth:
            headers.update(login)
        c.request(method, path, body=body, headers=headers)
        r = c.getresponse()
        data = r.read()
        c.close()
        return r, data

    def raw(data, timeout=10):
        # requests written out by hand: the log-in goes in after the first line
        if login and b"\r\n" in data:
            line, rest = data.split(b"\r\n", 1)
            data = line + b"\r\nAuthorization: " + login["Authorization"].encode() + b"\r\n" + rest
        s = socket.create_connection((host, 80), timeout=timeout)
        s.sendall(data)
        got = b""
        try:
            while True:
                b = s.recv(4096)
                if not b:
                    break
                got += b
        except OSError:
            pass
        s.close()
        return got

    # ---- the password, if the firmware has one
    r, data = request("GET", "/", auth=False)
    protected = r.status == 401
    if protected and password is None:
        print("HTTP: the web server asks for a password; give --user and --password to test it")
        return 1
    if not protected and password is not None:
        print("HTTP: a password was given but the web server does not ask for one")
        bad += 1
    if protected:
        challenge = r.getheader("WWW-Authenticate", "")
        wrong = {"Authorization": "Basic " + base64.b64encode(("%s:%s" % (user, password + "x")).encode()).decode()}
        steps = [
            ("no password", r.status, 401),
            ("browser is asked for one", challenge.startswith("Basic realm="), True),
            ("no password, POST", request("POST", "/api/led", body="on=1", auth=False)[0].status, 401),
            ("right password", request("GET", "/")[0].status, 200),
            ("wrong password", request("GET", "/", headers=wrong, auth=False)[0].status, 401),
            ("right password straight after a wrong one", request("GET", "/")[0].status, 429),
        ]
        time.sleep(1.3)
        steps.append(("right password a second later", request("GET", "/")[0].status, 200))
        r2, data2 = request("GET", "/api/status")
        steps.append(("LED untouched by the POST without password", json.loads(data2).get("led3") if r2.status == 200 else None, 0))
        wrong_steps = [x for x in steps if x[1] != x[2]]
        print("HTTP password: %d of %d as expected%s" % (len(steps) - len(wrong_steps), len(steps),
                                                         "" if not wrong_steps else "; wrong: %r" % wrong_steps))
        bad += len(wrong_steps)
    else:
        print("HTTP password: none set in this firmware")

    r, page = request("GET", "/")
    ok = (r.status == 200 and r.getheader("Content-Type", "").startswith("text/html")
          and int(r.getheader("Content-Length", "-1")) == len(page)
          and r.getheader("Connection") == "close" and b"<h1>M52233DEMO</h1>" in page
          and page.rstrip().endswith(b"</html>"))
    print("HTTP status page: %d, %d bytes, %s" % (r.status, len(page), "as expected" if ok else "NOT as expected"))
    bad += not ok

    r, data = request("HEAD", "/")
    ok = r.status == 200 and data == b"" and int(r.getheader("Content-Length", "-1")) == len(page)
    print("HTTP HEAD: %s" % ("headers only, same length" if ok else "NOT as expected"))
    bad += not ok

    r, data = request("GET", "/api/status")
    try:
        status = json.loads(data)
    except ValueError:
        status = None
    ok = (r.status == 200 and r.getheader("Content-Type") == "application/json" and isinstance(status, dict)
          and status.get("address") == host and "uptime_s" in status and "led3" in status)
    print("HTTP JSON status: %s" % (json.dumps(status) if status else repr(data[:80])))
    bad += not ok

    form = {"Content-Type": "application/x-www-form-urlencoded"}
    states = []
    for on in (1, 0):
        r, data = request("POST", "/api/led", body="on=%d" % on, headers=form)
        try:
            states.append((r.status, json.loads(data).get("led3")))
        except ValueError:
            states.append((r.status, None))
    r, data = request("GET", "/api/status")
    final = json.loads(data).get("led3") if r.status == 200 else None
    ok = states == [(200, 1), (200, 0)] and final == 0
    print("HTTP LED switch: on -> %s, off -> %s, status afterwards led3 = %s" % (states[0], states[1], final))
    bad += not ok

    codes = [
        ("GET /api/led", request("GET", "/api/led")[0].status, 405),
        ("POST /api/led with on=7", request("POST", "/api/led", body="on=7", headers=form)[0].status, 400),
        ("POST /api/led with no body", request("POST", "/api/led", body="", headers=form)[0].status, 400),
        ("unknown page", request("GET", "/nothing")[0].status, 404),
        ("PUT", request("PUT", "/", body="x")[0].status, 501),
        ("POST of 4 kB", request("POST", "/api/led", body="x" * 4000, headers=form)[0].status, 413),
    ]
    for label, payload, want in (
            ("no HTTP version", b"GET /\r\n\r\n", b"400"),
            ("HTTP/2.0", b"GET / HTTP/2.0\r\n\r\n", b"505"),
            ("headers of 3 kB", b"GET / HTTP/1.1\r\nCookie: " + b"x" * 3000 + b"\r\n\r\n", b"431"),
            ("random bytes", os.urandom(300) + b"\r\n\r\n", b"400")):
        got = raw(payload)
        codes.append((label, int(got[9:12]) if got[:9] == b"HTTP/1.1 " and got[9:12].isdigit() else got[:20], int(want)))
    # what a browser sends when a page from elsewhere tries to use it against the board
    codes += [
        ("Host of another site", request("GET", "/", headers={"Host": "evil.example"})[0].status, 403),
        ("POST from another site's page",
         request("POST", "/api/led", body="on=1", headers=dict(form, Origin="http://evil.example"))[0].status, 403),
        ("POST from the board's own page",
         request("POST", "/api/led", body="on=0", headers=dict(form, Origin="http://" + host))[0].status, 200),
    ]
    r, data = request("GET", "/api/status")
    codes.append(("LED untouched by the refused POST", json.loads(data).get("led3") if r.status == 200 else None, 0))
    codes.append(("framing forbidden", r.getheader("X-Frame-Options"), "DENY"))
    wrong = [c for c in codes if c[1] != c[2]]
    print("HTTP refusals: %d of %d as expected%s" % (len(codes) - len(wrong), len(codes),
                                                     "" if not wrong else "; wrong: %r" % wrong))
    bad += len(wrong)

    t0 = time.time()
    good = 0
    for i in range(200):
        try:
            r, data = request("GET", "/api/status")
            good += r.status == 200 and data.startswith(b"{")
        except OSError:
            pass
    dt = time.time() - t0
    print("HTTP: 200 requests in a row, %d correct, %.1f s (%.0f a second)" % (good, dt, 200 / dt))
    bad += good != 200

    results = []

    def worker():
        try:
            r, data = request("GET", "/")
            results.append(True if r.status == 200 and data == page else "status %d, %d bytes" % (r.status, len(data)))
        except Exception as e:      # noqa: BLE001 - report whatever went wrong
            results.append(type(e).__name__)

    threads = [threading.Thread(target=worker) for _ in range(12)]
    t0 = time.time()
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    # Twelve connection attempts in the same instant are more than the board's
    # receive ring of four frames holds, so some are lost on arrival. A client
    # whose first packet was lost tries again after a second and is then slow
    # to repeat its request (Linux falls back to three seconds), so a few may
    # be served late, or give up, or be told 408 because their request never
    # arrived. What must not happen: a wrong answer, or a board that does not
    # recover.
    intact = sum(1 for x in results if x is True)
    clean = [x for x in results if x is not True and (x == "TimeoutError" or str(x).startswith("status 408"))]
    other = [x for x in results if x is not True and x not in clean]
    print("HTTP: 12 clients at once (the board has 3 sockets and room for 4 frames): %d served in %.1f s%s%s" % (
        intact, time.time() - t0, "; %d gave up or were told 408" % len(clean) if clean else "",
        "; WRONG: %r" % other if other else ""))
    bad += (intact < 6) + len(other)

    t0 = time.time()
    got = raw(b"GET / HTTP/1.1\r\nHost: x\r\n", timeout=12)
    dt = time.time() - t0
    ok = got.startswith(b"HTTP/1.1 408 ") and 4.0 < dt < 7.0
    print("HTTP unfinished request: %s after %.1f s" % (got[:12].decode("latin1") or "nothing", dt))
    bad += not ok

    r, data = request("GET", "/api/status")
    ok = r.status == 200
    print("HTTP after all that: %s" % ("still serving" if ok else "NOT serving"))
    bad += not ok
    return bad


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    host = sys.argv[1]
    idle = "--idle" in sys.argv[2:]
    user = os.environ.get("WEB_USER", "admin")
    password = os.environ.get("WEB_PASSWORD")
    args = sys.argv[2:]
    if "--user" in args:
        user = args[args.index("--user") + 1]
    if "--password" in args:
        password = args[args.index("--password") + 1]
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

    # ---- the web server, if the firmware has one
    try:
        socket.create_connection((host, 80), timeout=2).close()
        has_http = True
    except OSError:
        has_http = False
    if has_http:
        bad += http_tests(host, user, password)
    else:
        print("HTTP: nothing answers on port 80; skipped")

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
