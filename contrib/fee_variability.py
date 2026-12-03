"""Reproduce the terminal-subsidy sensitivity study from historical Bitcoin blocks."""
# Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
import argparse
import csv
import hashlib
import io
import json
from fractions import Fraction
from pathlib import Path
from urllib.request import Request, urlopen


ROOT = Path(__file__).resolve().parents[1]
ARCHIVE = ROOT / "docs/benchmarks/bitcoin-fee-windows"
WINDOW = 144
# End hashes checked through the independent Esplora block-height lookup.
ANCHORS = {
    839856: "0000000000000000000172014ba58d66455762add0512355ad651207918494ab",
    840000: "0000000000000000000271f0220f5f5995b33dbf5034d9f8be3c3258f98f0c03",
    850000: "00000000000000000001040d448b8d75ea5a9f571fa479682f7b022443a11d84",
}
FIELDS = ("height", "header", "transactions", "fees_sats", "claimed_sats")


def hash256(data):
    return hashlib.sha256(hashlib.sha256(data).digest()).digest()


def payout(raw, height):
    """Return the stripped coinbase txid and payout from an archived transaction."""
    stream = io.BytesIO(raw)

    def take(size):
        value = stream.read(size)
        if len(value) != size:
            raise ValueError("truncated coinbase")
        return value

    def count():
        first = take(1)[0]
        if first < 253:
            return first
        width = 1 << (first - 252)
        value = int.from_bytes(take(width), "little")
        if value < {2: 253, 4: 65536, 8: 2**32}[width] or value > len(raw):
            raise ValueError("invalid coinbase field count")
        return value

    version = take(4)
    has_witness = raw[4:6] == b"\0\x01"
    if has_witness:
        take(2)
    base_start = stream.tell()
    if count() != 1 or take(36) != bytes(32) + b"\xff" * 4:
        raise ValueError("expected coinbase input")
    script = take(count())
    # All three sampled height ranges use a three-byte positive BIP 34 height.
    if script[:4] != b"\x03" + height.to_bytes(3, "little"):
        raise ValueError("coinbase height mismatch")
    take(4)
    total = 0
    for _ in range(count()):
        total += int.from_bytes(take(8), "little")
        take(count())
    base_end = stream.tell()
    if has_witness:
        for _ in range(count()):
            take(count())
    lock_time = take(4)
    if stream.read(1):
        raise ValueError("trailing coinbase bytes")
    return hash256(version + raw[base_start:base_end] + lock_time), total


def sample_heights(rows):
    return {rows[0]["height"], rows[-1]["height"],
            min(rows, key=lambda row: row["fees_sats"])["height"],
            max(rows, key=lambda row: row["fees_sats"])["height"]}


