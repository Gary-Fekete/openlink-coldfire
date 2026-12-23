#!/usr/bin/env python3
"""Check the stack's cryptography (stack/crypto.c) against independent
implementations: OpenSSL's command-line tool and Python's own hashlib and
big integers. Run by `make test-crypto`; needs openssl.

Random inputs are used, with a fixed seed so that a failure can be
reproduced. A few published test vectors are included as well; those are
typed in from memory of the RFCs, and say so.
"""
import hashlib
import hmac
import os
import random
import subprocess
import sys
import tempfile

TOOL = sys.argv[1] if len(sys.argv) > 1 else "build/crypto_tool"
rnd = random.Random(20261223)
tmp = tempfile.mkdtemp(prefix="crypto-test-")
checks = failures = 0
tool = subprocess.Popen([TOOL], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)


def rb(n):
    return bytes(rnd.getrandbits(8) for _ in range(n))


def hx(b):
    return b.hex() if b else "-"


def ask(op, *args):
    tool.stdin.write(op + " " + " ".join(hx(a) for a in args) + "\n")
    tool.stdin.flush()
    out = tool.stdout.readline().strip()
    if out == "-":
        return b""
    try:
        return bytes.fromhex(out)
    except ValueError:
        return out


def check(what, got, want):
    global checks, failures
    checks += 1
    if got != want:
        failures += 1
        if failures <= 12:
            show = lambda v: v.hex() if isinstance(v, bytes) else repr(v)   # noqa: E731
            print("  FAIL %s\n    got  %s\n    want %s" % (what, show(got)[:140], show(want)[:140]))


def openssl(*args, data=None):
    r = subprocess.run(["openssl"] + list(args), input=data, capture_output=True)
    if r.returncode != 0:
        raise RuntimeError("openssl %s: %s" % (" ".join(args), r.stderr.decode()[:200]))
    return r.stdout


def path(name, content=None):
    p = os.path.join(tmp, name)
    if content is not None:
        with open(p, "wb") as f:
            f.write(content)
    return p


# ---------------------------------------------------------------------
print("crypto: SHA-256, HMAC, HKDF (against Python's hashlib and hmac)")
lengths = list(range(0, 130)) + [183, 184, 191, 192, 193, 255, 256, 1000, 4096, 65535]
for n in lengths:
    m = rb(n)
    check("sha256 of %d bytes" % n, ask("sha256", m), hashlib.sha256(m).digest())
for n in (0, 1, 63, 64, 65, 200, 1000):
    m = rb(n)
    for piece in (1, 3, 17, 64, 100):
        check("sha256 in pieces of %d" % piece, ask("sha256_pieces", m, bytes([piece])), hashlib.sha256(m).digest())
for _ in range(150):
    key, m = rb(rnd.choice([0, 1, 16, 32, 63, 64, 65, 100, 200])), rb(rnd.randrange(0, 300))
    check("hmac", ask("hmac", key, m), hmac.new(key, m, hashlib.sha256).digest())


def hkdf_extract(salt, ikm):
    return hmac.new(salt if salt else bytes(32), ikm, hashlib.sha256).digest()


def hkdf_expand(prk, info, n):
    out, t, i = b"", b"", 1
    while len(out) < n:
        t = hmac.new(prk, t + info + bytes([i]), hashlib.sha256).digest()
        out += t
        i += 1
    return out[:n]


for _ in range(60):
    salt, ikm = rb(rnd.choice([0, 32, 13, 80])), rb(rnd.choice([0, 32, 22, 100]))
    check("hkdf extract", ask("hkdf_extract", salt, ikm), hkdf_extract(salt, ikm))
    prk, info, n = rb(32), rb(rnd.randrange(0, 80)), rnd.choice([1, 12, 16, 32, 33, 42, 64, 82, 255])
    check("hkdf expand", ask("hkdf_expand", prk, info, n.to_bytes(2, "big")), hkdf_expand(prk, info, n))
