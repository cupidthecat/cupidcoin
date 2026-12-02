"""Check the recorded public proposal with integer accounting independent of Core."""
from pathlib import Path
import subprocess
import sys


def check_study(executable):
    output = subprocess.check_output([executable], text=True)
    lines = output.splitlines()
    base, payment, capacity = map(int, lines[1].split())
    assert (base, payment) == (132 + 4 + 4 + 99, 4 + 5482)
    assert capacity == min((4194304 - base) // payment, 4095, 512)
    interval = 210000
    initial = 50 * 10**8
    cumulative = 0
    assert len(lines[3:]) == initial.bit_length() + 1
    for k, line in enumerate(lines[3:]):
        era, first, last, amount, total = map(int, line.split())
        assert (era, first, last) == (k, max(1, k * interval), (k + 1) * interval - 1)
        assert amount == initial // (2**k)
        cumulative += amount * (last - first + 1)
        assert total == cumulative
    assert cumulative == 2099994997690000
    expected = Path(__file__).resolve().parents[1] / "docs/benchmarks/issuance-proposal.txt"
    assert output == expected.read_text(encoding="ascii")
    script = expected.parents[2] / "contrib/miner-budget.py"
    modeled = subprocess.check_output([sys.executable, script, expected], text=True).splitlines()
    assert modeled[1] == "first_floor_height=1890000 first_height_above_21m=2300656"
    assert modeled[2] == "annual_floor_units_at_600s=525600000000"
    before_floor = sum(initial // (2**era) * interval for era in range(9)) - initial
    crosses = 2_300_656
    floor = 10_000_000
    at_crossing = before_floor + (crosses - 1_890_000 + 1) * floor
    assert at_crossing - floor <= 21_000_000 * 10**8 < at_crossing
    assert len(modeled[4:]) == 12
    for row in modeled[4:]:
        era, count, block_bytes, fixed, tail, fee_fixed, fee_tail = map(int, row.split())
        assert block_bytes == base + count * payment <= 4194304
        assert fixed == initial >> era and tail == max(floor, fixed)
        for reward, fee in [(fixed, fee_fixed), (tail, fee_tail)]:
            assert fee >= 0 and reward + count * fee >= 10**8
            assert fee == 0 or reward + count * (fee - 1) < 10**8


if __name__ == "__main__":
    check_study(sys.argv[1])
