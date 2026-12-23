#!/usr/bin/env bash
# Make what the firmware needs to serve HTTPS: a P-256 key, a self-signed
# certificate for it, and random bytes to seed the board's random number
# generator. Needs openssl.
#
#   tools/make_tls_identity.sh [address] [host-name]
#
# Writes, next to the Makefile, two files that git ignores:
#   port/m52233/tls_identity.h   compiled into the firmware (it holds the
#                                private key: keep it to yourself)
#   board-cert.pem               the certificate alone, for the clients:
#                                curl --cacert board-cert.pem https://<address>/
#                                or imported into a browser
# Run it once per board; running it again makes a new key, and clients that
# trusted the old certificate have to be given the new one.
set -eu
cd "$(dirname "$0")/.."
ADDR="${1:-192.168.50.2}"
NAME="${2:-coldfire}"
T="$(mktemp -d)"
trap 'rm -f "$T/key.pem" "$T/key.der" "$T/cert.der"; rmdir "$T"' EXIT

openssl ecparam -genkey -name prime256v1 -noout -out "$T/key.pem"
openssl req -new -x509 -key "$T/key.pem" -sha256 -days 7300 -subj "/CN=$NAME" \
    -addext "subjectAltName=IP:$ADDR,DNS:$NAME" -out board-cert.pem
openssl x509 -in board-cert.pem -outform DER -out "$T/cert.der"
openssl ec -in "$T/key.pem" -outform DER -out "$T/key.der" 2>/dev/null

python3 -I -B - "$T" "$ADDR" "$NAME" <<'PY'
import os, sys
t, addr, name = sys.argv[1:4]
cert = open(os.path.join(t, "cert.der"), "rb").read()
key = open(os.path.join(t, "key.der"), "rb").read()
assert key[5:7] == b"\x04\x20", "unexpected private key layout from openssl"
d = key[7:39]
seed = os.urandom(32)

def arr(name, data):
    rows = [", ".join("0x%02x" % b for b in data[i:i + 12]) for i in range(0, len(data), 12)]
    return "static const uint8_t %s[%d] = {\n    %s\n};\n" % (name, len(data), ",\n    ".join(rows))

with open("port/m52233/tls_identity.h", "w") as f:
    f.write("/*\n * Made by tools/make_tls_identity.sh for %s (%s). NOT FOR GIT: this is the\n"
            " * board's private key. The certificate alone is in board-cert.pem.\n */\n" % (addr, name))
    f.write(arr("TLS_CERT", cert))
    f.write(arr("TLS_KEY", d))
    f.write(arr("TLS_SEED", seed))
os.chmod("port/m52233/tls_identity.h", 0o600)
print("certificate: %d bytes, for IP %s and the name %s" % (len(cert), addr, name))
PY
echo "wrote port/m52233/tls_identity.h (private) and board-cert.pem (for the clients)"