for label in ("derived", "c hs traffic", "s ap traffic", "key", "iv", "finished", "traffic upd"):
    for n in (12, 32):
        secret, ctx = rb(32), rb(rnd.choice([0, 32]))
        full = b"tls13 " + label.encode()
        info = n.to_bytes(2, "big") + bytes([len(full)]) + full + bytes([len(ctx)]) + ctx
        check("TLS 1.3 label %r" % label, ask("label", secret, label.encode(), ctx, bytes([n])), hkdf_expand(secret, info, n))
# RFC 5869 test case 1 (typed in from memory of the RFC)
prk = ask("hkdf_extract", bytes(range(13)), b"\x0b" * 22)
check("RFC 5869 case 1, PRK", prk, bytes.fromhex("077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5"))
check("RFC 5869 case 1, OKM", ask("hkdf_expand", prk, bytes(range(0xf0, 0xfa)), (42).to_bytes(2, "big")),
      bytes.fromhex("3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865"))

# ---------------------------------------------------------------------
print("crypto: ChaCha20 and Poly1305 (against OpenSSL)")


def ref_chacha(key, counter, nonce, data):
    if not data:
        return b""
    iv = counter.to_bytes(4, "little") + nonce
    return openssl("enc", "-chacha20", "-K", key.hex(), "-iv", iv.hex(), data=data)


def ref_poly(key, msg):
    out = openssl("mac", "-macopt", "hexkey:" + key.hex(), "-in", path("m.bin", msg), "POLY1305")
    return bytes.fromhex(out.decode().strip())


for n in [0, 1, 15, 16, 17, 63, 64, 65, 127, 128, 129, 200, 300, 1000, 1500]:
    # (a block counter running past 2^32 is outside the standard, and implementations
    # differ there; TLS never comes near it, so high counters are used with short data only)
    key, nonce, counter, data = rb(32), rb(12), rnd.choice([0, 1, 2, 7, 0xFFFFFFFE] if n <= 128 else [0, 1, 2, 7, 100000]), rb(n)
    check("chacha20, %d bytes from block %d" % (n, counter),
          ask("chacha", key, counter.to_bytes(4, "big"), nonce, data), ref_chacha(key, counter, nonce, data))
poly_cases = [(rb(32), rb(n)) for n in [0, 1, 15, 16, 17, 31, 32, 33, 47, 48, 64, 100, 255, 256, 1000]]
# values chosen to stress the arithmetic: everything at its maximum, and wrap-around cases
poly_cases += [(b"\xff" * 32, b"\xff" * n) for n in (16, 32, 48, 64, 17, 100)]
poly_cases += [(b"\xff" * 16 + bytes(16), b"\xff" * 64), (bytes(16) + b"\xff" * 16, b"\xff" * 16),
               (b"\x02" + bytes(31), b"\xff" * 16), (b"\x01" + bytes(15) + b"\xff" * 16, b"\xfb" + b"\xff" * 15 + b"\x03" + bytes(15)),
               (b"\x02" + bytes(31), b"\xff" * 16 + b"\xfb\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe\xfe" + b"\x01" * 16)]
poly_cases += [(rb(32), b"\xff" * 16 * rnd.randrange(1, 6) + rb(rnd.randrange(0, 16))) for _ in range(40)]
for key, msg in poly_cases:
    want = ref_poly(key, msg)
    check("poly1305, %d bytes" % len(msg), ask("poly", key, msg), want)
    check("poly1305 in pieces", ask("poly_pieces", key, msg, bytes([rnd.choice([1, 3, 7, 16, 21])])), want)


def ref_seal(key, nonce, aad, pt):
    ct = ref_chacha(key, 1, nonce, pt)
    polykey = ref_chacha(key, 0, nonce, bytes(32))
    pad = lambda x: bytes((16 - len(x) % 16) % 16)   # noqa: E731
    mac = aad + pad(aad) + ct + pad(ct) + len(aad).to_bytes(8, "little") + len(ct).to_bytes(8, "little")
    return ct + ref_poly(polykey, mac)


