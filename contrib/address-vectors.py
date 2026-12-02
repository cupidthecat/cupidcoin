#!/usr/bin/env python3
"""Reproduce the regtest address fixture with the pinned BIP reference."""
import argparse
import hashlib
from pathlib import Path
import runpy
import sys


REVISION = "7a7d7ab158db7078a333384e0e918c90dbc42917"
PINS = {
    "segwit_addr.py": "2884ce04a36c8374c4249177cd90e91e545ac73b5c9260307bbeb74ae2e9de0f",
    "tests.py": "0d1cee7f1abd8543e13a190ffd87b65f126deb750df72d7d1d75857c3c419e1c",
}


def generate(directory):
    for name, digest in PINS.items():
        if hashlib.sha256((directory / name).read_bytes()).hexdigest() != digest:
            raise ValueError(f"{name} differs from sipa/bech32 revision {REVISION}")
    sys.path.insert(0, str(directory.resolve()))
    import segwit_addr as ref
    examples = runpy.run_path(str(directory / "tests.py"))
    lines = []
    for key in ("VALID_BECH32M", "VALID_BECH32", "INVALID_BECH32", "INVALID_BECH32M"):
        for text in examples[key]:
            action = "generic" if key == "VALID_BECH32M" else "reject-generic"
            lines.append(f"{action} {text.encode('latin1').hex()}")

    def encode(words, prefix="cprt", encoding=ref.Encoding.BECH32M):
        return ref.bech32_encode(prefix, words, encoding)

    def words(owner):
        return [1] + ref.convertbits(owner, 8, 5, True)

    for i in range(16):
        owner = hashlib.sha3_384(b"CupidCoin/address-study/v1" + bytes([i])).digest()
        lines.append(f"owner {owner.hex()} {encode(words(owner))}")

    good = words(owner)
    for data in ([0] + good[1:], [2] + good[1:], [31] + good[1:],
                 good[:-1], good + [0], good[:-1] + [good[-1] | 1], words(bytes(48))):
        lines.append("reject-owner " + encode(data))
    for prefix in ("lab", "bc", "tb", "cpr", "cprtx"):
        lines.append("reject-owner " + encode(good, prefix))
    lines.append("reject-owner " + encode(good, encoding=ref.Encoding.BECH32))

    # Commit to the ordered ASCII outputs for every one-bit owner. Delimit
    # each address so the digest also checks the number of complete messages.
    tag = b"CupidCoin/address-vector/v1"
    digest = hashlib.sha3_384(len(tag).to_bytes(4, "little") + tag)
    for bit in range(384):
        owner = (1 << bit).to_bytes(48, "big")
        digest.update((encode(words(owner)) + "\n").encode("ascii"))
    lines.append("walking-bits " + digest.hexdigest())
    return "\n".join(lines) + "\n"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="pinned upstream ref/python directory")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.write_bytes(generate(args.reference).encode("ascii"))
