#!/usr/bin/env python3
# Copyright (c) 2026 The Dobbscoin Developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Offline signer for (BOB) network alerts.

Nodes never sign alerts and never hold the alert private key. Sign on an
offline machine with this script, carry the hex it prints to any node, and run

    dobbscoin-cli submitalert <hex>

The node checks the signature against its chain's alert public key, then shows
and relays the alert. Old (BOB) 0.14 nodes relay and show the same message:
the format is the 0.14 line's "alert" message, byte for byte.

  signalert.py sign   --network main --keyfile alert.pem --id 12 --message "..." [options]
  signalert.py final  --network main --keyfile alert.pem    (key-compromised alert, see below)
  signalert.py decode <hex> [--network main | --pubkey <hex>]
  signalert.py pubkey --keyfile alert.pem

The key file may be a PEM EC private key (SEC1 "EC PRIVATE KEY" or unencrypted
PKCS#8 "PRIVATE KEY", as written by `openssl ecparam -genkey -name secp256k1`)
or a file holding the 32-byte key as 64 hex digits. The key is never taken on
the command line. Before signing, the key's public key must equal the alert
key of --network (or --pubkey); otherwise nothing is signed.

Pure Python 3, no dependencies. ECDSA over secp256k1 with RFC 6979 nonces and
low-S signatures.
"""
import argparse
import base64
import hashlib
import hmac
import json
import struct
import sys
import time

ALERT_PUBKEYS = {
    "main": "0462c75c92104a819d251049c47bfe03f78320af2acf7598f315ef152ec9001ff7f4cc48bc6b53c746e02d83d376614066063b819aa3d3dfaa6050ef39ca761af8",
    "test": "048abf4042cd25ae93ba2a1a9e9e71a41640515c396a94fc4ab902e692683282f28e6697dcdb6fce14acad407213131a941e3f720a203e0fffc5b1c79fe02a2e84",
    "regtest": "04c9509d0904f07a5df3e229a8b16d27888a8728064bc3070eeb6ca84d3afec76fcc30bfea76a61c3d0e93bf64b2cf7d41f6fa1cdc1c689a3d313b4021cc2b5958",
}
INT_MAX = 2**31 - 1
MAX_ALERT_SIZE = 8192  # src/alert.h
FINAL_ALERT_TEXT = "URGENT: Alert key compromised, upgrade required"

# --- secp256k1 -------------------------------------------------------------

P = 2**256 - 2**32 - 977
N = 0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFFEBAAEDCE6AF48A03BBFD25E8CD0364141
G = (0x79BE667EF9DCBBAC55A06295CE870B07029BFCDB2DCE28D959F2815B16F81798,
     0x483ADA7726A3C4655DA4FBFC0E1108A8FD17B448A68554199C47D08FFB10D4B8)


def _add(a, b):
    if a is None:
        return b
    if b is None:
        return a
    if a[0] == b[0]:
        if (a[1] + b[1]) % P == 0:
            return None
        lam = 3 * a[0] * a[0] * pow(2 * a[1], P - 2, P) % P
    else:
        lam = (b[1] - a[1]) * pow(b[0] - a[0], P - 2, P) % P
    x = (lam * lam - a[0] - b[0]) % P
    return (x, (lam * (a[0] - x) - a[1]) % P)


def _mul(k, pt=G):
    r = None
    while k:
        if k & 1:
            r = _add(r, pt)
        pt = _add(pt, pt)
        k >>= 1
    return r


def pubkey_of(d, compressed=False):
    x, y = _mul(d)
    if compressed:
        return bytes([2 + (y & 1)]) + x.to_bytes(32, "big")
    return b"\x04" + x.to_bytes(32, "big") + y.to_bytes(32, "big")


def decode_pubkey(b):
    if len(b) == 65 and b[0] == 4:
        pt = (int.from_bytes(b[1:33], "big"), int.from_bytes(b[33:], "big"))
    elif len(b) == 33 and b[0] in (2, 3):
        x = int.from_bytes(b[1:], "big")
        y = pow((x * x * x + 7) % P, (P + 1) // 4, P)
        if (y & 1) != (b[0] & 1):
            y = P - y
        pt = (x, y)
    else:
        raise ValueError("bad public key")
    if (pt[1] * pt[1] - pt[0] ** 3 - 7) % P != 0:
        raise ValueError("public key not on curve")
    return pt


def _rfc6979_k(d, h):
    x = d.to_bytes(32, "big")
    m = (int.from_bytes(h, "big") % N).to_bytes(32, "big")
    V, K = b"\x01" * 32, b"\x00" * 32
    K = hmac.new(K, V + b"\x00" + x + m, hashlib.sha256).digest()
    V = hmac.new(K, V, hashlib.sha256).digest()
    K = hmac.new(K, V + b"\x01" + x + m, hashlib.sha256).digest()
    V = hmac.new(K, V, hashlib.sha256).digest()
    while True:
        V = hmac.new(K, V, hashlib.sha256).digest()
        k = int.from_bytes(V, "big")
        if 1 <= k < N:
            return k
        K = hmac.new(K, V + b"\x00", hashlib.sha256).digest()
        V = hmac.new(K, V, hashlib.sha256).digest()


def _der_int(v):
    b = v.to_bytes((v.bit_length() + 8) // 8, "big")  # leading 0 keeps it positive
    return b"\x02" + bytes([len(b)]) + b


def sign(d, h):
    """DER low-S ECDSA signature of the 32-byte hash h."""
    e = int.from_bytes(h, "big")
    k = _rfc6979_k(d, h)
    r = _mul(k)[0] % N
    s = pow(k, N - 2, N) * (e + r * d) % N
    if r == 0 or s == 0:
        raise RuntimeError("bad nonce")
    if s > N // 2:
        s = N - s
    body = _der_int(r) + _der_int(s)
    return b"\x30" + bytes([len(body)]) + body


def verify(pub, h, sig):
    try:
        if sig[0] != 0x30 or sig[1] != len(sig) - 2 or sig[2] != 2:
            return False
        lr = sig[3]
        r = int.from_bytes(sig[4:4 + lr], "big")
        if sig[4 + lr] != 2:
            return False
        ls = sig[5 + lr]
        s = int.from_bytes(sig[6 + lr:6 + lr + ls], "big")
        if 6 + lr + ls != len(sig):
            return False
        pt = decode_pubkey(pub)
    except (IndexError, ValueError):
        return False
    if not (1 <= r < N and 1 <= s < N):
        return False
    w = pow(s, N - 2, N)
    R = _add(_mul(int.from_bytes(h, "big") * w % N), _mul(r * w % N, pt))
    return R is not None and R[0] % N == r


def dsha256(b):
    return hashlib.sha256(hashlib.sha256(b).digest()).digest()

# --- key files -------------------------------------------------------------


def _der(b, i=0):
    """One DER TLV at b[i:]: (tag, value, next index)."""
    tag, ln = b[i], b[i + 1]
    i += 2
    if ln & 0x80:
        n = ln & 0x7F
        ln = int.from_bytes(b[i:i + n], "big")
        i += n
    return tag, b[i:i + ln], i + ln


def _der_seq(b):
    out, i = [], 0
    while i < len(b):
        tag, val, i = _der(b, i)
        out.append((tag, val))
    return out


SECP256K1_OID = bytes.fromhex("2b8104000a")


def _sec1_privkey(der):
    tag, body, _ = _der(der)
    items = _der_seq(body)
    if tag != 0x30 or items[0] != (0x02, b"\x01") or items[1][0] != 0x04:
        raise ValueError("not a SEC1 EC private key")
    for t, v in items[2:]:
        if t == 0xA0 and _der(v)[1] != SECP256K1_OID:
            raise ValueError("EC key is not on secp256k1")
    return items[1][1]


def load_privkey(path):
    text = open(path, "rb").read().decode("ascii", "strict").strip()
    if text.startswith("-----BEGIN"):
        if "ENCRYPTED" in text:
            raise SystemExit("encrypted PEM: decrypt it first (openssl ec -in key.pem -out plain.pem), offline")
        blocks = {}
        cur = None
        for line in text.splitlines():
            line = line.strip()
            if line.startswith("-----BEGIN "):
                cur = line[11:-5]
                blocks[cur] = ""
            elif line.startswith("-----END "):
                cur = None
            elif cur is not None:
                blocks[cur] += line
        if "EC PRIVATE KEY" in blocks:
            raw = _sec1_privkey(base64.b64decode(blocks["EC PRIVATE KEY"]))
        elif "PRIVATE KEY" in blocks:
            tag, body, _ = _der(base64.b64decode(blocks["PRIVATE KEY"]))
            items = _der_seq(body)
            algo = _der_seq(items[1][1])
            if algo[0][1] != bytes.fromhex("2a8648ce3d0201") or algo[1][1] != SECP256K1_OID:
                raise ValueError("PKCS#8 key is not an EC secp256k1 key")
            raw = _sec1_privkey(items[2][1])
        else:
            raise ValueError("no EC private key in PEM file")
    else:
        raw = bytes.fromhex(text)
    if len(raw) > 32:
        raw = raw.lstrip(b"\x00")
    d = int.from_bytes(raw, "big")
    if len(raw) > 32 or not 1 <= d < N:
        raise ValueError("private key out of range")
    return d

# --- alert serialization (src/alert.h, unchanged since the 0.14 line) -----


def ser_compact(n):
    if n < 253:
        return bytes([n])
    if n <= 0xFFFF:
        return b"\xfd" + struct.pack("<H", n)
    if n <= 0xFFFFFFFF:
        return b"\xfe" + struct.pack("<I", n)
    return b"\xff" + struct.pack("<Q", n)


def ser_bytes(b):
    return ser_compact(len(b)) + b


def deser_compact(b, i):
    n = b[i]
    if n < 253:
        return n, i + 1
    w = {253: 2, 254: 4, 255: 8}[n]
    return int.from_bytes(b[i + 1:i + 1 + w], "little"), i + 1 + w


def ser_unsigned_alert(a):
    out = struct.pack("<iqqii", a["version"], a["relayuntil"], a["expiration"], a["id"], a["cancel"])
    out += ser_compact(len(a["setcancel"])) + b"".join(struct.pack("<i", n) for n in sorted(set(a["setcancel"])))
    out += struct.pack("<ii", a["minver"], a["maxver"])
    subs = sorted(set(s.encode() for s in a["subver"]))
    out += ser_compact(len(subs)) + b"".join(ser_bytes(s) for s in subs)
    out += struct.pack("<i", a["priority"])
    for field, limit in (("comment", 65536), ("statusbar", 256), ("reserved", 256)):
        b = a[field].encode()
        if len(b) > limit:
            raise SystemExit("%s is %d bytes; the limit is %d" % (field, len(b), limit))
        out += ser_bytes(b)
    return out


def deser_unsigned_alert(b):
    a = {}
    a["version"], a["relayuntil"], a["expiration"], a["id"], a["cancel"] = struct.unpack_from("<iqqii", b, 0)
    i = 28
    n, i = deser_compact(b, i)
    a["setcancel"] = [struct.unpack_from("<i", b, i + 4 * k)[0] for k in range(n)]
    i += 4 * n
    a["minver"], a["maxver"] = struct.unpack_from("<ii", b, i)
    i += 8
    n, i = deser_compact(b, i)
    a["subver"] = []
    for _ in range(n):
        ln, i = deser_compact(b, i)
        a["subver"].append(b[i:i + ln].decode("utf-8", "replace"))
        i += ln
    a["priority"] = struct.unpack_from("<i", b, i)[0]
    i += 4
    for field in ("comment", "statusbar", "reserved"):
        ln, i = deser_compact(b, i)
        a[field] = b[i:i + ln].decode("utf-8", "replace")
        i += ln
    return a


def make_alert(fields, d):
    msg = ser_unsigned_alert(fields)
    sig = sign(d, dsha256(msg))
    raw = ser_bytes(msg) + ser_bytes(sig)
    if len(msg) + len(sig) > MAX_ALERT_SIZE:
        raise SystemExit("alert is %d bytes; nodes accept at most %d" % (len(msg) + len(sig), MAX_ALERT_SIZE))
    return raw


def decode_alert(raw):
    n, i = deser_compact(raw, 0)
    msg = raw[i:i + n]
    i += n
    n, i = deser_compact(raw, i)
    sig = raw[i:i + n]
    if i + n != len(raw):
        raise ValueError("trailing data after alert")
    return msg, sig


def alert_hash_hex(msg):
    return dsha256(msg)[::-1].hex()  # as uint256::GetHex(), what the node prints

# --- command line ----------------------------------------------------------


def expected_pubkey(args):
    if getattr(args, "pubkey", None):
        return bytes.fromhex(args.pubkey)
    if getattr(args, "network", None):
        return bytes.fromhex(ALERT_PUBKEYS[args.network])
    return None


def checked_key(args):
    d = load_privkey(args.keyfile)
    want = expected_pubkey(args)
    if want is None:
        raise SystemExit("say which key to expect: --network main|test|regtest or --pubkey <hex>")
    if decode_pubkey(want) != _mul(d):
        raise SystemExit("this key is NOT the alert key for %s; nothing signed" %
                         (args.network if not args.pubkey else "--pubkey"))
    return d


def emit(raw, fields, want):
    msg, sig = decode_alert(raw)
    assert verify(want, dsha256(msg), sig)
    assert deser_unsigned_alert(msg) == {k: (sorted(set(v)) if k in ("setcancel", "subver") else v)
                                         for k, v in fields.items()}
    sys.stderr.write("alert %s id=%d priority=%d expires %s, relayed until %s\n  \"%s\"\n" % (
        alert_hash_hex(msg), fields["id"], fields["priority"],
        time.strftime("%Y-%m-%d %H:%M:%SZ", time.gmtime(fields["expiration"])) if fields["expiration"] < 2**40 else fields["expiration"],
        time.strftime("%Y-%m-%d %H:%M:%SZ", time.gmtime(fields["relayuntil"])) if fields["relayuntil"] < 2**40 else fields["relayuntil"],
        fields["statusbar"]))
    print(raw.hex())


def cmd_sign(args):
    d = checked_key(args)
    now = args.now if args.now is not None else int(time.time())
    if "<" in args.message or ">" in args.message:
        sys.stderr.write("note: EndTimes strips '<' and '>' from the message when showing it\n")
    fields = {
        "version": 1,
        "relayuntil": args.relayuntil if args.relayuntil is not None else now + int(args.relay_hours * 3600),
        "expiration": args.expiration if args.expiration is not None else now + int(args.expire_days * 86400),
        "id": args.id,
        "cancel": args.cancel,
        "setcancel": args.setcancel,
        "minver": args.minver,
        "maxver": args.maxver,
        "subver": args.subver,
        "priority": args.priority,
        "comment": args.comment,
        "statusbar": args.message,
        "reserved": "",
    }
    if args.id == INT_MAX:
        raise SystemExit("id %d is reserved for the final alert: use the 'final' command" % INT_MAX)
    if fields["expiration"] <= now:
        raise SystemExit("expiration is in the past")
    emit(make_alert(fields, d), fields, pubkey_of(d))


def cmd_final(args):
    d = checked_key(args)
    if not args.i_mean_it:
        raise SystemExit("the final alert never expires, cancels every alert, and can never be overridden.\n"
                         "It is for a stolen alert key only. Re-run with --i-mean-it to sign it.")
    fields = {"version": 1, "relayuntil": INT_MAX, "expiration": INT_MAX, "id": INT_MAX,
              "cancel": INT_MAX - 1, "setcancel": [], "minver": 0, "maxver": INT_MAX, "subver": [],
              "priority": INT_MAX, "comment": "", "statusbar": FINAL_ALERT_TEXT, "reserved": ""}
    emit(make_alert(fields, d), fields, pubkey_of(d))


def cmd_decode(args):
    raw = bytes.fromhex(args.hex)
    msg, sig = decode_alert(raw)
    a = deser_unsigned_alert(msg)
    a["hash"] = alert_hash_hex(msg)
    want = expected_pubkey(args)
    if want is not None:
        a["signature_valid"] = verify(want, dsha256(msg), sig)
    else:
        a["signature_valid_for"] = [net for net, k in ALERT_PUBKEYS.items()
                                    if verify(bytes.fromhex(k), dsha256(msg), sig)]
    print(json.dumps(a, indent=2))


def cmd_pubkey(args):
    print(pubkey_of(load_privkey(args.keyfile)).hex())


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)

    def keyopts(p):
        p.add_argument("--keyfile", required=True, help="PEM or hex private key file")
        p.add_argument("--network", choices=sorted(ALERT_PUBKEYS), help="chain whose alert key must match")
        p.add_argument("--pubkey", help="expected alert public key (hex), e.g. a regtest -alertpubkey")

    s = sub.add_parser("sign", help="sign an alert")
    keyopts(s)
    s.add_argument("--id", type=int, required=True, help="alert id; nodes keep one alert per id")
    s.add_argument("--message", required=True, help="text shown to users (max 256 bytes)")
    s.add_argument("--priority", type=int, default=1000, help="highest applicable alert is shown (default 1000)")
    s.add_argument("--cancel", type=int, default=0, help="cancel every alert with id <= this")
    s.add_argument("--setcancel", type=int, action="append", default=[], help="also cancel this id (repeatable)")
    s.add_argument("--minver", type=int, default=0, help="lowest protocol version it applies to (default 0)")
    s.add_argument("--maxver", type=int, default=INT_MAX, help="highest protocol version it applies to (default all)")
    s.add_argument("--subver", action="append", default=[], help="only this user agent, e.g. /EndTimes:0.21.2/ (repeatable)")
    s.add_argument("--comment", default="", help="comment, not shown to users")
    s.add_argument("--relay-hours", type=float, default=24, help="relay to every peer for this long (default 24)")
    s.add_argument("--expire-days", type=float, default=7, help="show for this long (default 7)")
    s.add_argument("--relayuntil", type=int, help="absolute relay-until time (unix)")
    s.add_argument("--expiration", type=int, help="absolute expiration time (unix)")
    s.add_argument("--now", type=int, help="pretend it is this unix time (tests)")
    s.set_defaults(func=cmd_sign)

    f = sub.add_parser("final", help="sign the key-compromised final alert")
    keyopts(f)
    f.add_argument("--i-mean-it", action="store_true")
    f.set_defaults(func=cmd_final)

    d = sub.add_parser("decode", help="decode an alert and check its signature")
    d.add_argument("hex")
    d.add_argument("--network", choices=sorted(ALERT_PUBKEYS))
    d.add_argument("--pubkey")
    d.set_defaults(func=cmd_decode)

    k = sub.add_parser("pubkey", help="print the public key of a key file")
    k.add_argument("--keyfile", required=True)
    k.set_defaults(func=cmd_pubkey)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