print("crypto: ChaCha20-Poly1305 (built from OpenSSL's ChaCha20 and Poly1305)")
for n in [0, 1, 5, 15, 16, 17, 31, 32, 33, 64, 100, 255, 256, 1000, 1400]:
    key, nonce, aad, pt = rb(32), rb(12), rb(rnd.choice([0, 5, 12, 13, 16, 20])), rb(n)
    sealed = ref_seal(key, nonce, aad, pt)
    check("seal %d bytes" % n, ask("seal", key, nonce, aad, pt), sealed)
    ct, tag = sealed[:-16], sealed[-16:]
    check("open %d bytes" % n, ask("open", key, nonce, aad, ct, tag), pt)
    flip = lambda b, i: b[:i] + bytes([b[i] ^ (1 << rnd.randrange(8))]) + b[i + 1:]   # noqa: E731
    check("wrong tag refused", ask("open", key, nonce, aad, ct, flip(tag, rnd.randrange(16))), "FAIL")
    if ct:
        check("changed ciphertext refused", ask("open", key, nonce, aad, flip(ct, rnd.randrange(len(ct))), tag), "FAIL")
    if aad:
        check("changed header refused", ask("open", key, nonce, flip(aad, rnd.randrange(len(aad))), ct, tag), "FAIL")
    check("wrong nonce refused", ask("open", key, flip(nonce, 3), aad, ct, tag), "FAIL")
    check("wrong key refused", ask("open", flip(key, 9), nonce, aad, ct, tag), "FAIL")
# RFC 8439 section 2.8.2 (typed in from memory of the RFC)
pt = (b"Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, "
      b"sunscreen would be it.")
sealed = ask("seal", bytes(range(0x80, 0xa0)), bytes.fromhex("070000004041424344454647"),
             bytes.fromhex("50515253c0c1c2c3c4c5c6c7"), pt)
check("RFC 8439 2.8.2, tag", sealed[-16:] if isinstance(sealed, bytes) else sealed, bytes.fromhex("1ae10b594f09e26a7e902ecbd0600691"))
check("RFC 8439 2.8.2, start of ciphertext", sealed[:8] if isinstance(sealed, bytes) else sealed, bytes.fromhex("d31a8d34648e60db"))

# ---------------------------------------------------------------------
print("crypto: X25519 (against OpenSSL)")
X_PRIV = bytes.fromhex("302e020100300506032b656e04220420")
X_PUB = bytes.fromhex("302a300506032b656e032100")
for i in range(40):
    scalar, peer = rb(32), rb(32)
    if i < 6:   # scalars and points with the bits that must be ignored or forced set the other way
        scalar = bytes([scalar[0] | 7]) + scalar[1:31] + bytes([(scalar[31] | 0x80) & ~0x40 & 0xFF])
    peer_pub = openssl("pkey", "-inform", "DER", "-in", path("p.der", X_PRIV + peer), "-pubout", "-outform", "DER")[-32:]
    my_pub = openssl("pkey", "-inform", "DER", "-in", path("s.der", X_PRIV + scalar), "-pubout", "-outform", "DER")[-32:]
    check("x25519 public key", ask("x25519pub", scalar), my_pub)
    shared = openssl("pkeyutl", "-derive", "-keyform", "DER", "-inkey", path("s.der"), "-peerform", "DER",
                     "-peerkey", path("pp.der", X_PUB + peer_pub))
    check("x25519 shared secret", ask("x25519", scalar, peer_pub), shared)
    check("x25519, the other way round", ask("x25519", peer, my_pub), shared)
# RFC 7748 section 5.2, first vector (typed in from memory of the RFC)
check("RFC 7748 5.2 vector 1",
      ask("x25519", bytes.fromhex("a546e36bf0527c9d3b16154b82465edd62144c0ac1fc5a18506a2244ba449ac4"),
          bytes.fromhex("e6db6867583030db3594c1a424b15f7c726624ec26b3353b10a903a6d0ab1c4c")),
      bytes.fromhex("c3da55379de9c6908e94ea4df28d084f32eccf03491c71f754b4075577a28552"))
