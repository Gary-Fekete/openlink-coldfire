#!/usr/bin/env bash
# Exercise the stack with the Linux kernel's own networking, on a TAP device
# inside a private network namespace. Needs no root and touches nothing
# outside the namespace:
#
#   unshare -Urn tests/interop.sh
#
set -u
cd "$(dirname "$0")/.."
ip tuntap add dev tap0 mode tap || { echo "cannot create tap0 (run under: unshare -Urn)"; exit 1; }
ip addr add 10.99.0.1/24 dev tap0
ip link set tap0 up
./build/tap_stack tap0 10.99.0.2 255.255.255.0 "${RUN_SECONDS:-30}" > build/interop-stack.log 2>&1 &
STACK=$!
sleep 0.5
fail=0

echo "--- ping, default size"
ping -c 4 -i 0.2 -W 1 10.99.0.2 | tail -2 || fail=1
echo "--- ping, 1472-byte payload (largest unfragmented)"
ping -c 3 -i 0.2 -W 1 -s 1472 -M do 10.99.0.2 | tail -2 || fail=1
echo "--- ping flood, 500 packets"
ping -c 500 -f -W 1 -q 10.99.0.2 | tail -2 || fail=1

echo "--- UDP echo through the kernel's sockets"
python3 -I - <<'PY' || fail=1
import socket, os, sys
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(1.0)
bad = 0
sizes = [0, 1, 2, 17, 512, 1000, 1471, 1472]
for n in sizes:
    data = os.urandom(n)
    s.sendto(data, ("10.99.0.2", 7))
    try:
        back, addr = s.recvfrom(4096)
    except socket.timeout:
        print("  size %d: no reply" % n); bad += 1; continue
    if back != data or addr != ("10.99.0.2", 7):
        print("  size %d: wrong reply" % n); bad += 1
for i in range(300):
    data = os.urandom(1 + i * 4)
    s.sendto(data, ("10.99.0.2", 7))
    try:
        if s.recvfrom(4096)[0] != data: bad += 1
    except socket.timeout:
        bad += 1
print("  %d sizes and 300 further datagrams echoed, %d problems" % (len(sizes), bad))
# a closed port must be reported back (ICMP port unreachable -> ConnectionRefusedError)
c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); c.settimeout(1.0)
c.connect(("10.99.0.2", 9999)); c.send(b"x")
try:
    c.recv(100); print("  closed port: unexpected data"); bad += 1
except ConnectionRefusedError:
    print("  closed port: refused, as it should be")
except socket.timeout:
    print("  closed port: no ICMP came back"); bad += 1
sys.exit(1 if bad else 0)
PY

echo "--- TCP echo through the kernel's sockets"
python3 -I - <<'PY' || fail=1
import socket, os, sys, time
bad = 0
def echo(data, chunk=None):
    s = socket.create_connection(("10.99.0.2", 7), timeout=5)
    s.settimeout(5)
    got = bytearray()
    try:
        if chunk is None:
            s.sendall(data); s.shutdown(socket.SHUT_WR)
            while True:
                b = s.recv(65536)
                if not b: break
                got += b
        else:
            # interleave sending and receiving so neither side's buffers fill up
            sent = 0
            s.setblocking(False)
            import select
            done_sending = False
            while True:
                r, w, _ = select.select([s], [] if done_sending else [s], [], 5)
                if not r and not w: break
                if w:
                    n = s.send(data[sent:sent + chunk]); sent += n
                    if sent == len(data):
                        s.shutdown(socket.SHUT_WR); done_sending = True
                if r:
                    b = s.recv(65536)
                    if not b: break
                    got += b
    finally:
        s.close()
    return bytes(got)
t0 = time.time()
for n in [1, 2, 100, 536, 1000, 1024, 1025, 1460, 1461, 3000]:
    d = os.urandom(n)
    if echo(d, chunk=700) != d:
        print("  %d bytes: echo differs" % n); bad += 1
big = os.urandom(300000)
back = echo(big, chunk=4096)
if back != big:
    print("  300000 bytes: got %d back, %s" % (len(back), "prefix ok" if big.startswith(back) else "CORRUPT")); bad += 1
else:
    print("  300000 bytes echoed intact")
for i in range(40):
    d = os.urandom(50 + i)
    if echo(d, chunk=64) != d: bad += 1
print("  10 sizes, one 300 kB stream and 40 short connections in %.1f s, %d problems" % (time.time() - t0, bad))
c = socket.socket(); c.settimeout(2)
try:
    c.connect(("10.99.0.2", 9999)); print("  closed port: connected?!"); bad += 1
except ConnectionRefusedError:
    print("  closed port: refused, as it should be")
except Exception as e:
    print("  closed port:", type(e).__name__); bad += 1
sys.exit(1 if bad else 0)
PY

