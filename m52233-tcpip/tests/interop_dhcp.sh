#!/usr/bin/env bash
# The DHCP client against a real DHCP server (dnsmasq), on a TAP device
# inside a private network namespace. Needs no root and touches nothing
# outside the namespace:
#
#   unshare -Urn tests/interop_dhcp.sh
#
# dnsmasq's shortest lease is two minutes, so the renewal comes after one
# minute and the whole test takes about 80 seconds.
set -u
cd "$(dirname "$0")/.."
command -v dnsmasq >/dev/null || { echo "dnsmasq is not installed; skipping"; exit 0; }
ip tuntap add dev tap0 mode tap || { echo "cannot create tap0 (run under: unshare -Urn)"; exit 1; }
ip addr add 10.99.0.1/24 dev tap0
ip link set tap0 up
ip link set lo up
fail=0
RUN=${RUN_SECONDS:-78}
rm -f build/dnsmasq.leases

# The stack starts first and finds nobody: it has to keep asking, and uses
# its fallback address meanwhile
./build/tap_stack tap0 dhcp "$RUN" 10.99.0.2 255.255.255.0 > build/interop-dhcp-stack.log 2>&1 &
STACK=$!
sleep 1
echo "--- no server yet: the fallback address answers"
ping -c 3 -i 0.2 -W 1 10.99.0.2 | tail -2 | head -1
ping -c 1 -W 1 -q 10.99.0.2 >/dev/null || fail=1
sleep 4

# --no-daemon: stay in the foreground, log to stderr, and do not try to
# change user (which is not possible inside a user namespace)
dnsmasq --no-daemon --conf-file=/dev/null --port=0 \
    --interface=tap0 --bind-interfaces --dhcp-authoritative --log-dhcp \
    --dhcp-range=10.99.0.50,10.99.0.60,255.255.255.0,2m \
    --dhcp-option=option:router,10.99.0.1 --dhcp-option=option:dns-server,10.99.0.53 \
    --dhcp-leasefile=build/dnsmasq.leases --pid-file= > build/interop-dnsmasq.log 2>&1 &
SERVER=$!

echo "--- waiting for the stack to get an address from dnsmasq (it started 6 s before the server)"
ADDR=
for i in $(seq 1 150); do
    ADDR=$(sed -n 's/^dhcp: bound \([0-9.]*\) .*/\1/p' build/interop-dhcp-stack.log | head -1)
    [ -n "$ADDR" ] && break
    sleep 0.1
done
if [ -z "$ADDR" ]; then
    echo "  no address after 15 s"; fail=1
else
    grep "^dhcp: bound" build/interop-dhcp-stack.log | sed 's/^/  /'
    case "$ADDR" in 10.99.0.5[0-9]|10.99.0.60) ;; *) echo "  address is not from the server's range"; fail=1;; esac
    grep -q "mask 255.255.255.0 router 10.99.0.1 dns 10.99.0.53 server 10.99.0.1 lease 120 s" build/interop-dhcp-stack.log \
        || { echo "  mask, router, name server or lease not as the server gave them"; fail=1; }
    echo "--- what the server recorded"
    sed 's/^/  /' build/dnsmasq.leases
    grep -q "02:00:00:00:00:02 $ADDR coldfire" build/dnsmasq.leases || { echo "  lease file lacks our MAC, address or host name"; fail=1; }
    echo "--- ping the leased address; the fallback address must be gone"
    ping -c 4 -i 0.2 -W 1 "$ADDR" | tail -2 || fail=1
    ip neigh flush dev tap0
    ping -c 1 -W 1 -q 10.99.0.2 >/dev/null && { echo "  the fallback address still answers"; fail=1; }
    echo "--- TCP and UDP echo on the leased address"
    python3 -I - "$ADDR" <<'PY' || fail=1
import socket, os, sys
host = sys.argv[1]; bad = 0
d = os.urandom(3000)
s = socket.create_connection((host, 7), timeout=5); s.sendall(d); s.shutdown(socket.SHUT_WR)
got = b""
while True:
    b = s.recv(65536)
    if not b: break
    got += b
if got != d: bad += 1
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.settimeout(1)
u.sendto(b"hello", (host, 7))
try:
    if u.recvfrom(100)[0] != b"hello": bad += 1
except socket.timeout:
    bad += 1
print("  3000 bytes over TCP and one datagram echoed, %d problems" % bad)
sys.exit(1 if bad else 0)
PY
    echo "--- waiting for the renewal (half of the two-minute lease)"
    wait $STACK
    tail -2 build/interop-dhcp-stack.log | sed 's/^/  /'
    grep -q "lease renewed 1 times" build/interop-dhcp-stack.log || { echo "  the lease was not renewed exactly once"; fail=1; }
    grep -q "^dhcp: state 3," build/interop-dhcp-stack.log || { echo "  not in the bound state at the end"; fail=1; }
    [ "$(grep -c '^dhcp: bound' build/interop-dhcp-stack.log)" = 1 ] || { echo "  bound more than once"; fail=1; }
    grep -q "address lost" build/interop-dhcp-stack.log && { echo "  the address was lost"; fail=1; }
    echo "--- the server's view of the exchange"
    grep -o "DHCP[A-Z]*(tap0).*" build/interop-dnsmasq.log | sed 's/^/  /'
    [ "$(grep -c 'DHCPACK(tap0)' build/interop-dnsmasq.log)" = 2 ] || { echo "  expected two acknowledgements (lease and renewal)"; fail=1; }
    grep -q "DHCPNAK" build/interop-dnsmasq.log && { echo "  the server refused something"; fail=1; }
fi
kill $STACK 2>/dev/null
kill $SERVER 2>/dev/null
wait 2>/dev/null
[ $fail = 0 ] && echo "INTEROP DHCP: all passed" || echo "INTEROP DHCP: FAILED"
exit $fail
