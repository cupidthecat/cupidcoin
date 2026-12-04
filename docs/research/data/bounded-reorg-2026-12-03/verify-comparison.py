#!/usr/bin/env python3
"""Check signed inputs, complete-state identities and the allocation control."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('results', nargs='?', type=Path, default=Path(__file__).resolve().parent)
parser.add_argument('--replay-only', action='store_true', help='Check a reproduction with two replay processes per case')
args = parser.parse_args()
archive = Path(__file__).resolve().parent
reference = json.loads((archive / 'comparison.json').read_text())
manifest = json.loads((archive / 'fixture-manifest.json').read_text())
identity_keys = (
    'depth', 'payment_outputs', 'fixture_commitment', 'old_tip', 'old_work', 'old_coins', 'old_history',
    'forward_tip', 'forward_work', 'forward_coins', 'forward_history',
    'reverse_tip', 'reverse_work', 'reverse_coins', 'reverse_history',
)
variants = ('new-replay', 'old-replay') if args.replay_only else ('new-record', 'new-replay', 'old-replay')
allowance = reference['allowance_bytes']

def require(condition, detail):
    if not condition:
        raise ValueError(detail)

samples = []
for fixture, expected in zip(manifest['fixtures'], reference['cases'], strict=True):
    name = fixture['name']
    require(name == expected['name'], f'{name}: inconsistent fixture manifests')
    path = args.results / 'fixtures' / f'{name}.blocks'
    if path.exists():
        payload = path.read_bytes()
    else:
        compressed = path.with_suffix('.blocks.gz').read_bytes()
        require(hashlib.sha256(compressed).hexdigest() == fixture['gzip_sha256'], f'{name}: gzip hash mismatch')
        payload = gzip.decompress(compressed)
    require(len(payload) == fixture['uncompressed_bytes'], f'{name}: fixture length mismatch')
    require(hashlib.sha256(payload).hexdigest() == fixture['sha256'] == expected['fixture_sha256'],
            f'{name}: signed input hash mismatch')
    runs = {}
    for variant in variants:
        lines = (args.results / 'raw' / f'{name}-{variant}.stdout.txt').read_text().splitlines()
        rows = [json.loads(line) for line in lines if line.startswith('{')]
        require(len(rows) == 1, f'{name}/{variant}: expected one completed state sample')
        runs[variant] = rows[0]
        if not args.replay_only:
            require(rows[0] == expected['runs'][variant], f'{name}/{variant}: recorded sample differs from summary')
        for key in identity_keys:
            require(rows[0][key] == expected['runs']['new-replay'][key], f'{name}/{variant}: {key} differs')
        stderr = (args.results / 'raw' / f'{name}-{variant}.stderr.txt').read_text().strip()
        expected_error = ('test failed: recorded signed fixture stays within the same fixed C++ allocation allowance'
                          if variant == 'old-replay' and rows[0]['depth'] == 512 else '')
        require(stderr == expected_error, f'{name}/{variant}: unexpected stderr')
    if not args.replay_only:
        require(runs['new-record'] == runs['new-replay'], f'{name}: record and replay metrics differ')
    new, old = runs['new-replay'], runs['old-replay']
    require(max(new['forward_peak_cpp_bytes'], new['reverse_peak_cpp_bytes']) < allowance,
            f'{name}: new implementation exceeds allocation allowance')
    exit_code = int((args.results / 'raw' / f'{name}-old-exit.txt').read_text())
    if new['depth'] == 512:
        require(exit_code == 1 and max(old['forward_peak_cpp_bytes'], old['reverse_peak_cpp_bytes']) >= allowance,
                f'{name}: baseline does not expose the allocation regression')
    else:
        require(exit_code == 0, f'{name}: short baseline failed')
    samples.append(new)
    print(f"{name}: identical state; new peaks {new['forward_peak_cpp_bytes']}/{new['reverse_peak_cpp_bytes']}, "
          f"baseline {old['forward_peak_cpp_bytes']}/{old['reverse_peak_cpp_bytes']} bytes")
for outputs in (1, 8):
    short, long = [row for row in samples if row['payment_outputs'] == outputs]
    for direction in ('forward', 'reverse'):
        require(long[f'{direction}_peak_cpp_bytes'] <= short[f'{direction}_peak_cpp_bytes'] + 64 * 1024,
                f'outputs={outputs}: new peak grows beyond the permitted depth allowance')
print('All four signed-input controls passed. These counters do not measure process RSS.')
