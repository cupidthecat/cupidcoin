#!/usr/bin/env python3
"""Check the published qualification evidence without running a node."""
import argparse
from collections import Counter
import gzip
import hashlib
import json
from pathlib import Path
import tarfile
import xml.etree.ElementTree as ET

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--source-dir', type=Path, help='Optional complete checkout or archive of the measured revision')
args = parser.parse_args()
root = Path(__file__).resolve().parent


def sha(data):
    return hashlib.sha256(data).hexdigest()


def load(name):
    path = root / name
    data = gzip.decompress(path.read_bytes()) if name.endswith('.gz') else path.read_bytes()
    return json.loads(data)


provenance = load('provenance.json')
for name, item in provenance['artifacts'].items():
    data = (root / name).read_bytes()
    assert sha(data) == item['published_sha256'], name
    if item['encoding'] == 'gzip':
        assert sha(gzip.decompress(data)) == item['published_logical_sha256'], name
    if item['encoding'] == 'tar+gzip':
        with tarfile.open(root / name, 'r:gz') as archive:
            assert set(archive.getnames()) == set(item['members'])
            for member in archive.getmembers():
                assert member.isfile() and member.mtime == 0 and member.uid == member.gid == 0
                assert sha(archive.extractfile(member).read()) == item['members'][member.name]['published_sha256']

startup = load('startup/qualification-summary.json')
binding = load('startup/commit-binding.json')
manifest = load('startup/source-manifest.json.gz')
assert startup['candidate_revision'] == binding['revision'] == provenance['candidate_revision']
assert binding['all_snapshot_bytes_match_committed_blobs']
assert len(manifest['files']) == binding['verified_committed_blob_count'] == 892
canonical = json.dumps(manifest['files'], sort_keys=True, separators=(',', ':')).encode()
assert sha(canonical) == binding['content_manifest_sha256'] == manifest['content_manifest_sha256']
tree = {}
for line in gzip.decompress((root / 'startup/committed-tree.txt.gz').read_bytes()).decode().splitlines():
    entry, name = line.split('\t', 1)
    mode, kind, oid = entry.split()
    assert kind == 'blob'
    tree[name] = oid
assert set(tree) == {item['path'] for item in manifest['files']}
if args.source_dir:
    for item in manifest['files']:
        data = (args.source_dir / item['path']).read_bytes()
        assert sha(data) == item['sha256'], item['path']
        assert hashlib.sha1(b'blob ' + str(len(data)).encode() + b'\0' + data).hexdigest() == tree[item['path']], item['path']
for key, count in (('focused', 4), ('restart_focused', 2), ('full', 98)):
    suite = ET.parse(root / 'startup' / startup[key]['file']).getroot()
    cases = list(suite.iter('testcase'))
    assert len(cases) == startup[key]['tests'] == count
    assert {case.attrib['name'] for case in cases} == set(startup[key]['names'])
    assert not any(case.find(tag) is not None for case in cases for tag in ('failure', 'error', 'skipped'))
assert startup['configured_tests'] == 100
assert startup['excluded_tests'] == ['endpoint_namespace', 'runtime_namespace']

result = load('recovery/result.json')
summary = load('recovery/summary.json')
events = [json.loads(line) for line in gzip.decompress((root / 'recovery/events.jsonl.gz').read_bytes()).splitlines()]
assert result['passed'] and result['completed'] and not result['failures']
assert len(result['cycles']) == 4 and len(result['sizes']) == 2
assert result['criteria'] == {
    'probe_seconds': 2.0, 'probe_timeout_seconds': 5, 'cycle_seconds': 120,
    'stop_seconds': 10, 'max_receiver_rss_bytes': 512 * 1024 * 1024,
    'later_cycle_rss_increase_bytes': 32 * 1024 * 1024, 'whole_trial_seconds': 1200,
}
assert result['elapsed_seconds'] <= result['criteria']['whole_trial_seconds']
assert sum(len(cycle['repairs']) for cycle in result['cycles']) == summary['repairs'] == 12
for name, key in (('PLAN.md', 'plan_sha256'), ('qualify_branch_recovery.py', 'harness_sha256')):
    assert provenance['artifacts']['recovery/' + name]['original_sha256'] == result[key]
assert Counter(event['kind'] for event in events) == summary['event_counts']
live_checks = [event for event in events if event['kind'] == 'pre_reindex_live_state_verified']
assert len(live_checks) == 4
for cycle, live_check in zip(result['cycles'], live_checks):
    label = f"height-{cycle['height']}-cycle-{cycle['cycle']}"
    probes = [event for event in events if event['kind'] == 'probe' and event['cycle'] == label]
    samples = [event for event in events if event['kind'] == 'resource' and event['cycle'] == label]
    assert cycle['seconds'] <= 120 and 0 < cycle['peak_rss_bytes'] <= 512 * 1024 * 1024
    assert len(samples) == cycle['resource_samples']
    assert max(sample['VmHWM'] for sample in samples) == cycle['peak_rss_bytes']
    assert not cycle['probe_failures'] and not cycle['monitor_errors']
    assert {'baseline', 'final-idle'} <= {sample['phase'] for sample in samples}
    assert live_check['checks'] == cycle['verified_live_state_before_reindex']
    assert live_check['accepted_count'] == cycle['height'] + 3 * cycle['cycle']
    for kind in ('rpc', 'headers'):
        selected = [probe for probe in probes if probe['probe'] == kind]
        assert len(selected) == cycle['probe_counts'][kind]
        assert max(probe['seconds'] for probe in selected) == cycle['max_probe_seconds'][kind]
        assert all(probe['error'] is None and probe['seconds'] <= 2 for probe in selected)
        assert {'baseline', 'final-idle'} <= {probe['phase'] for probe in selected}
    for repair in cycle['repairs']:
        assert repair['before']['omitted_bodies'] - repair['after']['omitted_bodies'] == 31
        assert repair['before']['omitted_trees'] - repair['after']['omitted_trees'] == 31
        assert repair['after']['blocks'] == repair['before']['blocks'] + 1
        assert repair['before']['tip'] == repair['after']['tip']
for size in result['sizes']:
    assert size['peak_rss_bytes_by_cycle'][1] <= size['peak_rss_bytes_by_cycle'][0] + 32 * 1024 * 1024
    assert size['reference_archive_sha256'] == size['restored_archive_sha256']
    assert size['reference_anchor'] == size['restored_anchor']
stops = [event for event in events if event['kind'] == 'service_stop']
assert len(stops) == 6 and all(event['returncode'] == 0 and event['seconds'] <= 10 for event in stops)
commands = [event for event in events if event['kind'] == 'command_end']
assert len(commands) == 101 and all(event['returncode'] == 0 for event in commands)
assert not any(event['kind'] in ('monitor_failure', 'trial_failure') for event in events)
print(json.dumps({'revision': binding['revision'], 'source_files': len(tree),
                  'source_directory_checked': bool(args.source_dir), 'ctest_passed': 98,
                  'live_repairs': 12, 'rpc_probes': sum(c['probe_counts']['rpc'] for c in result['cycles']),
                  'header_probes': sum(c['probe_counts']['headers'] for c in result['cycles']),
                  'resource_samples': sum(c['resource_samples'] for c in result['cycles']),
                  'evidence_checks_passed': True}, indent=2))
