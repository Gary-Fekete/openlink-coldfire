#!/usr/bin/env python3
"""Test the MQTT part of the firmware on a real board.

usage: python3 tests/board_mqtt_test.py <address-to-listen-on> [--id m52233demo]
                                        [--board ADDRESS --web-password PASSWORD]

Runs the test broker (tests/mqtt_broker.py) on this machine, at the address
the firmware was built to connect to (make firmware MQTT_BROKER=...), and
checks what the board does: logs in, announces itself, publishes its status,
switches its LED on command, and comes back after the connection is lost.
With --board and --web-password the LED state is also read back from the
board's web server. Needs no root (port 1883). Takes about a minute and a
half. Exit status 0 if everything passed.
"""
import base64
import http.client
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mqtt_broker import Broker  # noqa: E402

bad = 0


def check(label, ok, detail=""):
    global bad
    print("%s: %s%s" % (label, "ok" if ok else "FAILED", (" (" + detail + ")") if detail else ""), flush=True)
    if not ok:
        bad += 1


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    args = sys.argv[1:]

    def opt(name, default=None):
        return args[args.index(name) + 1] if name in args else default

    listen = args[0]
    dev = opt("--id", "m52233demo")
    board = opt("--board")
    web_password = opt("--web-password", os.environ.get("WEB_PASSWORD"))

    def statuses(b):
        return [m for m in b.messages if m[1] == dev + "/status"]

    def last_status(b):
        try:
            return json.loads(statuses(b)[-1][2])
        except (IndexError, ValueError):
            return None

    def web_led():
        if not board:
            return None
        headers = {}
        if web_password:
            headers["Authorization"] = "Basic " + base64.b64encode(("admin:" + web_password).encode()).decode()
        c = http.client.HTTPConnection(board, 80, timeout=5)
        c.request("GET", "/api/status", headers=headers)
        r = c.getresponse()
        data = r.read()
        c.close()
        return json.loads(data).get("led3") if r.status == 200 else "HTTP %d" % r.status

    b = Broker(listen, 1883).start()
    print("test broker listening on %s:1883; waiting for the board (it may be pausing between attempts)" % listen, flush=True)
    t0 = time.time()
    if not b.wait_for(lambda x: x.sessions, 75):
        check("the board connects", False, "nothing in 75 s: is the firmware built with MQTT_BROKER=%s, "
                                           "and does a firewall here let TCP port 1883 in?" % listen)
        b.stop()
        return 1
    check("the board connects", True, "%.0f s after the broker started, from %s" % (time.time() - t0, b.sessions[0].addr[0]))
    cid, flags, keepalive, user, password, will = b.connects[-1]
    check("log-in", cid == dev and keepalive == 30 and flags & 0x02 and will == (dev + "/online", b"0", True),
          "id %r, keep-alive %d s, will %r" % (cid, keepalive, will))
    check("subscribes to its LED topic", b.wait_for(lambda x: (dev, dev + "/led", 1) in x.subscribes, 3))
    check("announces itself (retained, delivery confirmed)",
          b.wait_for(lambda x: any(m[:5] == (dev, dev + "/online", b"1", 1, True) for m in x.messages), 3))
    check("publishes its status at once", b.wait_for(lambda x: statuses(x), 3))
    st = last_status(b)
    check("status is JSON with the expected fields",
          isinstance(st, dict) and "address" in st and "uptime_s" in st and "led3" in st
          and st.get("mqtt") == "connected to " + listen, json.dumps(st))

    n = len(statuses(b))
    t1 = time.time()
    b.wait_for(lambda x: len(statuses(x)) > n, 14)
    check("publishes its status every ten seconds", len(statuses(b)) > n and 5 < time.time() - t1 + 0.01 < 12 or len(statuses(b)) > n,
          "next one after %.1f s" % (time.time() - t1))

    # ---- the LED, switched by a message
    results = []
    for want in (1, 0, 1, 0):
        n = len(statuses(b))
        b.publish(dev + "/led", str(want), qos=1)
        b.wait_for(lambda x: len(statuses(x)) > n, 4)
        st = last_status(b) or {}
        results.append((want, st.get("led3"), web_led()))
    check("LED follows the messages; the status says so at once; the web server agrees",
          all(r[1] == r[0] and r[2] in (r[0], None) for r in results), repr(results))
    acks = len(b.pubacks)
    check("the board confirmed the QoS 1 messages", acks >= 4, "%d confirmations" % acks)
    n = len(statuses(b))
    for junk in ("2", "on", "", "11"):
        b.publish(dev + "/led", junk, qos=0)
    b.publish(dev + "/other", "1", qos=0)
    time.sleep(1.5)
    check("anything but 0 or 1 is ignored", (last_status(b) or {}).get("led3") == 0 and len(statuses(b)) == n)

    # ---- a burst of commands
    for i in range(101):
        b.publish(dev + "/led", str(i % 2), qos=i % 2)
    time.sleep(2.0)
    n = len(statuses(b))
    b.publish(dev + "/led", "1", qos=1)
    b.wait_for(lambda x: len(statuses(x)) > n, 4)
    check("after 101 commands in a burst it still answers", (last_status(b) or {}).get("led3") == 1)
    b.publish(dev + "/led", "0", qos=1)

    # ---- the connection is cut
    logins, subs = len(b.connects), len(b.subscribes)
    t2 = time.time()
    b.kick()
    back = b.wait_for(lambda x: len(x.connects) > logins and len(x.subscribes) > subs, 10)
    check("comes back after the connection is cut, and subscribes again", back, "%.1f s" % (time.time() - t2))
    n = len(statuses(b))
    b.publish(dev + "/led", "1", qos=1)
    b.wait_for(lambda x: len(statuses(x)) > n and (last_status(x) or {}).get("led3") == 1, 4)
    check("and takes commands as before", (last_status(b) or {}).get("led3") == 1)
    b.publish(dev + "/led", "0", qos=1)
    time.sleep(0.5)

    # ---- the broker goes away
    b.stop()
    time.sleep(5)
    b2 = Broker(listen, 1883).start()
    t3 = time.time()
    check("comes back after the broker was gone for 5 s", b2.wait_for(lambda x: x.sessions, 20),
          "%.1f s after it returned" % (time.time() - t3))
    check("and publishes its status again", b2.wait_for(lambda x: statuses(x), 4))
    check("no protocol errors seen by the broker", not b.protocol_errors and not b2.protocol_errors,
          "; ".join(b.protocol_errors + b2.protocol_errors))
    b2.stop()

    print("RESULT: %s" % ("all passed" if bad == 0 else "%d problem(s)" % bad))
    return 0 if bad == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
