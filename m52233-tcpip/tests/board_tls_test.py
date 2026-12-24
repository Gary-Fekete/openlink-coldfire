#!/usr/bin/env python3
"""Test HTTPS on a real board (firmware built with TLS=1).

usage: python3 tests/board_tls_test.py <board-address> --cacert board-cert.pem
                                       [--user NAME --password PASSWORD]

Checks the handshake (with the board's certificate verified), how long it
takes and whether the board keeps answering ping meanwhile, the pages over
a kept connection, the web password, the LED switch, and what must be
refused. The web password may also be given in the environment as
WEB_PASSWORD. Needs no root. Takes about a minute, most of it the board
calculating. Exit status 0 if everything passed.
"""
import base64
import http.client
import json
import os
import re
import socket
import ssl
import subprocess
import sys
import time

bad = 0


def check(label, ok, detail=""):
    global bad
    print("%s: %s%s" % (label, "ok" if ok else "FAILED", (" (" + detail + ")") if detail else ""), flush=True)
    if not ok:
        bad += 1


def main():
    if len(sys.argv) < 2 or "--cacert" not in sys.argv:
        print(__doc__)
        return 2
    args = sys.argv[1:]

    def opt(name, default=None):
        return args[args.index(name) + 1] if name in args else default

    host = args[0]
    user = opt("--user", os.environ.get("WEB_USER", "admin"))
    password = opt("--password", os.environ.get("WEB_PASSWORD"))
    ctx = ssl.create_default_context(cafile=opt("--cacert"))
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    login = {}
    if password is not None:
        login = {"Authorization": "Basic " + base64.b64encode(("%s:%s" % (user, password)).encode()).decode()}
    form = {"Content-Type": "application/x-www-form-urlencoded"}

    def connect():
        t0 = time.time()
        c = http.client.HTTPSConnection(host, 443, timeout=40, context=ctx)
        c.connect()
        return c, time.time() - t0

    def ask(c, method, path, body=None, headers=None, auth=True):
        h = dict(headers or {})
        if auth:
            h.update(login)
        c.request(method, path, body=body, headers=h)
        r = c.getresponse()
        return r, r.read()

    # ---- the handshake, while the board is pinged
    ping = subprocess.Popen(["ping", "-c", "100", "-i", "0.05", "-W", "1", "-q", host],
                            stdout=subprocess.PIPE, text=True)
    try:
        c, took = connect()
    except (OSError, ssl.SSLError) as e:
        check("TLS 1.3 handshake with the certificate verified", False, "%s: %s" % (type(e).__name__, e))
        ping.kill()
        return 1
    check("TLS 1.3 handshake with the certificate verified", c.sock.version() == "TLSv1.3",
          "%.1f s; %s" % (took, c.sock.cipher()[0]))
    out = ping.communicate()[0]
    loss = re.search(r"(\d+)% packet loss", out)
    rtt = re.search(r"= [\d.]+/([\d.]+)/([\d.]+)/", out)
    check("the board answers ping while it calculates", loss is not None and int(loss.group(1)) == 0,
          "100 pings over 5 s: %s%% lost, average %s ms, slowest %s ms" % (
              loss.group(1) if loss else "?", rtt.group(1) if rtt else "?", rtt.group(2) if rtt else "?"))

    # ---- pages on the kept connection
    r, page = ask(c, "GET", "/")
    check("status page", r.status == 200 and b"<h1>M52233DEMO</h1>" in page and r.getheader("Connection") == "keep-alive",
          "%d, %d bytes" % (r.status, len(page)))
    r, data = ask(c, "GET", "/api/status")
    st = json.loads(data) if r.status == 200 else {}
    check("JSON status says HTTPS", st.get("https") == "TLS 1.3" and st.get("address") == host, json.dumps(st)[:300])
    t0 = time.time()
    good = 0
    for _ in range(100):
        r, data = ask(c, "GET", "/api/status")
        good += r.status == 200 and data.startswith(b"{")
    dt = time.time() - t0
    check("100 requests on the same connection", good == 100, "%.1f s, %.0f a second" % (dt, 100 / dt))

    # ---- the LED, and requests a browser was tricked into making
    states = []
    for on in (1, 0):
        r, data = ask(c, "POST", "/api/led", body="on=%d" % on, headers=dict(form, Origin="https://" + host))
        states.append((r.status, json.loads(data).get("led3") if r.status == 200 else None))
    check("LED switched on and off", states == [(200, 1), (200, 0)], repr(states))
    r, _ = ask(c, "POST", "/api/led", body="on=1", headers=dict(form, Origin="https://evil.example"))
    r2, _ = ask(c, "POST", "/api/led", body="on=1", headers=dict(form, Origin="http://" + host))
    r3, data = ask(c, "GET", "/api/status")
    check("POST from another site's page, or from a plain-HTTP page, refused; LED untouched",
          r.status == 403 and r2.status == 403 and json.loads(data).get("led3") == 0, "%d %d" % (r.status, r2.status))
    r, _ = ask(c, "GET", "/", headers={"Host": "evil.example"})
    check("a foreign Host refused", r.status == 403, str(r.status))
    r, _ = ask(c, "GET", "/nothing")
    check("unknown page", r.status == 404, str(r.status))

    # ---- the password
    if password is not None:
        r1, _ = ask(c, "GET", "/", auth=False)
        wrong = {"Authorization": "Basic " + base64.b64encode(("%s:%sx" % (user, password)).encode()).decode()}
        r2, _ = ask(c, "GET", "/", headers=wrong, auth=False)
        r3, _ = ask(c, "GET", "/")
        time.sleep(1.3)
        r4, _ = ask(c, "GET", "/")
        check("password: none 401, wrong 401, right one held off after that, then accepted, all on one connection",
              (r1.status, r2.status, r3.status, r4.status) == (401, 401, 429, 200),
              "%d %d %d %d" % (r1.status, r2.status, r3.status, r4.status))
    else:
        r, _ = ask(c, "GET", "/", auth=False)
        check("no web password in this firmware", r.status == 200, str(r.status))

    # ---- one connection at a time
    try:
        c2 = http.client.HTTPSConnection(host, 443, timeout=10, context=ctx)
        c2.connect()
        second = "connected"
        c2.close()
    except (OSError, ssl.SSLError) as e:
        second = type(e).__name__
    check("a second client is turned away while the first is connected", second != "connected", second)
    r, data = ask(c, "GET", "/api/status")
    check("the first is not disturbed by that", r.status == 200)
    c.close()

    # ---- what must be refused
    time.sleep(0.5)
    old = ssl.create_default_context(cafile=opt("--cacert"))
    old.maximum_version = ssl.TLSVersion.TLSv1_2
    try:
        s = old.wrap_socket(socket.create_connection((host, 443), timeout=10), server_hostname=host)
        s.close()
        refused = "connected"
    except (OSError, ssl.SSLError) as e:
        refused = str(e)
    check("a TLS 1.2 client is refused", "PROTOCOL_VERSION" in refused.upper().replace(" ", "_"), refused[:70])
    # that was a handshake that did not complete: this address now has to wait a second
    time.sleep(0.2)
    try:
        c0, _ = connect()
        c0.close()
        turned = "served"
    except (OSError, ssl.SSLError) as e:
        turned = type(e).__name__
    check("after an unfinished handshake the address is made to wait", turned != "served", turned)
    time.sleep(1.2)
    unverified = ssl.create_default_context()
    try:
        s = unverified.wrap_socket(socket.create_connection((host, 443), timeout=40), server_hostname=host)
        s.close()
        trust = "accepted"
    except (OSError, ssl.SSLError) as e:
        trust = str(e)
    check("a client without the board's certificate refuses the board", "CERTIFICATE_VERIFY_FAILED" in trust, trust[:70])
    try:
        socket.create_connection((host, 80), timeout=3).close()
        plain = "open"
    except OSError as e:
        plain = type(e).__name__
    check("there is no plain HTTP port", plain != "open", plain)

    # ---- a second connection: the key pair for it was made ahead of time
    # (two handshakes in a row did not complete: the wait is two seconds now)
    time.sleep(2.5)
    c, took2 = connect()
    r, data = ask(c, "GET", "/api/status")
    st = json.loads(data) if r.status == 200 else {}
    check("a new connection after all that", r.status == 200, "%.1f s to set up" % took2)
    print("board: %s handshakes, %s failed, %s connections made to wait; last handshake %s ms on its own clock; "
          "stack used %s of %s bytes"
          % (st.get("tls_handshakes"), st.get("tls_failed"), st.get("tls_throttled"), st.get("tls_last_handshake_ms"),
             st.get("stack_used"), st.get("stack_room")))
    check("the board counted the connection it made wait", isinstance(st.get("tls_throttled"), int) and st["tls_throttled"] >= 1,
          str(st.get("tls_throttled")))
    check("the stack has room to spare", isinstance(st.get("stack_used"), int) and st["stack_used"] + 512 < st.get("stack_room", 0),
          "%s of %s bytes" % (st.get("stack_used"), st.get("stack_room")))
    c.close()

    print("RESULT: %s" % ("all passed" if bad == 0 else "%d problem(s)" % bad))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
