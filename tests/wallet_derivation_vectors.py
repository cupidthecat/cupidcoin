#!/usr/bin/env python3
"""Compare test derivation profiles with RFC 5869 using Python HMAC."""
import hashlib
import hmac
import struct
import subprocess
import sys


def expected():
    # These are public disposable fixtures, never usable wallet recovery material.
    roots = (bytes(range(48)), bytes(255 - i for i in range(48)), bytes(48))
    for network, salt in ((0x43555052, b"CupidCoin/regtest-wallet-root/v1"),
                          (0x43555049, b"CupidCoin/private-test-wallet-root/v1"),
                          (0x43555054, b"CupidCoin/testnet-v1-wallet-root/v1")):
        for root in roots:
            prk = hmac.digest(salt, root, hashlib.sha384)
            for account in (0, 1, 255, 256, 0x12345678, 0xffffffff):
                for purpose in (0, 1):
                    for index in (0, 1, 255, 256, 65536, 0x87654321, 0xffffffff):
                        info = struct.pack("<IHIBI", network, 1, account, purpose, index)
                        yield hmac.digest(prk, info + b"\x01", hashlib.sha384)[:32].hex()


def main():
    actual = subprocess.run([sys.argv[1]], check=True, capture_output=True, text=True).stdout.splitlines()
    reference = list(expected())
    if actual != reference:
        raise SystemExit("test-wallet derivation differs from independent RFC 5869 computation")
    if len(set(actual)) != len(reference):
        raise SystemExit("distinct root/path fixture produced a repeated seed")
    print(f"{len(reference)} independently derived seeds match; all fixture paths are distinct")


if __name__ == "__main__":
    main()
