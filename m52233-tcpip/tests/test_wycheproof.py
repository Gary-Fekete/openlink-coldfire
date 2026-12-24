#!/usr/bin/env python3
"""
Runs the stack's cryptography against the Project Wycheproof test vectors
(https://github.com/C2SP/wycheproof): collections of the awkward cases in
which implementations have gone wrong before, with the right answer or
"must be refused" for each.

    python3 tests/test_wycheproof.py <crypto_tool> <directory with the .json files>

`make test-wycheproof` builds the tool, fetches the files when they are
not there yet, and runs this.

What applies to this stack: X25519, ChaCha20-Poly1305, HMAC-SHA-256 and
HKDF-SHA-256. Wycheproof's ECDSA vectors are signatures to be verified;
the stack only signs, so they have nothing to run against (its signatures
are checked against OpenSSL in tests/test_crypto.py).
"""
import json
import os
import subprocess
import sys

tool = subprocess.Popen([sys.argv[1]], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
vectors = sys.argv[2]
failures = []
checks = 0


def ask(*words):
    tool.stdin.write(" ".join(w if w else "-" for w in words) + "\n")
    tool.stdin.flush()
    return tool.stdout.readline().strip()


def check(ok, name, tc, detail):
    global checks
    checks += 1
    if not ok:
        failures.append("%s, test %s (%s): %s" % (name, tc["tcId"], tc.get("comment", ""), detail))


def load(name):
    with open(os.path.join(vectors, name)) as f:
        return json.load(f)


def blank(x):
    return "" if x == "-" else x


# ---- X25519 ----
name = "x25519_test.json"
counts = {"valid": 0, "acceptable": 0, "refused": 0}
for group in load(name)["testGroups"]:
    for tc in group["tests"]:
        got = ask("x25519", tc["private"], tc["public"])
        if tc["result"] == "valid":
            check(got == tc["shared"], name, tc, "got %s, expected %s" % (got, tc["shared"]))
        else:
            # "acceptable": the answer given, or a refusal where the shared
            # secret would be all zeros (which this stack refuses, as TLS 1.3 says to)
            zero = set(tc["shared"]) == {"0"}
            check(got == tc["shared"] or (got == "ZERO" and zero), name, tc,
                  "got %s, expected %s" % (got, tc["shared"]))
            counts["refused"] += got == "ZERO"
        counts[tc["result"]] += 1
print("X25519: %d valid and %d acceptable vectors (%d of them all-zero results, refused)" % (
    counts["valid"], counts["acceptable"], counts["refused"]))

# ---- ChaCha20-Poly1305 ----
name = "chacha20_poly1305_test.json"
counts = {"valid": 0, "invalid": 0, "skipped": 0}
for group in load(name)["testGroups"]:
    for tc in group["tests"]:
        if group["ivSize"] != 96 or group["tagSize"] != 128 or group["keySize"] != 256:
            # the stack's functions take a 12-byte nonce and nothing else:
            # a nonce of another length cannot even be passed to them
            counts["skipped"] += 1
            continue
        if tc["result"] == "valid":
            got = ask("seal", tc["key"], tc["iv"], tc["aad"], tc["msg"])
            check(got == tc["ct"] + tc["tag"], name, tc, "seal gave %s" % got)
            got = blank(ask("open", tc["key"], tc["iv"], tc["aad"], tc["ct"], tc["tag"]))
            check(got == tc["msg"], name, tc, "open gave %s" % got)
        else:
            got = ask("open", tc["key"], tc["iv"], tc["aad"], tc["ct"], tc["tag"])
            check(got == "FAIL", name, tc, "a message that must be refused gave %s" % got)
        counts[tc["result"]] += 1
print("ChaCha20-Poly1305: %d valid vectors sealed and opened, %d invalid ones refused, "
      "%d with a nonce length the functions cannot take" % (counts["valid"], counts["invalid"], counts["skipped"]))

# ---- HMAC-SHA-256 ----
name = "hmac_sha256_test.json"
counts = {"valid": 0, "invalid": 0}
for group in load(name)["testGroups"]:
    for tc in group["tests"]:
        got = ask("hmac", tc["key"], tc["msg"])[:len(tc["tag"])]
        if tc["result"] == "valid":
            check(got == tc["tag"], name, tc, "got %s, expected %s" % (got, tc["tag"]))
        else:
            check(got != tc["tag"], name, tc, "a wrong tag equals the computed one")
        counts[tc["result"]] += 1
print("HMAC-SHA-256: %d valid tags reproduced (some truncated), %d wrong tags differ" % (
    counts["valid"], counts["invalid"]))

# ---- HKDF-SHA-256 ----
name = "hkdf_sha256_test.json"
counts = {"valid": 0, "invalid": 0}
for group in load(name)["testGroups"]:
    for tc in group["tests"]:
        prk = ask("hkdf_extract", tc["salt"], tc["ikm"])
        if tc["result"] == "valid":
            got = blank(ask("hkdf_expand", prk, tc["info"], "%04x" % tc["size"]))
            check(got == tc["okm"], name, tc, "got %s..., expected %s..." % (got[:32], tc["okm"][:32]))
        else:
            # more output than HKDF allows (255 hashes): must not be produced
            got = ask("hkdf_expand", prk, tc["info"], "%04x" % min(tc["size"], 65535))
            check(got == "FAIL", name, tc, "%d bytes asked for, which HKDF cannot give, and got %d" % (
                tc["size"], len(blank(got)) // 2))
        counts[tc["result"]] += 1
print("HKDF-SHA-256: %d valid outputs reproduced, %d impossible lengths" % (counts["valid"], counts["invalid"]))

tool.stdin.close()
for f in failures[:20]:
    print("FAILED:", f)
print("%d checks, %d failures" % (checks, len(failures)))
sys.exit(1 if failures else 0)
