#!/usr/bin/env python3
"""Retain complete successful hosted-check records for the exact candidate."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import subprocess

REVISION = '3e321eb98998db10019da058881cd97ea0348ef8'
ROOT = Path(__file__).resolve().parent / 'candidate-3e321eb98998'
RUNS = {
    'core': ('47611299687', 'Core validation', 'push', 3),
    'windows': ('47611299667', 'Windows wallet storage', 'push', 1),
    'macos': ('47611299727', 'macOS wallet storage', 'push', 2),
    'node': ('47611337325', 'Linux testnet packages', 'workflow_dispatch', 3),
    'wallet': ('47611340253', 'Ubuntu testnet wallet packages', 'workflow_dispatch', 5),
}


def main():
    output = ROOT / 'exact-source-checks.json'
    directory = ROOT / 'hosted-checks'
    if output.exists() or directory.exists():
        raise RuntimeError('Hosted-check evidence already exists; do not overwrite')
    captured = {}
    for kind, (run_id, name, event, count) in RUNS.items():
        command = ['gh', 'run', 'view', run_id, '--repo', 'cupidthecat/cupidcoin', '--json',
                   'databaseId,headSha,headBranch,event,status,conclusion,workflowName,jobs,url']
        result = subprocess.run(command, capture_output=True, text=True, check=True, timeout=120)
        run = json.loads(result.stdout)
        actual = (str(run['databaseId']), run['headSha'], run['headBranch'], run['workflowName'],
                  run['event'], run['status'], run['conclusion'])
        if actual != (run_id, REVISION, 'main', name, event, 'completed', 'success'):
            raise RuntimeError(f'{kind}: workflow is not a completed successful exact-source run')
        if len(run['jobs']) != count or any(job['conclusion'] != 'success' for job in run['jobs']):
            raise RuntimeError(f'{kind}: expected all {count} jobs to pass')
        captured[kind] = (run_id, name, event, count, result.stdout.encode('utf-8'), run)
    directory.mkdir()
    records = {}
    for kind, (run_id, name, event, count, raw, run) in captured.items():
        path = directory / (kind + '.json')
        with path.open('xb') as stream:
            stream.write(raw)
        records[kind] = {
            'run_id': run_id, 'workflow_name': name, 'event': event,
            'expected_jobs': count, 'url': run['url'],
            'record': {'relative': 'hosted-checks/' + path.name, 'bytes': len(raw),
                       'sha256': hashlib.sha256(raw).hexdigest()},
        }
    receipt = {
        'source_revision': REVISION,
        'source_tree': '81e6b08b5eceb6ff1939cbd2c691c710f8669598',
        'source_date_epoch': 1796533493, 'source_ref': 'refs/heads/main',
        'captured_at_utc': datetime.now(timezone.utc).isoformat(),
        'applicable_jobs_passed': 14, 'runs': records,
        'scope': 'Unsigned retained GH workflow records; package attestations are verified separately.',
    }
    with output.open('x') as stream:
        stream.write(json.dumps(receipt, indent=2) + '\n')
    print(json.dumps(receipt, indent=2))


if __name__ == '__main__':
    main()
