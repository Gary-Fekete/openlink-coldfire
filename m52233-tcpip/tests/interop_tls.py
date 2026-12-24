#!/usr/bin/env python3
"""HTTPS (the web server over the stack's TLS 1.3) against real clients:
OpenSSL's s_client, curl and Python's ssl module, on a TAP device in a
private network namespace (run by: make interop-tls). Needs openssl; curl
is used if present.

The stack is built with the address and undefined-behaviour sanitizers, so
a memory error provoked by any of the hostile inputs below ends the stack's
process, and the test that follows it fails.
"""
import hashlib
import http.client
import os
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import time

HOST = "10.99.0.1"
STACK = "10.99.0.2"
bad = 0
tmp = tempfile.mkdtemp(prefix="tls-test-")


def check(label, ok, detail=""):
    global bad
    print("  %s: %s%s" % (label, "ok" if ok else "FAILED", (" (" + detail + ")") if detail else ""), flush=True)
    if not ok:
        bad += 1


def sh(cmd, **kw):
    return subprocess.run(cmd, shell=True, capture_output=True, text=True, **kw)


def path(name):
    return os.path.join(tmp, name)


def start_stack(extra_env, log):
    env = dict(os.environ, TLS_CERT=path("cert.der"), TLS_KEY=KEY)
    env.update(extra_env)
    p = subprocess.Popen(["./build/tap_stack", "tap0", STACK, "255.255.255.0", "600"],
                         env=env, stdout=open(log, "w"), stderr=subprocess.STDOUT)
    time.sleep(0.8)
    return p


def s_client(extra, request=b"GET / HTTP/1.1\r\nHost: 10.99.0.2\r\nConnection: close\r\n\r\n", timeout=15):
    r = subprocess.run(["openssl", "s_client", "-connect", STACK + ":443", "-CAfile", path("cert.pem"),
                        "-verify_return_error", "-ign_eof"] + extra, input=request, capture_output=True, timeout=timeout)
    return r.returncode, r.stdout.decode("latin1") + r.stderr.decode("latin1")


def context():
    ctx = ssl.create_default_context(cafile=path("cert.pem"))
    ctx.minimum_version = ssl.TLSVersion.TLSv1_3
    return ctx


def https_get(target, ctx=None, headers=None):
    c = http.client.HTTPSConnection(STACK, 443, timeout=15, context=ctx or context())
    c.request("GET", target, headers=headers or {})
    r = c.getresponse()
    data = r.read()
    c.close()
    return r, data


def raw_tcp(data, wait=3.0, first_only=False):
    """Send bytes to port 443 as they are; return what comes back: all of
    it until the server closes, or (first_only) just the first answer,
    after which we hang up."""
    s = socket.create_connection((STACK, 443), timeout=wait)
    try:
        s.sendall(data)
        got = b""
        while True:
            b = s.recv(4096)
            if not b:
                break
            got += b
            if first_only:
                break
    except OSError:
        pass
    finally:
        s.close()
    return got


def client_hello():
    """A real ClientHello, as Python's ssl module (OpenSSL) makes it."""
    inc, out = ssl.MemoryBIO(), ssl.MemoryBIO()
    obj = context().wrap_bio(inc, out, server_hostname=STACK)
    try:
        obj.do_handshake()
    except ssl.SSLWantReadError:
        pass
    return out.read()


class ManualTls:
    """A TLS connection driven by hand over a plain socket, so that what
    goes on the wire can be tampered with."""

    def __init__(self):
        self.sock = socket.create_connection((STACK, 443), timeout=15)
        self.inc, self.out = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.obj = context().wrap_bio(self.inc, self.out, server_hostname=STACK)
        while True:
            try:
                self.obj.do_handshake()
                break
            except ssl.SSLWantReadError:
                self.flush()
                self.inc.write(self.sock.recv(65536))
        self.flush()

    def flush(self, tamper=None):
        data = self.out.read()
        if data:
            self.sock.sendall(tamper(data) if tamper else data)

    def send(self, data, tamper=None):
        self.obj.write(data)
        self.flush(tamper)

    def recv(self):
        """Decrypted data until the server closes; ('alert', text) if it sent one."""
        got = b""
        self.sock.settimeout(8)
        while True:
            try:
                piece = self.obj.read(65536)
                if not piece:
                    return got, None        # the server said goodbye
                got += piece
                continue
            except ssl.SSLWantReadError:
                pass
            except ssl.SSLZeroReturnError:
                return got, None
            except ssl.SSLError as e:
                return got, str(e)
            try:
                chunk = self.sock.recv(65536)
            except OSError as e:
                return got, "socket: %s" % e
            if not chunk:
                return got, "closed without a goodbye"
            self.inc.write(chunk)

    def close(self):
        self.sock.close()


