"""Compare native ASERT with the Python integer study and pinned upstream vectors."""

import argparse
import hashlib
from pathlib import Path
import random
import runpy
import subprocess


ROOT = Path(__file__).resolve().parents[1]
WIDE_LIMIT = 0x3100FFFF
UINT64_MAX = 2**64 - 1


def synthetic_vectors(study):
    asert, decode, encode = (study[name] for name in ("asert", "decode", "encode"))

    def row(height, timestamp, origin, spacing, half_life, anchor, limit):
        target = asert(decode(anchor), timestamp - origin - spacing * height, half_life, decode(limit))
        return height, timestamp, origin, spacing, half_life, anchor, limit, anchor if height == 0 else encode(target)

    # Vary all 16-bit fractions on both sides of zero. With a half-life of
    # 65,536 seconds the signed fixed-point exponent equals the time error.
    origin = 2**20
    anchor = 0x2F010000
    for error in range(-65536, 65536):
        yield row(1, origin + 1 + error, origin, 1, 65536, anchor, WIDE_LIMIT)

    for anchor in (0x01010000, 0x20012345, 0x300FFFFF, WIDE_LIMIT):
        for height, timestamp, origin, spacing, half_life in (
            (0, 0, 0, 600, 3600),
            (1, 0, UINT64_MAX, 1, 1),
            (1, UINT64_MAX, 0, 1, 1),
            (1, 0, UINT64_MAX, 1, UINT64_MAX),
            (1, UINT64_MAX, 0, 1, UINT64_MAX),
            (UINT64_MAX - 1, UINT64_MAX, 0, UINT64_MAX, 1),
            (UINT64_MAX - 1, UINT64_MAX, 0, 1, 172800),
            (1, 1, 0, 512, 1),
            (1, 513, 0, 1, 1),
            (1, 385, 0, 1, 1),
        ):
            yield row(height, timestamp, origin, spacing, half_life, anchor, WIDE_LIMIT)

    rng = random.Random(384)
    for _ in range(4096):
        spacing = rng.randrange(1, 3601)
        height = rng.randrange(1, 2**48)
        origin = rng.randrange(0, 2**48)
        half_life = rng.randrange(1, 2**32)
        error = rng.randrange(-513 * half_life, 513 * half_life)
        timestamp = max(0, origin + spacing * height + error)
        anchor_target = rng.randrange(1, decode(WIDE_LIMIT) + 1) >> rng.randrange(0, 383)
        anchor = encode(max(1, anchor_target))
        yield row(height, timestamp, origin, spacing, half_life, anchor, WIDE_LIMIT)


def upstream_vectors(directory, study):
    # The specification's anchor height can be translated to height one.
    # A common offset makes both timestamps nonnegative without changing their difference.
    for entry in (ROOT / "docs/benchmarks/asert-vectors.sha256").read_text().splitlines():
        digest, name = entry.split()
        data = (directory / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != digest:
            raise ValueError(f"{name}: upstream ASERT vector digest differs")
        metadata = {}
        count = 0
        for line in data.decode("ascii").splitlines():
            if line.startswith("##"):
                key, value = line[2:].split(":", 1)
                metadata[key.strip()] = value.strip()
            elif line and not line.startswith("#"):
                iteration, height, timestamp, bits = (int(field, 0) for field in line.split())
                count += 1
                if iteration != count:
                    raise ValueError(f"{name}: unexpected upstream ASERT iteration")
                origin = int(metadata.get("anchor parent time", metadata.get("anchor ancestor time")))
                elapsed = timestamp - origin
                yield (height - int(metadata["anchor height"]) + 1, max(elapsed, 0), max(-elapsed, 0),
                       600, 172800, int(metadata["anchor nBits"], 0), study["REFERENCE_LIMIT_BITS"], bits)
        if count != int(metadata["iterations"]):
            raise ValueError(f"{name}: incomplete upstream ASERT vectors")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checker", type=Path)
    parser.add_argument("--upstream", type=Path)
    args = parser.parse_args()
    study = runpy.run_path(str(ROOT / "contrib/difficulty-study.py"))
    vectors = upstream_vectors(args.upstream, study) if args.upstream else synthetic_vectors(study)
    encoded = "".join(" ".join(map(str, row)) + "\n" for row in vectors)
    subprocess.run([args.checker.resolve()], input=encoded, text=True, check=True)


if __name__ == "__main__":
    main()
