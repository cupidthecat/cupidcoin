#!/usr/bin/env python3
"""Classify two closed command inventories without executing either workload."""
from collections import Counter
import hashlib
import json
from pathlib import Path

OUT = Path(__file__).resolve().parent
BASE = OUT.parent / 'release-comparison'

def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

def read_run(parent):
    summary_path = parent / 'evidence-summary.json'
    summary = json.loads(summary_path.read_text())
    evidence = Path(summary['evidence'])
    result_path = evidence / 'result.json'
    events_path = evidence / 'events.jsonl'
    result = json.loads(result_path.read_text())
    events = [json.loads(line) for line in events_path.read_text().splitlines()]
    ends = {e['label']: e for e in events if e['kind'] == 'command_end'}
    records = []
    phase = 'preparation'
    cycle = None
    for event in events:
        if event['kind'] == 'phase':
            phase, cycle = event['phase'], event['cycle']
        if event['kind'] != 'command_start':
            continue
        argv = event['argv']
        program = Path(argv[0]).name
        directory = None
        if program == 'cupidcoin-history':
            operation, at = argv[1], 1
        elif program == 'cupidcoin' and argv[1:] == ['--version']:
            operation, at = '--version', 1
        elif program == 'cupidcoin':
            at = 1
            while argv[at].startswith('--'):
                option = argv[at]
                if option in ('--network', '--datadir', '--passphrase-fd', '--restart-anchor'):
                    if option == '--datadir':
                        directory = Path(argv[at + 1]).name
                    at += 2
                elif option in ('--indexed-chain-metadata', '--disk-selected-state', '--allow-omitted-bodies'):
                    at += 1
                else:
                    raise ValueError('Unclassified global option: ' + repr(argv))
            operation = argv[at]
        else:
            raise ValueError('Unclassified binary: ' + repr(argv))
        end = ends[event['label']]
        if end['returncode'] != 0:
            raise ValueError('A command failed: ' + event['label'])
        record = {'label': event['label'], 'program': program, 'operation': operation,
                  'directory_role': directory, 'cycle': cycle, 'phase': phase,
                  'started_t': event['t'], 'ended_t': end['t'], 'seconds': end['seconds'],
                  'argv': argv, 'is_receiver_rpc_info': operation == 'rpc-info' and directory == 'receiver'}
        record['fixed_workload_arguments'] = (argv[at + 1:] if operation == 'mine-worker' else
            argv[at + 3:at + 5] if operation == 'rpc-prepare-payment' else None)
        records.append(record)
    return {'summary_sha256': sha(summary_path), 'result_sha256': sha(result_path),
            'events_sha256': sha(events_path), 'evidence': str(evidence),
            'records': records, 'events': events, 'result': result}

baseline, corrected = read_run(BASE), read_run(OUT)
def kinds(run):
    return Counter((r['program'], r['operation'], r['directory_role']) for r in run['records'])
bc, cc = kinds(baseline), kinds(corrected)
inventory = [{'program': key[0], 'operation': key[1], 'directory_role': key[2],
              'baseline': bc[key], 'corrected': cc[key], 'difference': cc[key] - bc[key]}
             for key in sorted(set(bc) | set(cc), key=lambda k: tuple('' if x is None else x for x in k))]
def poll_phases(run):
    return Counter((r['cycle'], r['phase']) for r in run['records'] if r['is_receiver_rpc_info'])
bp, cp = poll_phases(baseline), poll_phases(corrected)
phase_rows = []
for cycle, phase in sorted(set(bp) | set(cp), key=lambda k: tuple('' if x is None else x for x in k)):
    row = {'cycle': cycle, 'phase': phase, 'baseline': bp[(cycle, phase)],
           'corrected': cp[(cycle, phase)], 'difference': cp[(cycle, phase)] - bp[(cycle, phase)]}
    for name, run in (('baseline', baseline), ('corrected', corrected)):
        matching = [r for r in run['records'] if r['is_receiver_rpc_info'] and r['cycle'] == cycle and r['phase'] == phase]
        row[name + '_interval'] = ({'first_command_start': matching[0]['started_t'],
                                    'last_command_end': matching[-1]['ended_t']} if matching else None)
    phase_rows.append(row)
def non_poll_sequence(run):
    return [(r['program'], r['operation'], r['directory_role'], r['fixed_workload_arguments'])
            for r in run['records'] if not r['is_receiver_rpc_info']]
findings = []
non_poll_equal = non_poll_sequence(baseline) == non_poll_sequence(corrected)
if not non_poll_equal:
    findings.append('Non-receiver-rpc-info kind/role/mining/amount/fee sequence differs')
different = [row for row in inventory if row['difference']]
if different != [{'program': 'cupidcoin', 'operation': 'rpc-info', 'directory_role': 'receiver',
                  'baseline': bp.total(), 'corrected': cp.total(), 'difference': 99}]:
    findings.append('The command-count difference is not exactly 99 receiver rpc-info calls')
if any(row['difference'] and row['phase'] != 'initial-winning-recovery' and not row['phase'].startswith('growth-') for row in phase_rows):
    findings.append('A receiver rpc-info count difference occurs outside initial/growth convergence')
report = {
    'analysis_note': 'The first read-only classifier (Core completed session 44307) stopped before writing reports because it did not parse the already-recorded --disk-selected-state, --restart-anchor and --allow-omitted-bodies startup options. This version recognizes those existing options. No workload, frozen control, result or threshold changed.',
    'scope': 'Closed command-event classification. Counts concern explicitly logged command() calls; RPC monitor subprocesses and header socket probes are separately counted probe events. Fresh fixture addresses, transaction IDs, commitments and file contents differ between runs; this is not an exact argv-byte equivalence or a controlled performance ratio.',
    'baseline': {k: baseline[k] for k in ('summary_sha256', 'result_sha256', 'events_sha256', 'evidence')},
    'corrected': {k: corrected[k] for k in ('summary_sha256', 'result_sha256', 'events_sha256', 'evidence')},
    'counts': {'baseline': len(baseline['records']), 'corrected': len(corrected['records'])},
    'inventory': inventory, 'receiver_rpc_info_by_phase': phase_rows,
    'non_poll_sequence_count': len(non_poll_sequence(corrected)),
    'non_poll_kind_role_mining_amount_fee_sequence_equal': non_poll_equal,
    'baseline_records': baseline['records'], 'corrected_records': corrected['records'],
    'findings': findings,
}
target = OUT / 'command-comparison.json'
with target.open('x') as stream:
    stream.write(json.dumps(report, indent=2) + '\n')
compact = {k: v for k, v in report.items() if k not in ('baseline_records', 'corrected_records')}
compact['full_report_sha256'] = sha(target)
compact_path = OUT / 'command-comparison-summary.json'
with compact_path.open('x') as stream:
    stream.write(json.dumps(compact, indent=2) + '\n')
print(json.dumps({'findings': findings, 'counts': report['counts'], 'different_kinds': different,
    'initial_poll_difference': next(row for row in phase_rows if row['phase'] == 'initial-winning-recovery'),
    'non_poll_sequence_count': report['non_poll_sequence_count'], 'non_poll_sequence_equal': non_poll_equal,
    'report_sha256': sha(target), 'summary_sha256': sha(compact_path)}, indent=2))
raise SystemExit(1 if findings else 0)
