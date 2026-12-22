#!/usr/bin/env python3
"""Validate signatures produced by sla_challenge_check with public RSA math."""
import hashlib
import subprocess
import sys


def mgf1(seed: bytes, length: int) -> bytes:
    out = b""
    counter = 0
    while len(out) < length:
        out += hashlib.sha256(seed + counter.to_bytes(4, "big")).digest()
        counter += 1
    return out[:length]


def xor(a: bytes, b: bytes) -> bytes:
    return bytes(x ^ y for x, y in zip(a, b))


def main() -> int:
    exe = sys.argv[1] if len(sys.argv) > 1 else "tests/sla_challenge_check"
    text = subprocess.check_output([exe], text=True)
    vals = dict(line.split("=", 1) for line in text.splitlines() if "=" in line)
    key_src = open("source/CoreCompat/sla_constants.inc").read()
    consts = {}
    for line in key_src.splitlines():
        if line.startswith("static const char kSla"):
            name = line.split()[3].split("[", 1)[0]
            consts[name] = line.split('"')[1]
    e = 65537

    # BROM path: undo output byte-pair swap, then check PKCS#1 v1.5 padding
    # around the first 16 bytes of the (also stale-byte-swapped) challenge.
    brom_sig = bytes.fromhex(vals["BROM_HEX"])
    swapped = bytearray(brom_sig)
    for i in range(0, len(swapped) - 1, 2):
        swapped[i], swapped[i + 1] = swapped[i + 1], swapped[i]
    n = int(consts["kSlaBromModulusHex"], 16)
    em = pow(int.from_bytes(swapped, "big"), e, n).to_bytes(256, "big")
    ch = bytearray.fromhex(vals["BROM_CHALLENGE_HEX"])
    for i in range(0, 31, 2):
        ch[i], ch[i + 1] = ch[i + 1], ch[i]
    want = b"\x00\x01" + b"\xff" * (256 - 3 - 16) + b"\x00" + bytes(ch[:16])
    if em != want:
        print("BROM RSA padding mismatch")
        return 1

    # DA path: PKCS#1 OAEP with SHA-256 for both message and MGF1.
    da_sig = bytes.fromhex(vals["DA_HEX"])
    n = int(consts["kSlaDaModulusHex"], 16)
    em = pow(int.from_bytes(da_sig, "big"), e, n).to_bytes(256, "big")
    masked_seed = em[1:33]
    masked_db = em[33:]
    seed = xor(masked_seed, mgf1(masked_db, 32))
    db = xor(masked_db, mgf1(seed, 256 - 33))
    lhash = hashlib.sha256(b"").digest()
    sep = db.find(b"\x01", 32)
    if em[0] != 0 or db[:32] != lhash or sep < 0 or any(db[32:sep]):
        print("DA OAEP structure mismatch")
        return 2
    if db[sep + 1:] != bytes.fromhex(vals["DA_CHALLENGE_HEX"]):
        print("DA OAEP message mismatch")
        return 3
    if vals.get("FEATURE_CONFIG") != "2":
        print("SLA_Feature_Config mismatch")
        return 4
    print("RESULT=PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
