#!/usr/bin/env python3
"""Normalize closed corrected-profile evidence; never invoke any node or build."""
import argparse
import ast
import gzip
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import tarfile


RUN = 'cupid-corrected-recovery-profile-i0wzypr_'
EXPECTED = {
    'evidence-digests.json': '78de86d57a5f0d06e95fc21205365e16a4fe229fc60cec6b5c412ceac3c17a3f',
    'evidence-summary.json': '9e79c08a8c9012c90175fdabdbb3aaf4b22cfc291669022a9128785260982127',
    'supervision-result.json': 'b643c14a79a9ad8f3362f85d86488061325cf9ba36642afeea107d6761d9a439',
    'execution-spec.json': '96f05e1d422fc6e1aba78664b6cb230427d140c6f7b0d3e37cba027ad7b33674',
    'command-comparison.json': '1de4ecccad91be8da9f92b38875bad018bc00d82edabbdebd6eaa53280d9570e',
    'command-comparison-summary.json': '8a5cecbfa5011815d42c20e7cfabc93aac17e79f9e0e5443574db13de6d7f585',
}


def sha(value):
    return hashlib.sha256(value).hexdigest()


def encoded(value):
    return (json.dumps(value, indent=2)+'\n').encode()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--evidence-root', required=True, type=Path)
    args = parser.parse_args()
    root = args.evidence_root.resolve()
    focused = root/'extended-recovery-worker/corrected-profile'
    build = root/'retained-undo-profile-build'
    regression = root/'winning-reorg-regression-build'
    run = focused/RUN
    destination = Path(__file__).resolve().parent/'corrected-data'
    assert not destination.exists(), 'preserve any existing prepared dataset'
    for name, expected in EXPECTED.items():
        assert sha((focused/name).read_bytes()) == expected, name
    catalog = json.loads((focused/'evidence-digests.json').read_bytes())
    assert len(catalog['files']) == 934
    expected_names = set()
    for row in catalog['files']:
        relative = Path(row['path'])
        assert not relative.is_absolute() and '..' not in relative.parts
        source = run/relative
        assert source.is_file() and not source.is_symlink()
        payload = source.read_bytes()
        assert len(payload) == row['bytes'] and sha(payload) == row['sha256'], str(relative)
        expected_names.add(relative.as_posix())
    assert expected_names == {p.relative_to(run).as_posix() for p in run.rglob('*') if p.is_file()}
    result = json.loads((run/'result.json').read_bytes())
    summary = json.loads((focused/'evidence-summary.json').read_bytes())
    spec = json.loads((focused/'execution-spec.json').read_bytes())
    supervisor = json.loads((focused/'supervision-result.json').read_bytes())
    comparison = json.loads((focused/'command-comparison-summary.json').read_bytes())
    profile = json.loads((run/'profile-records.json').read_bytes())
    assert result['completed'] and result['passed'] and not result['failures']
    assert supervisor['passed'] and supervisor['returncode'] == 0
    assert not supervisor['timed_out'] and not supervisor['leftover_process_group']
    assert summary['raw_evidence_reconciled'] and not summary['findings']
    assert summary['probe_counts'] == {'rpc':1036,'headers':538} and not summary['probe_failures']
    assert summary['resource_samples'] == 591 and summary['command_completions'] == 457
    assert summary['storage_comparison']['added_records'] == 463
    assert summary['storage_comparison']['all_other_original_live_proofs_unchanged']
    assert summary['storage_comparison']['all_retained_undo_bytes_equal_complete_reference']
    assert comparison['all_18_non_poll_commands_identical_after_declared_normalization']
    assert comparison['baseline_polls'] == 433 and comparison['corrected_polls'] == 439
    assert profile['session']['attempts'] == profile['session']['records'] == len(profile['records']) == 30
    assert profile['session']['errors'] == profile['session']['dropped'] == 0
    for record in profile['records']:
        assert sum(p['exclusive_wall_ns'] for p in record['phases']) == record['end_monotonic_ns']-record['begin_monotonic_ns']
        assert sum(p['exclusive_cpu_ns'] for p in record['phases']) == record['end_thread_cpu_ns']-record['begin_thread_cpu_ns']
    for key, name in (
        ('build_record','build-record.json'),('production_patch','production.patch'),
        ('runtime_only_patch','production-runtime.patch'),('instrumentation_patch','instrumentation.patch')):
        payload = (build/name).read_bytes()
        assert len(payload) == spec[key]['bytes'] and sha(payload) == spec[key]['sha256']
    binding = spec['production_commit_equivalence']['contents']
    assert binding['source_revision'] == 'c7028f4114b79f53c7c928833fd28e002ffa65d8'
    assert binding['complete_committed_diff_matches_frozen_tested_patch']
    assert binding['full_patch_sha256'] == spec['production_patch']['sha256']

    local_home = PurePosixPath(result['workdir']).parent
    assert local_home.parent == PurePosixPath('/home')
    mounted = PurePosixPath(catalog['evidence']).parts
    index = mounted.index('Users')
    assert mounted[1] == 'mnt' and index == 3
    mounted_home = PurePosixPath(*mounted[:index+2]).as_posix()
    windows_home = mounted[2].upper()+':\\Users\\'+mounted[index+1]
    public_windows_home = mounted[2].upper()+':\\Users\\LOCAL_USER'
    replacements = [
        ('local_home_prefix',str(local_home).encode(),b'/home/LOCAL_USER'),
        ('mounted_home_prefix',mounted_home.encode(),('/mnt/'+mounted[2]+'/Users/LOCAL_USER').encode()),
        ('windows_home_json',windows_home.replace('\\','\\\\').encode(),public_windows_home.replace('\\','\\\\').encode()),
        ('windows_home_prefix',windows_home.encode(),public_windows_home.encode()),
    ]
    hostname = result.get('platform',{}).get('node')
    if hostname:
        replacements.append(('workstation_hostname',hostname.encode(),b'LOCAL_HOST'))
    helper_source = (run/'qualify_extended_recovery.py').read_text()
    for node in ast.parse(helper_source).body:
        if isinstance(node,ast.Assign) and isinstance(node.value,ast.Constant) and any(
            isinstance(target,ast.Name) and target.id == 'PASSWORD' for target in node.targets):
            literal = ast.get_source_segment(helper_source,node.value)
            assert literal and isinstance(node.value.value,str)
            replacements.append(('disposable_fixture_password',literal.encode(),
                                 repr('PUBLIC_DISPOSABLE_FIXTURE_PASSWORD\n').encode()))

    def normalize(payload):
        changes = {}
        for label, old, new in replacements:
            count = payload.count(old)
            if count:
                payload = payload.replace(old,new)
                changes[label] = count
        payload.decode()
        return payload,changes

    selected = []
    def select(base,names,prefix,source_prefix,gzip_names=()):
        for name in names:
            target = prefix+'/'+name+('.gz' if name in gzip_names else '')
            selected.append((base/name,target,source_prefix+'/'+name))
    select(focused,(
        'evidence-summary.json','supervision-result.json','supervised.stdout','supervised.stderr',
        'execution-spec.json','input-manifest.json','PLAN.md','profile_winning_recovery.py',
        'supervise_focused_profile.py','prepare_profile_inputs.py','prepare_corrected_profile_inputs.py',
        'freeze_corrected_execution_spec.py','analyze_corrected_profile.py','controls-review.json',
        'driver-vs-baseline.diff','supervisor-vs-baseline.diff','storage-expectations.json',
        'command-comparison.json','command-comparison-summary.json','compare_focused_commands.py',
        'summarize_focused_commands.py','evidence-digests.json'),
        'focused','corrected-profile',('input-manifest.json','storage-expectations.json',
                                       'command-comparison.json','evidence-digests.json'))
    select(run,(
        'result.json','events.jsonl','profile-records.json','profile-receiver.stderr',
        'profile-receiver.stdout','profile-reference.stderr','profile-reference.stdout',
        'reconstruction-provider.stderr','reconstruction-provider.stdout','qualify_extended_recovery.py'),
        'run','corrected-profile/'+RUN,('result.json','events.jsonl','profile-records.json'))
    select(build,(
        'build-record.json','production.patch','production-runtime.patch','instrumentation.patch',
        'source-manifest.json','configure.log','build.log','compile_commands.json','build_corrected_profile.py'),
        'build','retained-undo-profile-build',('source-manifest.json','compile_commands.json'))
    select(regression,(
        'build-record.json','ctest-junit.xml','ctest.log','independent-reconciliation.json',
        'committed-source-binding.json','post-run-process-check.json','post-run-cleanup-resolution.json'),
        'regression','winning-reorg-regression-build',('build-record.json','ctest-junit.xml','ctest.log'))
    for path,_,_ in selected:
        assert path.is_file() and not path.is_symlink(), str(path)
    destination.mkdir()
    records = []
    for source,target,source_name in selected:
        original = source.read_bytes()
        public,changes = normalize(original)
        stored = gzip.compress(public,compresslevel=6,mtime=0) if target.endswith('.gz') else public
        path = destination/target
        path.parent.mkdir(parents=True,exist_ok=True)
        with path.open('xb') as output:
            output.write(stored)
        records.append({
            'source':source_name,'original_bytes':len(original),'original_sha256':sha(original),
            'public_path':target,'public_bytes':len(stored),'public_sha256':sha(stored),
            'decoded_public_bytes':len(public),'decoded_public_sha256':sha(public),'replacements':changes,
        })
    logs = []
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer,mode='w',format=tarfile.USTAR_FORMAT) as archive:
        for source in sorted(run.glob('command-*')):
            assert source.is_file() and not source.is_symlink()
            assert source.suffix in ('.stdout','.stderr')
            original = source.read_bytes()
            public,changes = normalize(original)
            info = tarfile.TarInfo(source.name)
            info.size,info.mode,info.mtime = len(public),0o644,0
            info.uid = info.gid = 0
            info.uname = info.gname = ''
            archive.addfile(info,io.BytesIO(public))
            logs.append({
                'member':source.name,'original_bytes':len(original),'original_sha256':sha(original),
                'public_bytes':len(public),'public_sha256':sha(public),'replacements':changes,
            })
    assert len(logs) == 914
    (destination/'run/command-logs.tar.gz').write_bytes(gzip.compress(buffer.getvalue(),compresslevel=6,mtime=0))
    facts = {
        'status':'passed focused corrected instrumented diagnostic; shipping sustained qualification pending',
        'captured_source_base':spec['source_revision'],'production_commit_equivalence':binding,
        'core':summary['core'],'storage_comparison':summary['storage_comparison'],
        'initial_recovery':summary['initial_recovery'],'focused_comparison':summary['focused_comparison'],
        'winner':summary['profile']['winner_timing'],'winner_phases':summary['profile']['winner_phases'],
        'winner_undo_by_caller_phase':summary['profile']['winner_undo_by_caller_phase'],
        'clock_spans':{name:summary[name] for name in (
            'inner_monotonic_seconds','inner_utc_span_seconds','supervisor_monotonic_seconds','supervisor_utc_span_seconds')},
        'records_with_cpu_above_monotonic':summary['profile']['cpu_exceeds_wall_records'],
        'probes':summary['probe_counts'],'probe_failures':summary['probe_failures'],
        'command_completions':summary['command_completions'],'resource_samples':summary['resource_samples'],
        'service_stops':summary['service_stops'],
        'command_count_explanation':{name:comparison[name] for name in (
            'baseline_polls','corrected_polls','extra_completions',
            'all_18_non_poll_commands_identical_after_declared_normalization','normalization','explanation')},
    }
    normalized,_ = normalize(encoded(facts))
    (destination/'corrected-facts.json').write_bytes(normalized)
    provenance = {
        'status':'closed, internally reviewed corrected focused diagnostic; no shipping sustained outcome',
        'captured_source_base':spec['source_revision'],
        'production_commit':'c7028f4114b79f53c7c928833fd28e002ffa65d8',
        'original_run_files_verified':934,'artifacts':records,'command_logs':logs,
        'normalization':'Only listed byte replacements; gzip mtime 0; tar members regular with fixed metadata.',
        'historical_controls':'Normalized inspection copies; embedded original hashes still identify originals. These are not portable launch controls.',
        'excluded':['private wallets and credentials','executables','full source archives','stopped databases'],
    }
    (destination/'provenance.json').write_bytes(encoded(provenance))
    manifest = {'files':[{'path':p.relative_to(destination).as_posix(),'bytes':p.stat().st_size,'sha256':sha(p.read_bytes())}
                         for p in sorted(destination.rglob('*')) if p.is_file()]}
    (destination/'manifest.json').write_bytes(encoded(manifest))
    print(json.dumps({'original_files_verified':934,'public_files':len(manifest['files']),
                      'command_streams':914,'focused_passed':True,'shipping_sustained_result':'pending'}))


if __name__ == '__main__':
    main()
