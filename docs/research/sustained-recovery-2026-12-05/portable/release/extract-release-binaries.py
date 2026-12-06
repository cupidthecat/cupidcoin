#!/usr/bin/env python3
"""Extract the two exact candidate executables without installing or running them."""

import argparse
import hashlib
import json
from pathlib import Path
import tarfile


ARCHIVE_NAME = "cupidcoin-testnet-v1-linux-x86_64-4d3ed9ecc194.tar.gz"
ARCHIVE_SHA256 = "5049e65b4f23f24bd86895b7e19b1df07f9a74de7212de5f26faf6d9d09773cb"
PREFIX = ARCHIVE_NAME.removesuffix(".tar.gz")
EXECUTABLES = {
    "cupidcoin": (9748032, "ea1ae705cfb3677d851359844f21e2f3e2fdd4673c61ccd5b80879832c1e8924"),
    "cupidcoin-history": (9152112, "c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", required=True, type=Path)
    parser.add_argument("--binary-dir", required=True, type=Path,
                        help="new directory; its parent must already exist")
    args = parser.parse_args()
    if args.archive.name != ARCHIVE_NAME:
        parser.error("retain the candidate archive's exact signed basename")
    with args.archive.open("rb") as source:
        digest = hashlib.sha256()
        while chunk := source.read(1024 * 1024):
            digest.update(chunk)
    if digest.hexdigest() != ARCHIVE_SHA256:
        raise ValueError("Archive differs from the recorded attested candidate")
    payloads = {}
    with tarfile.open(args.archive, "r:gz") as archive:
        members = archive.getmembers()
        for name, (size, expected) in EXECUTABLES.items():
            matches = [member for member in members if member.name == PREFIX + "/bin/" + name]
            if len(matches) != 1 or not matches[0].isfile() or matches[0].size != size:
                raise ValueError("Unexpected executable member: " + name)
            stream = archive.extractfile(matches[0])
            if stream is None:
                raise ValueError("Missing executable data: " + name)
            with stream:
                data = stream.read(size + 1)
            if len(data) != size or hashlib.sha256(data).hexdigest() != expected:
                raise ValueError("Executable bytes differ: " + name)
            payloads[name] = data
    args.binary_dir.mkdir(mode=0o700, exist_ok=False)
    for name, data in payloads.items():
        path = args.binary_dir / name
        with path.open("xb") as destination:
            destination.write(data)
        path.chmod(0o700)
    print(json.dumps({"archive_sha256": ARCHIVE_SHA256,
                      "executables": {name: digest for name, (_, digest) in EXECUTABLES.items()},
                      "executed": False}, indent=2))


if __name__ == "__main__":
    main()
