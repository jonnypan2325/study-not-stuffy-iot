#!/usr/bin/env python3
"""Verify ATECC608A signatures on readings stored in Firebase RTDB (public read).

  python3 tools/verify_signatures.py --host https://PROJECT-default-rtdb.firebaseio.com --boot 25
  add --tamper b0025-s000010 to show that changing that entry's co2_ppm by +100 fails.
"""
import argparse
import hashlib
import json
import sys
import urllib.parse
import urllib.request

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature


def canonical(e):
    return "|".join([
        str(e["device_id"]), str(e["boot"]), str(e["seq"]), str(e["co2_ppm"]),
        f"{e['temp_c']:.1f}", f"{e['humidity_pct']:.1f}", str(e["status"]),
        str(e.get("dev_ts", 0)),
    ])


def load_pubkey(hex128):
    raw = bytes.fromhex(hex128)
    x, y = int.from_bytes(raw[:32], "big"), int.from_bytes(raw[32:], "big")
    return ec.EllipticCurvePublicNumbers(x, y, ec.SECP256R1()).public_key()


def check(pub, e):
    """Returns (ok, reason)."""
    if "msg" not in e or "sig" not in e:
        return False, "unsigned" + (" (sig_err)" if e.get("sig_err") else "")
    try:
        want = canonical(e)
    except (KeyError, TypeError, ValueError) as ex:
        return False, f"missing field {ex}"
    if e["msg"] != want:
        return False, f"msg does not match fields: {want!r}"
    sig = bytes.fromhex(e["sig"])
    der = encode_dss_signature(int.from_bytes(sig[:32], "big"), int.from_bytes(sig[32:], "big"))
    try:
        pub.verify(der, e["msg"].encode(), ec.ECDSA(hashes.SHA256()))
    except InvalidSignature:
        return False, "signature invalid"
    return True, ""


def fetch(url):
    with urllib.request.urlopen(url, timeout=20) as r:
        return json.load(r)


def run(pub, entries, tamper=None):
    bad = 0
    for key in sorted(entries):
        e = dict(entries[key])
        if key == tamper:
            e["co2_ppm"] += 100
            print(f"tampering {key}: co2_ppm {entries[key]['co2_ppm']} -> {e['co2_ppm']}")
        ok, why = check(pub, e)
        bad += not ok
        print(f"{'OK  ' if ok else 'FAIL'} {key} {why}")
    print(f"{len(entries) - bad} OK, {bad} FAIL, {len(entries)} total")
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", required=True, help="RTDB URL, no trailing slash")
    ap.add_argument("--boot", type=int, required=True)
    ap.add_argument("--tamper", metavar="KEY")
    a = ap.parse_args()
    base = a.host.rstrip("/") + "/devices/group12"
    pk = fetch(base + "/pubkey.json")
    fp = hashlib.sha256(bytes.fromhex(pk["pubkey"])).hexdigest()[:16]
    print(f"public key fingerprint {fp} (device reports {pk.get('pubkey_fp')})")
    q = urllib.parse.urlencode({
        "orderBy": '"$key"',
        "startAt": f'"b{a.boot:04d}-"',
        "endAt": f'"b{a.boot:04d}-~"',
    })
    entries = fetch(f"{base}/history.json?{q}") or {}
    sys.exit(1 if run(load_pubkey(pk["pubkey"]), entries, a.tamper) else 0)


if __name__ == "__main__":
    main()