echo "--- HTTP with curl"
B=http://10.99.0.2
check() { if [ "$2" = "$3" ]; then echo "  $1: $2"; else echo "  $1: got '$2', expected '$3'"; fail=1; fi; }
if command -v curl >/dev/null; then
    check "GET /" "$(curl -s -m 5 -o /dev/null -w '%{http_code} %{content_type} %{size_download}' $B/)" "200 text/html; charset=utf-8 141"
    check "GET / body" "$(curl -s -m 5 $B/ | sed -n 3p)" "<body><h1>It works</h1><p>Served by the stack on a TAP device.</p></body></html>"
    check "HEAD /big" "$(curl -s -m 5 -I $B/big | tr -d '\r' | grep -i '^content-length')" "Content-Length: 100000"
    check "GET /big (100 kB) checksum" "$(curl -s -m 20 $B/big | sha256sum | cut -c1-16)" \
        "$(python3 -I -c 'import sys; sys.stdout.buffer.write(bytes((i*7 + i//251) & 255 for i in range(100000)))' | sha256sum | cut -c1-16)"
    check "GET /api/add" "$(curl -s -m 5 "$B/api/add?a=40&b=2")" "42"
    check "POST /api/echo" "$(curl -s -m 5 -d 'hello from curl' $B/api/echo)" "hello from curl"
    check "GET /api/echo" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' $B/api/echo)" "405"
    check "unknown page" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' $B/nothing)" "404"
    check "PUT" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -X PUT -d x $B/)" "501"
    # what a browser sends when a page from elsewhere tries to use it against the device
    check "Host of another site (DNS rebinding)" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -H 'Host: evil.example' $B/)" "403"
    check "Host is the device's name" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -H 'Host: coldfire' $B/)" "200"
    check "POST from another site's page" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -H 'Origin: http://evil.example' -d x $B/api/echo)" "403"
    check "POST from the device's own page" "$(curl -s -m 5 -H 'Origin: http://10.99.0.2' -d own $B/api/echo)" "own"
    check "framing forbidden" "$(curl -s -m 5 -I $B/ | tr -d '\r' | grep -i '^x-frame-options')" "X-Frame-Options: DENY"
    check "status is JSON" "$(curl -s -m 5 $B/api/status | python3 -I -c 'import json,sys; d=json.load(sys.stdin); print(sorted(d))')" "['requests', 'tcp_rx', 'tcp_tx', 'uptime_ms']"
else
    echo "  curl is not installed; skipped"
fi

