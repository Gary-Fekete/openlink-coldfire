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
./build/tap_stack tap0 10.99.0.2 255.255.255.0 "${RUN_SECONDS:-12}" > build/interop-stack.log 2>&1 &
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

wait $STACK
cat build/interop-stack.log
ip -s link show tap0 | sed -n '3,6p' | tr -s ' ' | tr '\n' ' '; echo
[ $fail = 0 ] && echo "INTEROP: all passed" || echo "INTEROP: FAILED"
exit $fail