# points of small order give an all-zero result, which must be reported
check("x25519 with the point 0", ask("x25519", rb(32), bytes(32)), "ZERO")
check("x25519 with the point 1", ask("x25519", rb(32), b"\x01" + bytes(31)), "ZERO")
# a point given as p + 3 means the same as 3 (values are taken modulo p)
p25519 = 2**255 - 19
s = rb(32)
check("x25519 point not reduced", ask("x25519", s, (p25519 + 3).to_bytes(32, "little")), ask("x25519", s, (3).to_bytes(32, "little")))
check("x25519 ignores the point's top bit", ask("x25519", s, (9 + 2**255).to_bytes(32, "little")), ask("x25519pub", s))

# ---------------------------------------------------------------------
print("crypto: P-256 public keys (against OpenSSL, and Python integers for special values)")
P = 0xffffffff00000001000000000000000000000000ffffffffffffffffffffffff
N = 0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
B = 0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b
GX = 0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296
GY = 0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5
check("the base point is on the curve", (GY * GY - (GX**3 - 3 * GX + B)) % P, 0)


def ec_add(p1, p2):
    if p1 is None:
        return p2
    if p2 is None:
        return p1
    (x1, y1), (x2, y2) = p1, p2
    if x1 == x2 and (y1 + y2) % P == 0:
        return None
    lam = (3 * x1 * x1 - 3) * pow(2 * y1, -1, P) % P if p1 == p2 else (y2 - y1) * pow(x2 - x1, -1, P) % P
    x3 = (lam * lam - x1 - x2) % P
    return x3, (lam * (x1 - x3) - y1) % P


def ec_mul(k):
    result, addend = None, (GX, GY)
    while k:
        if k & 1:
            result = ec_add(result, addend)
        addend = ec_add(addend, addend)
        k >>= 1
    return result


keys = []
for i in range(12):
    der = openssl("ecparam", "-genkey", "-name", "prime256v1", "-noout", "-outform", "DER")
    d, pub = der[7:39], der[-64:]
    assert der[5:7] == b"\x04\x20" and der[-65] == 4, "unexpected EC key layout from openssl"
    keys.append((d, pub, der))
    check("p256 public key of an OpenSSL key", ask("p256pub", d), pub)
