#!/usr/bin/env python3
"""Evaluate difficulty rules offline over synthetic timestamps and fixed work."""

import argparse
import json
import math
from pathlib import Path
import random

SPACING = 600
INTERVAL = 2016
HALF_LIVES = (3_600, 21_600, 172_800)
REFERENCE_LIMIT_BITS = 0x1D00FFFF
SYNTHETIC_LIMIT_BITS = 0x300FFFFF
INITIAL_BITS = 0x2F010000
SHOCK_HEIGHT = 256
FINAL_HEIGHT = 4096


def decode(bits):
    size = bits >> 24
    mantissa = bits & 0x7FFFFF
    return mantissa >> (8 * (3 - size)) if size < 3 else mantissa << (8 * (size - 3))


def encode(target):
    size = (target.bit_length() + 7) // 8
    mantissa = target >> (8 * (size - 3)) if size > 3 else target << (8 * (3 - size))
    if mantissa >= 0x800000:
        mantissa >>= 8
        size += 1
    return size << 24 | mantissa


def asert(anchor_target, error_seconds, half_life, limit):
    numerator = error_seconds * 65536
    exponent = abs(numerator) // half_life
    if numerator < 0:
        exponent = -exponent
    shifts, fraction = divmod(exponent, 65536)
    factor = 65536 + ((195766423245049 * fraction + 971821376 * fraction**2
                       + 5127 * fraction**3 + (1 << 47)) >> 48)
    if shifts <= -anchor_target.bit_length():
        return 1
    if shifts >= limit.bit_length():
        return limit
    scaled = anchor_target * factor
    shifts -= 16
    target = scaled >> -shifts if shifts < 0 else scaled << shifts
    return max(1, min(target, limit))


def verify_vectors(directory):
    limit = decode(REFERENCE_LIMIT_BITS)
    counts = {}
    for run in range(1, 13):
        path = directory / f"run{run:02}"
        metadata = {}
        count = 0
        for line in path.read_text(encoding="ascii").splitlines():
            if line.startswith("##"):
                name, value = line[2:].split(":", 1)
                metadata[name.strip()] = value.strip()
            elif line and not line.startswith("#"):
                iteration, height, time, bits = (int(field, 0) for field in line.split())
                if iteration != count + 1:
                    raise ValueError(f"{path.name}: unexpected iteration {iteration}")
                anchor_time = metadata.get("anchor parent time", metadata.get("anchor ancestor time"))
                error = time - int(anchor_time) - SPACING * (height - int(metadata["anchor height"]) + 1)
                target = asert(decode(int(metadata["anchor nBits"], 0)), error, 172_800, limit)
                if encode(target) != bits:
                    raise ValueError(f"{path.name} row {iteration}: {encode(target):#010x} != {bits:#010x}")
                count += 1
        if count == 0 or count != int(metadata["iterations"]):
            raise ValueError(f"{path.name}: vector row count mismatch")
        counts[path.name] = count
    return counts


def verify_384_bit_boundaries():
    limit = decode(SYNTHETIC_LIMIT_BITS)
    anchor = decode(INITIAL_BITS)
    half_life = 3_600
    cases = (
        (anchor, 0, anchor),
        (anchor, -half_life, 1 << 367),
        (anchor, half_life, 1 << 369),
        (anchor, -(1 << 63), 1),
        (anchor, 1 << 63, limit),
        (1, -half_life, 1),
        (limit, half_life, limit),
    )
    for target, error, expected in cases:
        if asert(target, error, half_life, limit) != expected:
            raise ValueError(f"384-bit boundary failed for {encode(target):#010x}, {error}")
    return len(cases)