echo "--- HTTP with Python clients"
python3 -I - <<'PY' || fail=1
import http.client, socket, sys, time, threading
host = "10.99.0.2"; bad = 0
big = bytes((i*7 + i//251) & 255 for i in range(100000))
# 300 requests one after the other, as fast as they go
t0 = time.time(); ok = 0
for i in range(300):
    c = http.client.HTTPConnection(host, 80, timeout=5)
    c.request("GET", "/api/add?a=%d&b=1" % i)
    r = c.getresponse()
    if r.status == 200 and r.read() == b"%d\n" % (i + 1) and r.getheader("Connection") == "close": ok += 1
    c.close()
dt = time.time() - t0
print("  300 requests in a row: %d correct, %.2f s (%.0f a second)" % (ok, dt, 300 / dt))
if ok != 300: bad += 1
# 12 clients at once, each fetching the 100 kB page: more than there are sockets
results = []
def worker():
    try:
        c = http.client.HTTPConnection(host, 80, timeout=20)
        c.request("GET", "/big"); r = c.getresponse(); results.append(r.status == 200 and r.read() == big); c.close()
    except Exception as e:
        results.append(type(e).__name__)
threads = [threading.Thread(target=worker) for _ in range(12)]
t0 = time.time()
for t in threads: t.start()
for t in threads: t.join()
print("  12 clients at once fetching 100 kB each: %d intact in %.1f s%s" % (
    sum(1 for x in results if x is True), time.time() - t0,
    "" if all(x is True for x in results) else "  failures: %s" % [x for x in results if x is not True]))
if not all(x is True for x in results): bad += 1
# a client that closes its sending side right after the request still gets the answer
s = socket.create_connection((host, 80), timeout=5)
s.sendall(b"GET / HTTP/1.0\r\n\r\n"); s.shutdown(socket.SHUT_WR)
data = b""
while True:
    b = s.recv(4096)
    if not b: break
    data += b
s.close()
half = data.startswith(b"HTTP/1.1 200 OK\r\n") and data.endswith(b"</html>\n")
print("  request followed by a half-close: %s" % ("answered in full" if half else "NOT answered properly"))
if not half: bad += 1
# the request in three pieces with pauses
s = socket.create_connection((host, 80), timeout=5)
for piece in (b"POST /api/echo HT", b"TP/1.1\r\nContent-Length: 6\r\n", b"\r\nabc", b"def"):
    s.sendall(piece); time.sleep(0.15)
data = b""
while True:
    b = s.recv(4096)
    if not b: break
    data += b
s.close()
pieces = data.startswith(b"HTTP/1.1 200 OK\r\n") and data.endswith(b"\r\n\r\nabcdef")
print("  request sent in four pieces: %s" % ("answered" if pieces else "NOT answered properly"))
if not pieces: bad += 1
# a request that never completes is answered with 408 after five seconds and closed
s = socket.create_connection((host, 80), timeout=10)
s.sendall(b"GET / HTTP/1.1\r\nHost: x\r\n")
t0 = time.time(); data = b""
while True:
    b = s.recv(4096)
    if not b: break
    data += b
dt = time.time() - t0
s.close()
slow = data.startswith(b"HTTP/1.1 408 ") and 4.5 < dt < 6.5
print("  unfinished request: %s after %.1f s" % (data[:12].decode("latin1"), dt))
if not slow: bad += 1
# rubbish
s = socket.create_connection((host, 80), timeout=5)
s.sendall(b"\x16\x03\x01\x02\x00\x01\x00\x01\xfc\x03\x03" + bytes(600))      # the start of a TLS handshake
data = b""
try:
    while True:
        b = s.recv(4096)
        if not b: break
        data += b
except OSError:
    pass
s.close()
print("  a TLS handshake on the plain port: %s" % data[:12].decode("latin1"))
if not data.startswith(b"HTTP/1.1 4"): bad += 1
sys.exit(1 if bad else 0)
PY

wait $STACK
cat build/interop-stack.log

echo "--- HTTP with a password, and a client from another network"
# The stack again, this time with a password on its web server and with us
# as its router, so that it can answer a client that is not on its subnet.
# That client is this machine under a second address, 172.16.5.1.
ip addr add 172.16.5.1/24 dev tap0
HTTP_USER=admin HTTP_PASSWORD='pass-Word:123' GATEWAY=10.99.0.1 \
    ./build/tap_stack tap0 10.99.0.2 255.255.255.0 14 > build/interop-stack2.log 2>&1 &
STACK=$!
sleep 0.5
if command -v curl >/dev/null; then
    check "no password" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' $B/)" "401"
    check "asks the browser for one" "$(curl -s -m 5 -I $B/ | tr -d '\r' | grep -i '^www-authenticate')" 'WWW-Authenticate: Basic realm="device", charset="UTF-8"'
    check "right password" "$(curl -s -m 5 -o /dev/null -w '%{http_code} %{size_download}' -u 'admin:pass-Word:123' $B/)" "200 141"
    check "right password, POST" "$(curl -s -m 5 -u 'admin:pass-Word:123' -d posted $B/api/echo)" "posted"
    check "wrong password" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -u 'admin:pass-Word:124' $B/)" "401"
    check "right password straight after a wrong one" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -u 'admin:pass-Word:123' $B/)" "429"
    sleep 1.2
    check "right password a second later" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -u 'admin:pass-Word:123' $B/)" "200"
    check "wrong user" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -u 'root:pass-Word:123' $B/)" "401"
    sleep 1.2
    # from the other network: ping gets through (the router works), the web server does not answer
    check "ping from another network" "$(ping -c 2 -i 0.2 -W 1 -q -I 172.16.5.1 10.99.0.2 | grep -o '[0-9]* received')" "2 received"
    # curl reports the reset as a failure to send (55) or to receive (56), depending on timing
    check "web page from another network" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' --interface 172.16.5.1 -u 'admin:pass-Word:123' $B/; case $? in 55|56) echo ' connection reset';; *) echo " exit $?";; esac)" "000 connection reset"
    check "web page from the local network" "$(curl -s -m 5 -o /dev/null -w '%{http_code}' -u 'admin:pass-Word:123' $B/)" "200"
fi
python3 -I - <<'PY' || fail=1
import sys, time, urllib.request, urllib.error
bad = 0
# the way a browser does it: ask, be asked for a password, ask again with it
mgr = urllib.request.HTTPPasswordMgrWithDefaultRealm()
mgr.add_password(None, "http://10.99.0.2/", "admin", "pass-Word:123")
opener = urllib.request.build_opener(urllib.request.HTTPBasicAuthHandler(mgr))
try:
    body = opener.open("http://10.99.0.2/api/add?a=20&b=22", timeout=5).read()
    print("  challenge, then the password, as a browser does: %s" % ("answered" if body == b"42\n" else "WRONG answer %r" % body))
    if body != b"42\n": bad += 1
except Exception as e:
    print("  challenge, then the password: failed with %s" % e); bad += 1
# twenty wrong guesses as fast as they go: how many are even looked at?
looked = held = 0
t0 = time.time()
for i in range(20):
    req = urllib.request.Request("http://10.99.0.2/", headers={"Authorization": "Basic Z3Vlc3M6Z3Vlc3M="})
    try:
        urllib.request.urlopen(req, timeout=5)
    except urllib.error.HTTPError as e:
        if e.code == 401: looked += 1
        elif e.code == 429: held += 1
print("  20 wrong guesses in %.2f s: %d looked at, %d refused unread" % (time.time() - t0, looked, held))
if looked != 1 or held != 19: bad += 1
sys.exit(1 if bad else 0)
PY
wait $STACK
grep "^http:" build/interop-stack2.log
ip -s link show tap0 | sed -n '3,6p' | tr -s ' ' | tr '\n' ' '; echo
[ $fail = 0 ] && echo "INTEROP: all passed" || echo "INTEROP: FAILED"
exit $fail