# every value near the two ends of the allowed range, where the multiplication's special
# cases lie, values around fractions of the order, and random ones
special = list(range(6, 80)) + list(range(N - 80, N - 5))
for frac in (N // 2, N // 4, 3 * N // 4, N // 3, 2**255, 2**256 - N, N - 2**224):
    special += [frac - 2, frac - 1, frac, frac + 1, frac + 2]
special += [255, 256, 2**32 - 1, 2**32, 2**64, 2**128 - 1] + [rnd.randrange(6, N - 5) for _ in range(40)]
for k in special:
    x, y = ec_mul(k)
    check("p256 public key of %s" % (hex(k)[:20]), ask("p256pub", k.to_bytes(32, "big")), x.to_bytes(32, "big") + y.to_bytes(32, "big"))
for k in (0, 1, 2, 3, 4, 5, N - 5, N - 4, N - 3, N - 1, N, N + 1, 2**256 - 1):
    check("p256 refuses the key %s" % hex(k)[:20], ask("p256pub", k.to_bytes(32, "big")), "FAIL")

# ---------------------------------------------------------------------
print("crypto: ECDSA signatures (verified by OpenSSL; compared with RFC 6979 done in Python)")


def rfc6979_sign(d, h):
    """ECDSA with the deterministic nonce of RFC 6979, with Python integers."""
    x = int.from_bytes(d, "big")
    z = int.from_bytes(h, "big")
    h1 = (z % N).to_bytes(32, "big")
    v, k = b"\x01" * 32, b"\x00" * 32
    k = hmac.new(k, v + b"\x00" + d + h1, hashlib.sha256).digest()
    v = hmac.new(k, v, hashlib.sha256).digest()
    k = hmac.new(k, v + b"\x01" + d + h1, hashlib.sha256).digest()
    v = hmac.new(k, v, hashlib.sha256).digest()
    while True:
        v = hmac.new(k, v, hashlib.sha256).digest()
        cand = int.from_bytes(v, "big")
        if 6 <= cand <= N - 6:      # the stack leaves out a handful of values at each end
            r = ec_mul(cand)[0] % N
            s = pow(cand, -1, N) * (z + r * x) % N
            if r and s:
                return r.to_bytes(32, "big") + s.to_bytes(32, "big")
        k = hmac.new(k, v + b"\x00", hashlib.sha256).digest()
        v = hmac.new(k, v, hashlib.sha256).digest()


def der_int(b):
    b = b.lstrip(b"\x00") or b"\x00"
    if b[0] & 0x80:
        b = b"\x00" + b
    return b"\x02" + bytes([len(b)]) + b


def der_sig(rs):
    body = der_int(rs[:32]) + der_int(rs[32:])
    return b"\x30" + bytes([len(body)]) + body


for i, (d, pub, der) in enumerate(keys):
    pub_pem = openssl("ec", "-inform", "DER", "-in", path("k.der", der), "-pubout", "-out", path("pub.pem"))
    hashes = [rb(32) for _ in range(3)]
    if i == 0:      # hashes at the edges: zero, all ones (above the group order), the order itself
        hashes += [bytes(32), b"\xff" * 32, N.to_bytes(32, "big"), (N - 1).to_bytes(32, "big"), (N + 1).to_bytes(32, "big")]
    for h in hashes:
        sig = ask("ecdsa", d, h)
        check("ecdsa matches RFC 6979 done in Python", sig, rfc6979_sign(d, h))
        if isinstance(sig, bytes) and len(sig) == 64:
            r = subprocess.run(["openssl", "pkeyutl", "-verify", "-pubin", "-inkey", path("pub.pem"), "-in", path("h.bin", h),
                                "-sigfile", path("sig.der", der_sig(sig))], capture_output=True)
            check("OpenSSL accepts the signature", b"Verified Successfully" in r.stdout, True)
            bad = bytearray(sig)
            bad[rnd.randrange(64)] ^= 1
            r = subprocess.run(["openssl", "pkeyutl", "-verify", "-pubin", "-inkey", path("pub.pem"), "-in", path("h.bin", h),
                                "-sigfile", path("sig.der", der_sig(bytes(bad)))], capture_output=True)
            check("OpenSSL rejects it with one bit changed", b"Verified Successfully" in r.stdout, False)
# RFC 6979 appendix A.2.5, P-256 with SHA-256, message "sample" (typed in from memory of the RFC)
d = bytes.fromhex("c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721")
check("RFC 6979 A.2.5 \"sample\"", ask("ecdsa", d, hashlib.sha256(b"sample").digest()),
      bytes.fromhex("efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
                    "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8"))
check("ecdsa refuses a key of zero", ask("ecdsa", bytes(32), rb(32)), "FAIL")
check("ecdsa refuses a key above the order", ask("ecdsa", b"\xff" * 32, rb(32)), "FAIL")

# ---------------------------------------------------------------------
print("crypto: comparison helper")
a = rb(40)
check("equal", ask("equal", a, a), "1")
for i in (0, 20, 39):
    b = bytearray(a)
    b[i] ^= 0x80
    check("differs at byte %d" % i, ask("equal", a, bytes(b)), "0")

tool.stdin.close()
tool.wait()
for name in os.listdir(tmp):
    os.unlink(os.path.join(tmp, name))
os.rmdir(tmp)
print("%d checks, %d failures" % (checks, failures))
sys.exit(1 if failures else 0)
