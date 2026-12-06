#!/usr/bin/env python3
"""Bind the closed Release evidence and immutable profile inputs; run only after closure."""
from contextlib import closing
import hashlib
import json
from pathlib import Path
import sqlite3

OUT = Path(__file__).resolve().parent
RELEASE = OUT.parent / 'release-comparison'
EXPECTED_HELPER = 'e8929338745afbaf1963b0f85a3e9ddfd5a3370b06886ec5c23a31896dd4f667'
EXPECTED_SUPERVISOR = '91ef59a0920bc21d661c011f96d4081818f76f0496fbd8f775feade0449aa555'
EXPECTED_PLAN = '96acddda4cd16b60002016b0a17b5c5eb88d5338004a1c67de9df39757c3a9c4'

def identity(path):
    if path.is_symlink() or not path.is_file():
        raise RuntimeError(f'input is not a regular file: {path}')
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b''):
            digest.update(chunk)
    return {'path':str(path), 'bytes':path.stat().st_size, 'sha256':digest.hexdigest()}

def main():
    supervision_path = RELEASE / 'supervision-result.json'
    supervision = json.loads(supervision_path.read_text())
    if supervision.get('timed_out') or supervision.get('leftover_process_group'):
        raise RuntimeError('Release supervisor did not confirm bounded clean shutdown')
    first = json.loads((RELEASE/'supervised.stdout').read_text().splitlines()[0])
    root = Path(first['workdir'])
    evidence = RELEASE / root.name
    result_path = evidence / 'result.json'
    result = json.loads(result_path.read_text())
    if not result.get('completed') or len(result.get('cycles', [])) != 3:
        raise RuntimeError('expected completed three-cycle Release evidence before profiling')
    if supervision['returncode'] != (0 if result['passed'] else 1):
        raise RuntimeError('closed inner/supervisor outcomes disagree')
    controls = {}
    for name, expected in (
            ('qualify_extended_recovery.py', EXPECTED_HELPER),
            ('supervise_extended_recovery.py', EXPECTED_SUPERVISOR),
            ('PLAN.md', EXPECTED_PLAN)):
        item = identity(RELEASE/name)
        if item['sha256'] != expected or identity(evidence/name)['sha256'] != expected:
            raise RuntimeError(f'closed Release control changed: {name}')
        controls[name] = item
    old = root/'prefix-old-selected-3000'
    wal = old/'chainstate.sqlite-wal'
    if wal.exists() and wal.stat().st_size:
        raise RuntimeError('immutable old snapshot has a nonempty WAL')
    files = []
    for path in sorted(old.rglob('*')):
        if path.is_symlink():
            raise RuntimeError(f'input snapshot contains a symlink: {path}')
        if path.is_file():
            item = identity(path)
            item['relative'] = path.relative_to(old).as_posix()
            files.append(item)
    with closing(sqlite3.connect((old/'chainstate.sqlite').as_uri()+'?mode=ro&immutable=1',
                                 uri=True)) as db:
        block_count = db.execute('SELECT count(*) FROM blocks').fetchone()[0]
        tip = db.execute("SELECT hex(value) FROM metadata WHERE key='tip'").fetchone()[0].lower()
    if block_count != 3000 or tip != result['fixture']['initial']['tip']:
        raise RuntimeError('old selected snapshot does not match the retained fixture')
    events = [json.loads(line) for line in (evidence/'events.jsonl').read_text().splitlines()]
    archive = root/'before-cycle-1.archive'
    exports = [item for item in events if item['kind']=='command_start'
               and item['argv'][1:4]==['export','regtest',str(root/'reference')]
               and item['argv'][4:]==[str(archive)]]
    if len(exports) != 1:
        raise RuntimeError('original archive export command is not unique')
    label = exports[0]['label']
    ends = [item for item in events if item['kind']=='command_end' and item['label']==label]
    if len(ends) != 1 or ends[0]['returncode'] != 0:
        raise RuntimeError('original archive export did not complete successfully')
    archive_report_path = evidence/f'{label}.stdout'
    report = json.loads(archive_report_path.read_text())
    if report['block_records'] != 3511 or report['tip'] != result['fixture']['winner']['tip']:
        raise RuntimeError('archive report does not match the initial complete provider')
    cycle = result['cycles'][0]
    recovery = cycle['initial_recovery']
    if (cycle['before']['blocks'] != 3200 or cycle['before']['omitted_bodies'] != 2900
        or cycle['before']['omitted_trees'] != 2877
        or recovery['body_retrieval']['count'] != 468
        or recovery['body_retrieval']['signed_blocks'] != 30):
        raise RuntimeError('retained profile shape differs from the reviewed plan')
    manifest = {
        'source_run':str(root), 'source_evidence':str(evidence),
        'source_outcome':{'passed':result['passed'],'completed':result['completed'],
                          'failures':result['failures']},
        'source_result':identity(result_path),
        'source_supervision':identity(supervision_path), 'controls':controls,
        'old_selected_snapshot':{'path':str(old),'files':files,'blocks':block_count,'tip':tip},
        'archive':identity(archive), 'archive_report':report,
        'archive_report_evidence':identity(archive_report_path),
        'initial':result['fixture']['initial'], 'winner':result['fixture']['winner'],
        'genesis':result['fixture']['genesis'],
        'expected_anchor':cycle['anchor'], 'expected_pruned_counts':cycle['before'],
        'expected_restored_bodies':recovery['body_retrieval'],
        'expected_live_state':recovery['live_state'],
        'scope':'Read-only identities from completed evidence; no node, repair or workload executed.',
    }
    encoded = json.dumps(manifest,indent=2)+'\n'
    with (OUT/'input-manifest.json').open('x') as stream:
        stream.write(encoded)
    print(json.dumps({'manifest':str(OUT/'input-manifest.json'),
                      'sha256':hashlib.sha256(encoded.encode()).hexdigest(),
                      'old_snapshot_files':len(files),'archive':manifest['archive'],
                      'commitment':report['commitment']}),flush=True)

if __name__ == '__main__':
    main()
