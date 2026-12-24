#!/usr/bin/env python3
"""
Writes the starting inputs for tests/fuzz_tls.c into a directory: scripts
in the harness's own format (see step() there) that take a connection
through every stage, for the fuzzer to vary.

    python3 tests/fuzz_tls_seeds.py <directory>
"""
import os
import re
import ssl
import sys

out = sys.argv[1]
os.makedirs(out, exist_ok=True)
here = os.path.dirname(os.path.abspath(__file__))
hello = bytes(int(x, 16) for x in re.findall(r"0x([0-9a-f]{2})", open(os.path.join(here, "fuzz_tls_hello.h")).read()))


def big_hello():
    """A ClientHello with everything OpenSSL offers by default: longer than one TCP segment."""
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    inc, outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
    obj = ctx.wrap_bio(inc, outgoing)
    try:
        obj.do_handshake()
    except ssl.SSLWantReadError:
        pass
    return outgoing.read()


def raw(data):
    """Steps that send the bytes as they are."""
    script = b""
    while data:
        if len(data) > 256:
            n = min(len(data) // 6, 200) * 6
            script += bytes([1, n // 6]) + data[:n]
        else:
            n = len(data)
            script += bytes([0, n - 1]) + data
        data = data[n:]
    return script


def record(content_type, data):
    return bytes([3, content_type, len(data) & 255, len(data) >> 8]) + data


HELLO, FINISHED, CCS = b"\x02", b"\x04", b"\x06"
GET = (b"GET / HTTP/1.1\r\nHost: 192.168.50.2\r\nAuthorization: Basic YWRtaW46c2VjcmV0\r\n\r\n")
seeds = {
    "hello": b"\x00" + HELLO,
    "hello-in-pieces": b"\x00" + raw(hello[:5]) + raw(hello[5:40]) + raw(hello[40:]),
    "hello-all-offers": b"\x00" + raw(big_hello()),
    "whole-exchange": b"\x00" + HELLO + CCS + FINISHED + record(23, GET),
    "finished-then-get": b"\x01" + FINISHED + record(23, GET),
    "finished-after-ccs": b"\x01" + CCS + FINISHED,
    "handshake-times-out": b"\x01" + bytes([5, 160]),
    "alert-instead-of-finished": b"\x01" + record(21, b"\x02\x28"),
    "get": b"\x02" + record(23, GET),
    "get-without-password": b"\x02" + record(23, b"GET / HTTP/1.1\r\nHost: 192.168.50.2\r\n\r\n"),
    "get-big": b"\x02" + record(23, GET.replace(b"GET /", b"GET /big")),
    "head": b"\x02" + record(23, GET.replace(b"GET", b"HEAD")),
    "post": b"\x02" + record(23, GET.replace(b"GET /", b"POST /x").replace(b"\r\n\r\n", b"\r\nContent-Length: 5\r\n\r\nhello")),
    "request-in-two-records": b"\x02" + record(23, GET[:20]) + record(23, GET[20:]),
    "two-requests": b"\x02" + record(23, GET) + record(23, GET),
    "padded-record": b"\x02" + record(0, GET + b"\x17" + b"\x00" * 20),
    "key-update": b"\x02" + record(22, b"\x18\x00\x00\x01\x00") + record(23, GET),
    "key-update-both": b"\x02" + record(22, b"\x18\x00\x00\x01\x01") + record(23, GET),
    "close-notify": b"\x02" + record(21, b"\x01\x00"),
    "client-closes": b"\x02" + bytes([7, 0]),
    "client-resets": b"\x02" + bytes([7, 1]),
    "idle": b"\x02" + bytes([5, 200]),
    "plain-http": b"\x00" + raw(b"GET / HTTP/1.1\r\n\r\n"),
    "tls12-hello": b"\x00" + raw(hello.replace(b"\x00\x2b\x00\x03\x02\x03\x04", b"\x00\x2b\x00\x03\x02\x03\x03")),
}
for name, data in seeds.items():
    with open(os.path.join(out, name), "wb") as f:
        f.write(data)
print("%d starting inputs written to %s" % (len(seeds), out))