def retarget(height, timestamps, previous, limit):
    if height % INTERVAL:
        return previous
    expected = INTERVAL * SPACING
    elapsed = timestamps[-1] - timestamps[-INTERVAL]
    elapsed = min(4 * expected, max(expected // 4, elapsed))
    return max(1, min(previous * elapsed // expected, limit))


def simulate(hash_rate, half_life, bias_seconds, trace=None):
    initial = decode(INITIAL_BITS)
    limit = decode(SYNTHETIC_LIMIT_BITS)
    # Height 1 is the synthetic ASERT anchor. Height 0 has time zero.
    timestamps = [0, SPACING]
    wall_time = SPACING
    previous = initial
    maximum_wait = 0
    first_near_target = None
    waits_after_shock = []
    for height in range(2, FINAL_HEIGHT + 1):
        if half_life is None:
            target = retarget(height, timestamps, previous, limit)
        else:
            error = timestamps[-1] - (height - 1) * SPACING
            target = asert(initial, error, half_life, limit)
        previous = decode(encode(target))
        rate = hash_rate if height >= SHOCK_HEIGHT else 8
        # Rates use units of 1/8 baseline. Use the exact per-hash success
        # ratio, then round the expected solve time up to integer seconds.
        numerator = SPACING * (initial + 1) * 8
        denominator = (previous + 1) * rate
        wait = (numerator + denominator - 1) // denominator
        wall_time += wait
        sample = sorted(timestamps[-11:])
        median = sample[len(sample) // 2]
        timestamp = max(median + 1, wall_time + (bias_seconds if height >= SHOCK_HEIGHT else 0))
        if timestamp > wall_time + 7200:
            raise ValueError(f"timestamp outside modeled policy at height {height}")
        timestamps.append(timestamp)
        if trace is not None:
            trace.append((height, timestamp, encode(previous)))
        if height >= SHOCK_HEIGHT:
            maximum_wait = max(maximum_wait, wait)
            waits_after_shock.append(wait)
            if first_near_target is None and 540 <= wait <= 660:
                first_near_target = {"height": height, "wall_seconds": sum(waits_after_shock)}
    return {
        "first_post_shock_seconds": waits_after_shock[0],
        "second_post_shock_seconds": waits_after_shock[1],
        "longest_post_shock_seconds": maximum_wait,
        "first_within_10_percent": first_near_target,
        "mean_last_256_seconds": round(sum(waits_after_shock[-256:]) / 256, 3),
        "final_target_bits": f"{encode(previous):08x}",
    }


def partition_branch(seed, share, half_life, duration):
    """Mine from the common height-one anchor until the shared wall-clock cutoff."""
    rng = random.Random(seed)
    initial = decode(INITIAL_BITS)
    limit = decode(SYNTHETIC_LIMIT_BITS)
    target = initial
    stamps = [0, SPACING]
    wall = float(SPACING)
    cutoff = wall + duration
    work = 0
    while True:
        height = len(stamps)
        if half_life is None:
            candidate = retarget(height, stamps, target, limit)
        else:
            error = stamps[-1] - (height - 1) * SPACING
            candidate = asert(initial, error, half_life, limit)
        target = decode(encode(candidate))
        mean = SPACING * (initial + 1) / ((target + 1) * share)
        wall -= mean * math.log1p(-rng.random())
        if wall > cutoff:
            break
        recent = sorted(stamps[-11:])
        timestamp = max(int(wall), recent[len(recent) // 2] + 1)
        if timestamp > int(wall) + 7200:
            raise ValueError("simulated branch exceeded the future-time allowance")
        stamps.append(timestamp)
        work += (1 << 384) // (target + 1)
    return len(stamps) - 2, work


def compare_partitions():
    trials = 64
    duration = 7 * 86400
    result = {}
    for rule, half_life in (("interval", None), ("asert_1h", 3600),
                            ("asert_6h", 21600), ("asert_48h", 172800)):
        lower_hash_wins = 0
        work_ties = 0
        taller_loses = 0
        blocks = [0, 0]
        work_sums = [0, 0]
        for trial in range(trials):
            # Use separate seeded streams for the two branches and reuse them across rules.
            majority_blocks, majority_work = partition_branch(2 * trial, 0.6, half_life, duration)
            minority_blocks, minority_work = partition_branch(2 * trial + 1, 0.4, half_life, duration)
            lower_hash_wins += minority_work > majority_work
            work_ties += minority_work == majority_work
            taller_loses += (majority_blocks - minority_blocks) * (majority_work - minority_work) < 0
            for i, (count, work) in enumerate(((majority_blocks, majority_work),
                                               (minority_blocks, minority_work))):
                blocks[i] += count
                work_sums[i] += work
        result[rule] = {"blocks_60_40": blocks, "credited_work_60_40": work_sums,
                        "lower_hash_share_wins": lower_hash_wins, "work_ties": work_ties,
                        "taller_branch_loses": taller_loses}
    return {"duration_seconds": duration, "trials": trials, "rules": result}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    study = parser.add_mutually_exclusive_group(required=True)
    study.add_argument("--vectors", type=Path, help="directory with upstream run01 through run12")
    study.add_argument("--partitions", action="store_true", help="measure work at a seven-day partition reunion")
    parser.add_argument("--interval-trace", type=Path, help="write the interval-model trace as decimal TSV")
    args = parser.parse_args()
    if args.partitions:
        if args.interval_trace:
            parser.error("--interval-trace requires --vectors")
        print(json.dumps(compare_partitions(), indent=2))
        return
    vectors = verify_vectors(args.vectors)
    strategies = {"interval": None, **{f"asert_{half_life}": half_life for half_life in HALF_LIVES}}
    scenarios = {"rise_8x": (64, 0), "drop_8x": (1, 0), "drop_8x_forward_2h": (1, 7200)}
    results = {
        "upstream_rows": vectors,
        "synthetic_384_bit_boundaries": verify_384_bit_boundaries(),
        "scenarios": {
            name: {label: simulate(rate, half_life, bias) for label, half_life in strategies.items()}
            for name, (rate, bias) in scenarios.items()
        },
    }
    if args.interval_trace is not None:
        with args.interval_trace.open("w", encoding="ascii", newline="\n") as output:
            for name, (rate, bias) in scenarios.items():
                trace = [(0, 0, INITIAL_BITS), (1, SPACING, INITIAL_BITS)]
                simulate(rate, None, bias, trace)
                for height, timestamp, bits in trace:
                    print(name, height, timestamp, bits, sep="\t", file=output)
    print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
