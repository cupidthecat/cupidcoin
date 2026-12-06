#!/usr/bin/env python3
"""Recheck frozen inputs after supervised closure; execute no package or network request."""
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import stat

OUT = Path(__file__).resolve().parent
SPEC_SHA = '79ab5c176bb7d86ca091594e4d33dd624f9b9fbf2d768ea42c0098d2c2bbc798'
FREEZE_SHA = 'ef679c116cba9637b5c73b174c808c15d6491befd8c706b43c7a12cd3e554809'
SOURCE = '3e321eb98998db10019da058881cd97ea0348ef8'
TREE = '81e6b08b5eceb6ff1939cbd2c691c710f8669598'
EPOCH = 1796533493

def sha(path):
    value = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            value.update(chunk)
    return value.hexdigest()

outer_path = OUT / 'supervision-result.json'
if not outer_path.is_file():
    raise SystemExit('Refusing pre-closure verification: supervisor result absent')
outer = json.loads(outer_path.read_text())
first = json.loads((OUT / 'supervised.stdout').read_text().splitlines()[0])
evidence = OUT / Path(first['workdir']).name
inner_path = evidence / 'result.json'
inner = json.loads(inner_path.read_text())
report = {
    'recorded_utc': datetime.now(timezone.utc).isoformat(),
    'execution_spec_sha256': SPEC_SHA,
    'candidate': {'source_revision': SOURCE, 'source_tree': TREE, 'source_date_epoch': EPOCH},
    'inner_result_sha256': sha(inner_path),
    'supervisor_result_sha256': sha(outer_path),
    'inner_passed': inner.get('passed'),
    'supervisor_passed': outer.get('passed'),
    'checked_files': [],
    'findings': [],
    'scope': 'Post-closure byte and identity binding checks. No executable, node, network request or new cryptographic signature verification is performed. The source binding is the frozen candidate and attested package provenance, not a new source rebuild.',
}
findings = report['findings']
if outer.get('timed_out') or outer.get('leftover_process_group'):
    findings.append('Supervisor did not report bounded process-group closure')
if sha(OUT / 'execution-spec.json') != SPEC_SHA:
    findings.append('Original execution spec changed')
spec = json.loads((OUT / 'execution-spec.json').read_text())
if spec.get('candidate', {}).get('source_revision') != SOURCE or spec['candidate'].get('source_tree') != TREE or spec['candidate'].get('source_date_epoch') != EPOCH:
    findings.append('Candidate source/tree/epoch differs')

records = {}
def walk(value):
    if isinstance(value, dict):
        if {'path', 'bytes', 'sha256'} <= set(value):
            path = value['path']
            item = {key: value[key] for key in ('path', 'bytes', 'sha256')}
            if path in records and records[path] != item:
                findings.append('Conflicting frozen records for ' + path)
            records[path] = item
        for item in value.values():
            walk(item)
    elif isinstance(value, list):
        for item in value:
            walk(item)
walk(spec)
report['unique_spec_artifacts'] = len(records)
for name, expected in spec['controls'].items():
    for directory in (OUT, evidence):
        path = directory / name
        records[str(path)] = {'path': str(path), 'sha256': expected}
for name, expected in spec['binaries'].items():
    path = Path(spec['binary_directory']) / name
    records[str(path)] = {'path': str(path), **expected}
for path, expected in ((OUT / 'execution-spec.json', SPEC_SHA),
                       (evidence / 'execution-spec.json', SPEC_SHA),
                       (OUT / 'freeze-receipt.json', FREEZE_SHA)):
    records[str(path)] = {'path': str(path), 'sha256': expected}
for key, filename in (('package_identity', 'release-package-identity.json'),
                      ('attestation_bundle', 'package-attestation.jsonl'),
                      ('attestation_verification', 'retained-bundle-verification.json')):
    records[str(evidence / filename)] = {'path': str(evidence / filename),
        'sha256': spec['artifacts'][key]['sha256'], 'bytes': spec['artifacts'][key]['bytes']}

for name, expected in sorted(records.items()):
    path = Path(name)
    row = {'path': name, 'expected': expected}
    try:
        if not stat.S_ISREG(path.lstat().st_mode):
            raise ValueError('expected an ordinary regular file')
        row['actual'] = {'bytes': path.stat().st_size, 'sha256': sha(path)}
        if row['actual']['sha256'] != expected['sha256'] or ('bytes' in expected and row['actual']['bytes'] != expected['bytes']):
            raise ValueError('frozen byte identity differs')
        row['passed'] = True
    except Exception as failure:
        row['passed'] = False
        row['error'] = f'{type(failure).__name__}: {failure}'
        findings.append(name + ': ' + row['error'])
    report['checked_files'].append(row)
try:
    from qualification_inputs import load_inputs
    loaded = load_inputs(OUT)
    if loaded['spec_sha256'] != SPEC_SHA or loaded['source_revision'] != SOURCE:
        raise ValueError('Loader returned a different binding')
    report['frozen_loader_validation'] = True
except Exception as failure:
    report['frozen_loader_validation'] = False
    findings.append('Loader: ' + f'{type(failure).__name__}: {failure}')
report['passed'] = not findings
target = OUT / 'post-run-input-verification.json'
with target.open('x') as stream:
    stream.write(json.dumps(report, indent=2) + '\n')
print(json.dumps({'passed': report['passed'], 'checked_files': len(report['checked_files']),
    'unique_spec_artifacts': report['unique_spec_artifacts'], 'findings': findings,
    'receipt': str(target), 'sha256': sha(target)}, indent=2))
raise SystemExit(0 if report['passed'] else 1)