def verify(rows, proofs):
    expected_heights = [h for start in ANCHORS for h in range(start, start + WINDOW)]
    if [row["height"] for row in rows] != expected_heights:
        raise ValueError("unexpected or missing block heights")
    by_height = {r["height"]: r for r in rows}
    previous_hash = b""
    previous_height = -1
    samples = set()
    for start, anchor in ANCHORS.items():
        segment = [by_height[h] for h in range(start, start + WINDOW)]
        samples.update(sample_heights(segment))
        for row in segment:
            height = row["height"]
            header = bytes.fromhex(row["header"])
            if len(header) != 80 or (height == previous_height + 1 and header[4:36] != previous_hash):
                raise ValueError("broken Bitcoin header chain")
            bits = int.from_bytes(header[72:76], "little")
            magnitude = bits & 0x7fffff
            target = magnitude * 256**(bits >> 24) // 256**3
            previous_hash = hash256(header)
            if bits & 0x800000 or not 0 < target < 2**256 or int.from_bytes(previous_hash, "little") > target:
                raise ValueError("Bitcoin header fails its encoded target")
            previous_height = height
            subsidy = (50 * 10**8) >> (height // 210000)
            if row["transactions"] < 1 or row["fees_sats"] < 0 or row["claimed_sats"] != subsidy + row["fees_sats"]:
                raise ValueError("reported fees and reward disagree")
        if previous_hash[::-1].hex() != anchor:
            raise ValueError("window does not reach its recorded anchor")
    if len(proofs) != len(samples) or {p["height"] for p in proofs} != samples:
        raise ValueError("missing or duplicate coinbase sample")
    for proof in proofs:
        row = by_height[proof["height"]]
        txid, claimed = payout(bytes.fromhex(proof["raw"]), row["height"])
        if txid[::-1].hex() != proof["txid"] or claimed != row["claimed_sats"]:
            raise ValueError("coinbase payout or transaction ID disagrees")
        if len(proof["merkle"]) != (row["transactions"] - 1).bit_length():
            raise ValueError("wrong length for position-zero coinbase proof")
        root = txid
        for sibling in proof["merkle"]:
            other = bytes.fromhex(sibling)
            if len(other) != 32:
                raise ValueError("invalid proof sibling")
            root = hash256(root + other[::-1])
        if root != bytes.fromhex(row["header"])[36:68]:
            raise ValueError("coinbase proof differs from the header commitment")


def read(directory):
    with (directory / "blocks.csv").open(encoding="ascii", newline="") as stream:
        rows = [{k: v if k == "header" else int(v) for k, v in row.items()} for row in csv.DictReader(stream)]
    proofs = json.loads((directory / "coinbases.json").read_text(encoding="ascii"))
    verify(rows, proofs)
    return rows


def fetch(directory):
    """Fetch public observations, verify them, then write a fresh archive."""
    def get(url):
        request = Request(url, headers={"User-Agent": "CupidCoin-research/0.1"})
        with urlopen(request, timeout=20) as response:
            return response.read()

    rows = []
    proofs = []
    source = "https://blockstream.info/api"
    for start, anchor in ANCHORS.items():
        last = start + WINDOW - 1
        if get(f"{source}/block-height/{last}").decode().strip() != anchor:
            raise ValueError("independent height lookup disagrees with recorded anchor")
        segment = []
        for end in range(last, start - 1, -15):
            page = json.loads(get(f"https://mempool.space/api/v1/blocks/{end}"))
            for b in page:
                if start <= b["height"] <= last:
                    extra = b["extras"]
                    segment.append(dict(height=b["height"], header=extra["header"], transactions=b["tx_count"],
                                        fees_sats=extra["totalFees"], claimed_sats=extra["reward"]))
        segment.sort(key=lambda r: r["height"])
        rows.extend(segment)
        for h in sorted(sample_heights(segment)):
            header = bytes.fromhex(segment[h - start]["header"])
            block = hash256(header)[::-1].hex()
            txid = get(f"{source}/block/{block}/txid/0").decode().strip()
            raw = get(f"{source}/tx/{txid}/hex").decode().strip()
            branch = json.loads(get(f"{source}/tx/{txid}/merkle-proof"))
            if branch["block_height"] != h or branch["pos"] != 0:
                raise ValueError("unexpected coinbase proof position")
            proofs.append(dict(height=h, txid=txid, raw=raw, merkle=branch["merkle"]))
    verify(rows, proofs)
    directory.mkdir(parents=True, exist_ok=False)
    with (directory / "blocks.csv").open("w", newline="", encoding="ascii") as stream:
        writer = csv.DictWriter(stream, fieldnames=FIELDS, lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)
    (directory / "coinbases.json").write_text(json.dumps(proofs, indent=2) + "\n", encoding="ascii", newline="\n")


def report(rows):
    """Use the same fee shape for each pair of terminal subsidy candidates."""
    for start in ANCHORS:
        fees = sorted(r["fees_sats"] for r in rows if start <= r["height"] < start + WINDOW)
        total = sum(fees)
        if not total:
            raise ValueError("cannot normalize a window with zero total fees")
        # Nearest rank at 10%, and the richest ceil(n/10) blocks.
        n = len(fees)
        decile = (n + 9) // 10
        top_share = Fraction(sum(fees[-decile:]), total)
        print(f"{start}-{start+n-1}: fees_sats={total} zero={fees.count(0)} top_{decile}_share={float(top_share):.6f}")
        for mean in (Fraction(1, 100), Fraction(1, 10), Fraction(1)):
            low = mean * fees[decile - 1] * n / total
            floor = Fraction(1, 10)
            rewards = [mean * fee * n / total for fee in fees]
            cap_low_count = sum(2 * r < mean for r in rewards)
            floor_low_count = sum(2 * (r + floor) < mean + floor for r in rewards)
            print(f"mean={float(mean):.2f} p10_cap={float(low):.8f} p10_floor={float(low + floor):.8f} "
                  f"below_half_mean_cap={cap_low_count} below_half_mean_floor={floor_low_count}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fetch", type=Path, help="collect and verify observations in a new directory")
    parser.add_argument("--archive", type=Path, default=ARCHIVE, help="read and verify an existing archive")
    args = parser.parse_args()
    if args.fetch:
        fetch(args.fetch)
    report(read(args.fetch or args.archive))
