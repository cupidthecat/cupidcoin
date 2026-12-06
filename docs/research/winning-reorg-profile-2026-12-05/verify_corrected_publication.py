#!/usr/bin/env python3
"""Audit retained corrected evidence offline without importing any run control."""
import ast
from collections import Counter
from datetime import datetime
import gzip
import hashlib
import json
from pathlib import Path
import re
import tarfile
import xml.etree.ElementTree as ET


def sha(value):
    return hashlib.sha256(value).hexdigest()


def read_json(path):
    payload = path.read_bytes()
    return json.loads(gzip.decompress(payload) if path.suffix == '.gz' else payload)


def events(path):
    return [json.loads(line) for line in gzip.decompress(path.read_bytes()).splitlines()]


def normalize_commands(records, spec, workdir):
    starts = [record for record in records if record['kind'] == 'command_start']
    provider = next(record for record in records if record['kind'] == 'service_start'
                    and record['label'] == 'reconstruction-provider')
    endpoint = provider['endpoint']
    assert endpoint.startswith('127.0.0.1:')
    assert provider['argv'][-1] == endpoint
    def argument(value):
        if value == spec['core']['path']:
            return '$CORE'
        if value == spec['history']['path']:
            return '$HISTORY'
        if value == endpoint:
            return '$PROVIDER'
        if value == workdir or value.startswith(workdir+'/'):
            return '$RUN'+value[len(workdir):]
        return value
    polls = [record for record in starts if record['argv'][-1] == 'rpc-info']
    other = [[argument(value) for value in record['argv']] for record in starts
             if record['argv'][-1] != 'rpc-info']
    return polls,other