def main():
    global KEY
    os.chdir(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    sh("ip tuntap add dev tap0 mode tap && ip addr add %s/24 dev tap0 && ip link set tap0 up && ip link set lo up" % HOST)

    # a key and a self-signed certificate for the stack, made by OpenSSL
    sh("openssl ecparam -genkey -name prime256v1 -noout -out %s" % path("key.pem"))
    sh('openssl req -new -x509 -key %s -sha256 -days 3650 -subj "/CN=tapdev" '
       '-addext "subjectAltName=IP:%s,DNS:coldfire" -out %s' % (path("key.pem"), STACK, path("cert.pem")))
    sh("openssl x509 -in %s -outform DER -out %s" % (path("cert.pem"), path("cert.der")))
    der = subprocess.run(["openssl", "ec", "-in", path("key.pem"), "-outform", "DER"], capture_output=True).stdout
    KEY = der[7:39].hex()
    big = bytes((i * 7 + i // 251) & 255 for i in range(100000))

    # (these tests make failing handshakes by the hundred: no throttling here; it has its own part below)
    stack = start_stack({"TLS_THROTTLE": "0"}, "build/interop-tls-stack.log")

    print("--- TLS 1.3 handshake, checked by OpenSSL")
    t0 = time.time()
    rc, out = s_client(["-tls1_3"])
    check("OpenSSL connects and verifies the certificate", rc == 0 and "Verification: OK" in out, "%.2f s" % (time.time() - t0))
    check("TLS 1.3 with ChaCha20-Poly1305", "TLSv1.3" in out and "TLS_CHACHA20_POLY1305_SHA256" in out)
    check("signed with ECDSA P-256", "Peer signature type: ecdsa_secp256r1_sha256" in out)
    check("key exchange X25519", "X25519" in out or "x25519" in out)
    check("the page arrives", "<h1>It works</h1>" in out and "HTTP/1.1 200 OK" in out)
    for i in range(5):
        rc, out = s_client(["-tls1_3"])
        if rc != 0 or "Verification: OK" not in out:
            check("handshake number %d" % (i + 2), False)
    # a client that does not trust the certificate must be able to tell
    rc, out = s_client(["-tls1_3", "-CAfile", "/etc/ssl/certs/ca-certificates.crt"])
    check("a client without our certificate refuses it", rc != 0 and "verify error" in out.lower())

    if shutil.which("curl"):
        print("--- HTTPS with curl")
        B = "https://%s" % STACK
        ca = "--cacert %s" % path("cert.pem")
        r = sh("curl -s -m 20 %s -o /dev/null -w '%%{http_code} %%{content_type} %%{size_download} %%{ssl_verify_result}' %s/" % (ca, B))
        check("GET /", r.stdout == "200 text/html; charset=utf-8 141 0", r.stdout)
        r = subprocess.run("curl -s -m 30 %s %s/big" % (ca, B), shell=True, capture_output=True)
        check("GET /big (100 kB)", r.stdout == big, "%d bytes" % len(r.stdout))
        r = sh("curl -s -m 20 %s '%s/api/add?a=40&b=2'" % (ca, B))
        check("a query", r.stdout == "42\n", repr(r.stdout))
        r = sh("curl -s -m 20 %s -d 'posted over tls' %s/api/echo" % (ca, B))
        check("POST", r.stdout == "posted over tls", repr(r.stdout))
        r = sh("curl -s -m 20 %s -o /dev/null -w '%%{http_code}' %s/nothing" % (ca, B))
        check("unknown page", r.stdout == "404", r.stdout)
        r = sh("curl -s -m 20 %s -I %s/big" % (ca, B))
        check("HEAD", "Content-Length: 100000" in r.stdout and "Connection: keep-alive" in r.stdout)
        r = sh("curl -sv -m 30 %s -o /dev/null -o /dev/null -o /dev/null %s/ %s/api/status %s/big 2>&1" % (ca, B, B, B))
        reused = r.stdout.count("Re-using existing") + r.stdout.count("Reusing existing")
        check("three requests on one connection", reused == 2, "%d re-uses reported by curl" % reused)
        r = sh("curl -s -m 20 %s -o /dev/null -w '%%{http_code}' -H 'Origin: https://evil.example' -d x %s/api/echo" % (ca, B))
        check("POST from another site's page refused", r.stdout == "403", r.stdout)
        r = sh("curl -s -m 20 %s -H 'Origin: https://%s' -d own %s/api/echo" % (ca, STACK, B))
        check("POST from the device's own page", r.stdout == "own", repr(r.stdout))
        r = sh("curl -s -m 20 %s -o /dev/null -w '%%{http_code}' -H 'Origin: http://%s' -d x %s/api/echo" % (ca, STACK, B))
        check("POST from its plain-HTTP page refused over HTTPS", r.stdout == "403", r.stdout)
        r = sh("curl -s -m 20 -o /dev/null -w '%%{http_code}' %s/" % B)
        check("curl without our certificate refuses to talk", r.returncode == 60, "exit %d" % r.returncode)

    print("--- HTTPS with Python's ssl module")
    r, data = https_get("/")
    check("GET / with the certificate verified", r.status == 200 and b"<h1>It works</h1>" in data)
    r, data = https_get("/big")
    check("GET /big (100 kB)", data == big, "%d bytes" % len(data))
    c = http.client.HTTPSConnection(STACK, 443, timeout=15, context=context())
    ok = 0
    t0 = time.time()
    for i in range(200):
        c.request("GET", "/api/add?a=%d&b=1" % i)
        r = c.getresponse()
        ok += r.status == 200 and r.read() == b"%d\n" % (i + 1) and r.getheader("Connection") == "keep-alive"
    dt = time.time() - t0
    check("200 requests on one connection", ok == 200, "%.2f s, %.0f a second" % (dt, 200 / dt))
    c.request("POST", "/api/echo", body=b"x" * 400)
    r = c.getresponse()
    check("POST with a body on the kept connection", r.status == 200 and r.read() == b"x" * 400)
    c.request("GET", "/nothing")
    r = c.getresponse()
    r.read()
    c.request("GET", "/")
    r2 = c.getresponse()
    check("an error answer does not end the connection", r.status == 404 and r2.status == 200 and b"It works" in r2.read())
    c.request("GET", "/", headers={"Connection": "close"})
    r = c.getresponse()
    check("'Connection: close' is honoured", r.getheader("Connection") == "close" and b"It works" in r.read())
    c.close()

    # one connection at a time: a second client is turned away while the first is open
    c = http.client.HTTPSConnection(STACK, 443, timeout=15, context=context())
    c.request("GET", "/")
    c.getresponse().read()
    try:
        https_get("/")
        second = "served"
    except OSError as e:
        second = type(e).__name__
    check("a second client while one is connected is turned away", second != "served", second)
    c.close()
    time.sleep(0.3)
    r, data = https_get("/")
    check("and gets in once the first has gone", r.status == 200)

    print("--- clients that cannot be served")
    rc, out = s_client(["-tls1_2"])
    check("a TLS 1.2 client is told the version is not supported", rc != 0 and "protocol version" in out.lower(), out.strip().splitlines()[-1][:80] if out.strip() else "")
    rc, out = s_client(["-tls1_3", "-ciphersuites", "TLS_AES_128_GCM_SHA256"])
    check("a client without ChaCha20-Poly1305 gets a handshake failure", rc != 0 and "handshake failure" in out.lower())
    rc, out = s_client(["-tls1_3", "-groups", "P-256"])
    check("a client without X25519 gets a handshake failure", rc != 0 and "handshake failure" in out.lower())
    rc, out = s_client(["-tls1_3", "-sigalgs", "rsa_pss_rsae_sha256"])
    check("a client that takes only RSA signatures gets a handshake failure", rc != 0 and "handshake failure" in out.lower())
    got = raw_tcp(b"GET / HTTP/1.1\r\nHost: x\r\n\r\n")
    check("plain HTTP sent to the TLS port gets an alert", got[:1] == b"\x15", got[:7].hex())
    got = raw_tcp(os.urandom(600))
    check("random bytes are answered with an alert or silence", got == b"" or got[:1] == b"\x15", got[:7].hex())
    r, data = https_get("/")
    check("still serving after those", r.status == 200)

    print("--- damaged handshakes")
    hello = client_hello()
    check("a real ClientHello to work from", hello[:1] == b"\x16" and len(hello) > 200, "%d bytes" % len(hello))
    got = raw_tcp(hello, wait=6.0, first_only=True)
    check("an untouched one is answered with a ServerHello", got[:1] == b"\x16" and got[5:6] == b"\x02", got[:6].hex())
    replies = {"alert": 0, "nothing": 0, "serverhello": 0, "other": 0}
    import random
    rnd = random.Random(1)
    for i in range(400):
        h = bytearray(hello)
        kind = rnd.randrange(4)
        if kind == 0:
            h[rnd.randrange(len(h))] ^= 1 << rnd.randrange(8)
        elif kind == 1:
            h = h[:rnd.randrange(1, len(h))]
        elif kind == 2:
            at = rnd.randrange(5, len(h))
            h[at:at] = bytes(rnd.getrandbits(8) for _ in range(rnd.randrange(1, 40)))
        else:
            for _ in range(rnd.randrange(2, 12)):
                h[rnd.randrange(len(h))] = rnd.getrandbits(8)
        got = raw_tcp(bytes(h), wait=0.25 if kind == 1 else 1.0, first_only=True)
        if got[:1] == b"\x15":
            replies["alert"] += 1
        elif got == b"":
            replies["nothing"] += 1
        elif got[:1] == b"\x16":
            replies["serverhello"] += 1
        else:
            replies["other"] += 1
    check("400 damaged ClientHellos: none answered with anything but an alert, silence or a ServerHello",
          replies["other"] == 0, str(replies))
    r, data = https_get("/")
    check("still serving after those", r.status == 200 and stack.poll() is None)

    print("--- damaged records after the handshake")
    m = ManualTls()
    m.send(b"GET / HTTP/1.1\r\nHost: 10.99.0.2\r\nConnection: close\r\n\r\n")
    data, err = m.recv()
    check("a hand-driven connection works", b"It works" in data and err is None, str(err))
    m.close()
    for what, tamper in (("a changed byte in the ciphertext", lambda d: d[:20] + bytes([d[20] ^ 1]) + d[21:]),
                         ("a changed byte in the tag", lambda d: d[:-1] + bytes([d[-1] ^ 0x80])),
                         ("a changed length in the record header", lambda d: d[:4] + bytes([d[4] ^ 1]) + d[5:]),
                         ("a record cut short", lambda d: d[:5] + d[6:])):
        m = ManualTls()
        m.send(b"GET / HTTP/1.1\r\nHost: 10.99.0.2\r\n\r\n", tamper)
        data, err = m.recv()
        check("%s: refused, nothing served" % what, data == b"" and err is not None, str(err)[:70])
        m.close()
    m = ManualTls()
    m.send(b"GET / HTTP/1.1\r\nHost: 10.99.0.2\r\nX-Padding: " + b"a" * 3000 + b"\r\n\r\n")
    data, err = m.recv()
    check("a record longer than the stack takes: refused", data == b"" and err is not None and "RECORD_OVERFLOW" in str(err).upper().replace(" ", "_"), str(err)[:70])
    m.close()
    # the same record sent twice must not be accepted the second time
    m = ManualTls()
    m.obj.write(b"GET / HTTP/1.1\r\nHost: 10.99.0.2\r\n\r\n")
    rec = m.out.read()
    m.sock.sendall(rec + rec)
    data, err = m.recv()
    check("a replayed record: the first is answered, the copy ends the connection",
          data.count(b"HTTP/1.1 200 OK") == 1 and err is not None, str(err)[:70])
    m.close()
    r, data = https_get("/")
    check("still serving after those", r.status == 200 and stack.poll() is None)

    stack.terminate()
    stack.wait()
    log = open("build/interop-tls-stack.log").read()
    check("no sanitizer report from the stack", "ERROR" not in log and "runtime error" not in log)

    print("--- HTTPS with the web password")
    stack = start_stack({"HTTP_USER": "admin", "HTTP_PASSWORD": "pass-Word:123", "TLS_THROTTLE": "0"},
                        "build/interop-tls-stack2.log")
    ctx = context()
    r, _ = https_get("/", ctx)
    check("no password: 401, and the browser is asked", r.status == 401 and r.getheader("WWW-Authenticate", "").startswith("Basic"))
    import base64
    good = {"Authorization": "Basic " + base64.b64encode(b"admin:pass-Word:123").decode()}
    wrong = {"Authorization": "Basic " + base64.b64encode(b"admin:nope").decode()}
    r, data = https_get("/", ctx, good)
    check("right password", r.status == 200)
    # as a browser does it: asked on the connection, answers on the same one
    c = http.client.HTTPSConnection(STACK, 443, timeout=15, context=ctx)
    c.request("GET", "/")
    r1 = c.getresponse()
    r1.read()
    c.request("GET", "/", headers=good)
    r2 = c.getresponse()
    body = r2.read()
    check("asked and answered on one connection (no second handshake)", r1.status == 401 and r2.status == 200 and b"It works" in body
          and r1.getheader("Connection") == "keep-alive")
    c.request("GET", "/", headers=wrong)
    r3 = c.getresponse()
    r3.read()
    c.request("GET", "/", headers=good)
    r4 = c.getresponse()
    r4.read()
    check("wrong password, then the right one held off", r3.status == 401 and r4.status == 429)
    c.close()
    stack.terminate()
    stack.wait()

    print("--- clients that do not finish their handshakes are made to wait")
    for last in range(21, 27):
        sh("ip addr add 10.99.0.%d/24 dev tap0" % last)
    stack = start_stack({}, "build/interop-tls-stack3.log")

    def attempt(source=None):
        """'served', or how the connection failed"""
        try:
            raw = socket.create_connection((STACK, 443), timeout=10, source_address=(source, 0) if source else None)
            s = context().wrap_socket(raw, server_hostname=STACK)
            s.sendall(b"GET / HTTP/1.1\r\nHost: 10.99.0.2\r\nConnection: close\r\n\r\n")
            data = b""
            while True:
                part = s.recv(4096)
                if not part:
                    break
                data += part
            s.close()
            return "served" if b"It works" in data else "no page"
        except (OSError, ssl.SSLError) as e:
            return type(e).__name__

    def spoil(source=None):
        """A handshake that fails: plain text where a ClientHello belongs"""
        s = socket.create_connection((STACK, 443), timeout=5, source_address=(source, 0) if source else None)
        try:
            s.sendall(b"GET / HTTP/1.1\r\n\r\n")
            s.recv(100)
        except OSError:
            pass
        s.close()
        time.sleep(0.15)

    check("a client that has done nothing wrong is served", attempt() == "served")
    spoil()
    again = attempt()
    check("after one unfinished handshake the same address is turned away at once", again != "served", again)
    time.sleep(1.1)
    check("... and served a second later", attempt() == "served")
    spoil()
    time.sleep(1.1)
    spoil()
    time.sleep(1.2)
    early = attempt()
    time.sleep(1.0)
    late = attempt()
    check("after two in a row the wait is two seconds", early != "served" and late == "served", "%s, then %s" % (early, late))
    spoil()
    time.sleep(1.1)
    check("a completed handshake clears the record: one failure again costs one second",
          attempt() == "served")
    for last in range(21, 26):
        spoil("10.99.0.%d" % last)
    fresh = attempt("10.99.0.26")
    time.sleep(1.2)
    fresh_later = attempt("10.99.0.26")
    check("failures from more addresses than are remembered: an address not seen before waits too",
          fresh != "served" and fresh_later == "served", "%s, then %s" % (fresh, fresh_later))
    stack.terminate()
    stack.wait()
    log = open("build/interop-tls-stack3.log").read()
    waited = [int(x) for x in __import__("re").findall(r"(\d+) made to wait", log)]
    check("the stack counted the three connections it made wait, and no sanitizer report",
          waited == [3] and "ERROR" not in log and "runtime error" not in log, str(waited))

    for name in os.listdir(tmp):
        os.unlink(os.path.join(tmp, name))
    os.rmdir(tmp)
    print("INTEROP TLS: %s" % ("all passed" if bad == 0 else "FAILED (%d)" % bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
