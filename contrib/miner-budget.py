"""Compare hypothetical subsidies in atomic units using the Core study output."""

import argparse
from pathlib import Path


def compare(path, floor, target, occupancy):
    lines = path.read_text(encoding="ascii").splitlines()
    base_bytes, framed_bytes, capacity = map(int, lines[1].split())
    if floor <= 0 or target <= 0 or not occupancy or min(occupancy) < 1 or max(occupancy) > capacity:
        raise ValueError("floor and target must be positive and occupancy must fit the measured block")
    eras = [tuple(map(int, line.split())) for line in lines[3:]]
    first_floor = next(i for i, row in enumerate(eras) if row[3] < floor)
    first_height = eras[first_floor][1]
    before = eras[first_floor - 1][4] if first_floor else 0
    cap = 21_000_000 * 100_000_000
    crossing = first_height + (cap - before) // floor
    print(f"floor_units={floor} gross_target_units={target}")
    print(f"first_floor_height={first_height} first_height_above_21m={crossing}")
    print(f"annual_floor_units_at_600s={floor * (365 * 86400 // 600)}")
    print("era payments bytes fixed_subsidy tail_subsidy fixed_fee_each tail_fee_each")
    # Equal integer fees, rounded up to reach the same chosen gross reward.
    for era in sorted({0, first_floor, min(first_floor + 1, len(eras) - 1), len(eras) - 1}):
        fixed = eras[era][3]
        tail = max(floor, fixed)
        for count in occupancy:
            fixed_fee = (max(0, target - fixed) + count - 1) // count
            tail_fee = (max(0, target - tail) + count - 1) // count
            print(era, count, base_bytes + framed_bytes * count, fixed, tail, fixed_fee, tail_fee)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("study", type=Path)
    parser.add_argument("--floor", type=int, default=10_000_000, help="candidate floor in atomic units")
    parser.add_argument("--target", type=int, default=100_000_000, help="gross reward target in atomic units")
    parser.add_argument("--payments", type=int, nargs="+", default=[16, 128, 512])
    args = parser.parse_args()
    compare(args.study, args.floor, args.target, args.payments)