def main():
    root = Path(__file__).resolve().parent
    data = root/'corrected-data'
    manifest = read_json(data/'manifest.json')
    names = set()
    for entry in manifest['files']:
        relative = Path(entry['path'])
        assert not relative.is_absolute() and '..' not in relative.parts
        path = data/relative
        assert path.is_file() and not path.is_symlink()
        payload = path.read_bytes()
        assert len(payload) == entry['bytes'] and sha(payload) == entry['sha256'], entry['path']
        names.add(relative.as_posix())
    assert names == {p.relative_to(data).as_posix() for p in data.rglob('*')
                     if p.is_file() and p.name != 'manifest.json'}
    provenance = read_json(data/'provenance.json')
    catalog = read_json(data/'focused/evidence-digests.json.gz')
    raw = {entry['path']:entry for entry in catalog['files']}
    assert len(raw) == 934
    for entry in provenance['artifacts']:
        payload = (data/entry['public_path']).read_bytes()
        assert len(payload) == entry['public_bytes'] and sha(payload) == entry['public_sha256']
        decoded = gzip.decompress(payload) if entry['public_path'].endswith('.gz') else payload
        assert len(decoded) == entry['decoded_public_bytes'] and sha(decoded) == entry['decoded_public_sha256']
        text = decoded.decode()
        assert not re.search(r"/home/(?!LOCAL_USER(?:/|['\"\\]))[^/\s'\"\\]+",text), entry['public_path']
        assert not re.search(r"/mnt/[a-z]/Users/(?!LOCAL_USER(?:/|['\"\\]))[^/\s'\"\\]+",text), entry['public_path']
        if entry['source'].startswith('corrected-profile/cupid-corrected-recovery-profile-i0wzypr_/'):
            original = raw[entry['source'].rsplit('/',1)[1]]
            assert original['sha256'] == entry['original_sha256'] and original['bytes'] == entry['original_bytes']
    logs = {entry['member']:entry for entry in provenance['command_logs']}
    assert len(logs) == 914
    with tarfile.open(data/'run/command-logs.tar.gz','r:gz') as archive:
        members = archive.getmembers()
        assert len(members) == len(logs) and {member.name for member in members} == set(logs)
        for member in members:
            assert member.isfile() and '/' not in member.name and '\\' not in member.name
            assert member.mode == 0o644 and member.mtime == member.uid == member.gid == 0
            payload = archive.extractfile(member).read()
            expected = logs[member.name]
            assert len(payload) == expected['public_bytes'] and sha(payload) == expected['public_sha256']
            assert raw[member.name]['bytes'] == expected['original_bytes']
            assert raw[member.name]['sha256'] == expected['original_sha256']

    result = read_json(data/'run/result.json.gz')
    summary = read_json(data/'focused/evidence-summary.json')
    supervisor = read_json(data/'focused/supervision-result.json')
    spec = read_json(data/'focused/execution-spec.json')
    observed = events(data/'run/events.jsonl.gz')
    assert len(observed) == 3570
    probes = [item for item in observed if item['kind'] == 'probe']
    assert dict(Counter(item['probe'] for item in probes)) == summary['probe_counts'] == {'rpc':1036,'headers':538}
    assert not [item for item in probes if item['error'] or item['seconds'] > 2]
    assert not summary['probe_failures']
    assert sum(item['kind'] == 'resource' for item in observed) == summary['resource_samples'] == 591
    commands = [item for item in observed if item['kind'] == 'command_end']
    starts = [item for item in observed if item['kind'] == 'command_start']
    spawns = [item for item in observed if item['kind'] == 'command_spawn']
    assert len(commands) == len(starts) == len(spawns) == 457
    assert len({item['label'] for item in commands}) == 457
    assert {item['label'] for item in commands} == {item['label'] for item in starts} == {item['label'] for item in spawns}
    assert all(item['returncode'] == 0 for item in commands)
    stops = [item for item in observed if item['kind'] == 'service_stop']
    assert len(stops) == 3 and all(item['returncode'] == 0 and item['seconds'] <= 10 for item in stops)
    for phase in ('baseline','initial-winning-recovery','steady-after-recovery','final-idle'):
        assert {item['probe'] for item in probes if item['phase'] == phase} == {'rpc','headers'}
        assert any(item['kind'] == 'resource' and item['phase'] == phase for item in observed)
    assert result['completed'] and result['passed'] and not result['failures']
    assert supervisor['returncode'] == 0 and supervisor['passed']
    assert not supervisor['timed_out'] and not supervisor['leftover_process_group']
    assert result['platform']['node'] == 'LOCAL_HOST'

    profile = read_json(data/'run/profile-records.json.gz')
    stderr = (data/'run/profile-receiver.stderr').read_text().splitlines()
    parsed = [json.loads(line) for line in stderr if line.startswith('{')]
    records = [item for item in parsed if 'sequence' in item]
    sessions = [item for item in parsed if item.get('type') == profile['session']['type']]
    assert records == profile['records'] and sessions == [profile['session']]
    assert len([line for line in stderr if line and not line.startswith('{')]) == 32
    assert profile['session']['records'] == profile['session']['attempts'] == len(records) == 30
    assert profile['session']['errors'] == profile['session']['dropped'] == 0
    above = []
    for record in records:
        wall = record['end_monotonic_ns']-record['begin_monotonic_ns']
        cpu = record['end_thread_cpu_ns']-record['begin_thread_cpu_ns']
        assert sum(phase['exclusive_wall_ns'] for phase in record['phases']) == wall
        assert sum(phase['exclusive_cpu_ns'] for phase in record['phases']) == cpu
        if cpu > wall:
            above.append(record['sequence'])
    assert above == summary['profile']['cpu_exceeds_wall_records'] and len(above) == 26 and 30 in above
    winner = next(record for record in records if record['sequence'] == profile['winner_sequence'])
    assert winner['disconnected'] == 510 and winner['connected_with_candidate'] == 511
    assert winner['commit_acknowledged']
    assert winner['validation_attempts'] == 25
    assert len(winner['undo_by_caller_phase']) == 5
    assert all(item['reads'] == 1020 and item['retained_decodes'] == 1015
               and item['replay_completed'] == 5 for item in winner['undo_by_caller_phase'])
    assert winner['end_monotonic_ns']-winner['begin_monotonic_ns'] == 1067269966
    assert winner['end_thread_cpu_ns']-winner['begin_thread_cpu_ns'] == 1159850800

    baseline_summary = read_json(root/'data/focused/evidence-summary.json')
    baseline_result = read_json(root/'data/run/result.json.gz')
    old_live = baseline_summary['initial_recovery']['live_state']
    new_live = summary['initial_recovery']['live_state']
    assert set(old_live) == set(new_live) and len(old_live) == 8
    assert all(new_live[key] == value for key,value in old_live.items() if key != 'retained_undo')
    storage = read_json(data/'focused/storage-expectations.json.gz')
    assert old_live['retained_undo'] == storage['original_retained_undo']
    assert new_live['retained_undo'] == storage['expected_retained_undo']
    assert new_live['retained_undo']['rows'] == 1074 and old_live['retained_undo']['rows'] == 611
    assert len(set(storage['expected_added_ids_in_arrival_order'])) == storage['expected_added_records'] == 463
    assert storage['expected_added_canonical_payload_bytes'] == 96879
    assert storage['per_repair_new_undo_budget_bytes'] == 262144
    assert summary['storage_comparison']['all_retained_undo_bytes_equal_complete_reference']
    assert summary['initial_recovery']['body_retrieval'] == baseline_summary['initial_recovery']['body_retrieval']
    assert summary['initial_recovery']['body_retrieval'] == {'count':468,'signed_blocks':30,'bytes':276432}
    assert summary['focused_comparison']['same_recorded_repair_identities'] == summary['profile']['returned_repairs']
    baseline_profile = read_json(root/'data/run/profile-records.json.gz')
    repair_keys = ('sequence','target','replay_through','repair_blocks','repair_nodes','repair_roots',
                   'validation_attempts','validation_transactions')
    baseline_repairs = [{key:item[key] for key in repair_keys} for item in baseline_profile['records']
                        if item['operation'] == 'restore_branch' and item['outcome'] == 'returned']
    assert summary['profile']['returned_repairs'] == baseline_repairs
    assert all(item['commit_acknowledged'] for item in records
               if item['operation'] == 'restore_branch' and item['outcome'] == 'returned')
    live_event = next(item for item in observed if item['kind'] == 'live_state_verified')
    assert live_event['checks'] == new_live
    assert live_event['t'] < min(item['t'] for item in stops if item['label'] != 'reconstruction-provider')
    assert next(item['t'] for item in observed if item['kind'] == 'retained_trees_verified') > max(item['t'] for item in stops)

    baseline_events = events(root/'data/run/events.jsonl.gz')
    baseline_spec = read_json(root/'data/focused/execution-spec.json')
    old_polls,old_other = normalize_commands(baseline_events,baseline_spec,baseline_result['workdir'])
    new_polls,new_other = normalize_commands(observed,spec,result['workdir'])
    assert len(old_polls) == 433 and len(new_polls) == 439
    assert len(old_other) == len(new_other) == 18 and old_other == new_other
    recovery_phase = next(item['t'] for item in observed if item['kind'] == 'phase'
                          and item['phase'] == 'initial-winning-recovery')
    assert all(recovery_phase < item['t'] < live_event['t'] for item in new_polls)
    assert not any('reindex' in arg or arg == 'restore-branch' for argv in new_other for arg in argv)
    for item,key in ((result,'inner_utc_span_seconds'),(supervisor,'supervisor_utc_span_seconds')):
        seconds = (datetime.fromisoformat(item['finished_utc'])-datetime.fromisoformat(item['started_utc'])).total_seconds()
        assert abs(seconds-summary[key]) < 1e-9

    junit = ET.fromstring(gzip.decompress((data/'regression/ctest-junit.xml.gz').read_bytes()))
    cases = list(junit.iter('testcase'))
    assert len(cases) == len({case.attrib['name'] for case in cases}) == 99
    assert all(case.find('failure') is None and case.find('error') is None and case.find('skipped') is None for case in cases)
    regression = read_json(data/'regression/independent-reconciliation.json')
    assert regression['configured_tests'] == 101 and regression['selected_tests'] == 99 and regression['passed']
    assert regression['excluded'] == ['endpoint_namespace','runtime_namespace']
    assert regression['automatic_retries'] == 0 and not regression['original_cleanup_check_passed']
    assert regression['cleanup_read_denials_resolved_outside_regression']
    binding = read_json(data/'regression/committed-source-binding.json')
    assert binding == spec['production_commit_equivalence']['contents']
    assert binding['source_revision'] == 'c7028f4114b79f53c7c928833fd28e002ffa65d8'
    assert binding['full_patch_sha256'] == spec['production_patch']['sha256']
    helper = ast.parse((data/'run/qualify_extended_recovery.py').read_text())
    passwords = [node.value.value for node in helper.body if isinstance(node,ast.Assign)
                 and isinstance(node.value,ast.Constant)
                 and any(isinstance(target,ast.Name) and target.id == 'PASSWORD' for target in node.targets)]
    assert passwords == ['PUBLIC_DISPOSABLE_FIXTURE_PASSWORD\n']
    for path in (root/'prepare_corrected_publication.py',Path(__file__)):
        ast.parse(path.read_text())
    outcome = {
        'public_files_checked':len(names),'command_streams_checked':len(logs),'events_checked':len(observed),
        'profile_records_checked':len(records),'corrected_full_omitted_validations':25,
        'expected_added_retained_undos':463,'ordinary_regression_tests':99,
        'unchanged_non_poll_commands':18,'baseline_convergence_polls':433,'corrected_convergence_polls':439,
        'corrected_focused_passed':True,'baseline_focused_passed':False,'shipping_sustained_result':'pending',
    }
    print(json.dumps(outcome))
    return outcome


if __name__ == '__main__':
    main()
