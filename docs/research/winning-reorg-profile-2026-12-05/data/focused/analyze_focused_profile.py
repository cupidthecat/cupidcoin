#!/usr/bin/env python3
"""Summarize the closed focused profile without running a node or changing its data."""
from collections import Counter
from datetime import datetime
import hashlib
import json
from pathlib import Path

OUT = Path(__file__).resolve().parent

def sha(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda:stream.read(1024*1024),b''):
            digest.update(chunk)
    return digest.hexdigest()

def span(record):
    return (datetime.fromisoformat(record['finished_utc'])-
            datetime.fromisoformat(record['started_utc'])).total_seconds()

def main():
    outer_path = OUT/'supervision-result.json'
    outer = json.loads(outer_path.read_text())
    first = json.loads((OUT/'supervised.stdout').read_text().splitlines()[0])
    evidence = OUT/Path(first['workdir']).name
    result_path = evidence/'result.json'
    result = json.loads(result_path.read_text())
    events = [json.loads(line) for line in (evidence/'events.jsonl').read_text().splitlines()]
    findings = []
    def require(condition,message):
        if not condition:
            findings.append(message)
    for name,key,outer_key in (
            ('profile_winning_recovery.py','driver_sha256','harness_sha256'),
            ('PLAN.md','plan_sha256','plan_sha256'),
            ('execution-spec.json','execution_spec_sha256','execution_spec_sha256')):
        require(sha(evidence/name)==result[key]==outer[outer_key],
                f'closed control identity differs: {name}')
    require(outer['returncode']==(0 if result['passed'] else 1),
            'inner/supervisor outcome differs')
    require(not outer['timed_out'] and not outer['leftover_process_group'],
            'supervisor timed out or found a leftover process group')
    probes = [e for e in events if e['kind']=='probe']
    samples = [e for e in events if e['kind']=='resource']
    commands = [e for e in events if e['kind']=='command_end']
    services = [e for e in events if e['kind']=='service_stop']
    failures = [e for e in probes if e['error'] or e['seconds']>2]
    observed = result.get('observations',{})
    if observed:
        require(observed['probe_failures']==failures,'retained probe failures differ')
        require(observed['probe_counts']==dict(Counter(e['probe'] for e in probes)),
                'retained probe counts differ')
        require(observed['resource_samples']==len(samples),'retained sample count differs')
    summary = {
        'evidence':str(evidence),'result_identity':{'bytes':result_path.stat().st_size,'sha256':sha(result_path)},
        'supervisor_identity':{'bytes':outer_path.stat().st_size,'sha256':sha(outer_path)},
        'completed':result.get('completed'),'inner_passed':result.get('passed'),'supervisor_passed':outer['passed'],
        'diagnostic_failures':result.get('failures',[]),'exception':result.get('exception'),
        'inner_monotonic_seconds':result['elapsed_seconds'],'inner_utc_span_seconds':span(result),
        'supervisor_monotonic_seconds':outer['elapsed_seconds'],'supervisor_utc_span_seconds':span(outer),
        'preparation_seconds':result.get('preparation_seconds'),'event_counts':dict(Counter(e['kind'] for e in events)),
        'probe_counts':dict(Counter(e['probe'] for e in probes)),'probe_failures':failures,
        'max_probe_seconds':{k:max((e['seconds'] for e in probes if e['probe']==k),default=None) for k in ('rpc','headers')},
        'resource_samples':len(samples),'receiver_hwm':max((s['VmHWM'] for s in samples),default=None),
        'source_hwm':max((s['source']['VmHWM'] for s in samples if s['source']),default=None),
        'command_completions':len(commands),'failed_commands':[c for c in commands if c['returncode']],
        'service_stops':services,'source_fixture_hash':result.get('input_manifest_sha256'),
        'core':result['execution_spec']['core'],'reconstruction':result.get('reconstruction'),
        'initial_recovery':{k:v for k,v in result.get('initial_recovery',{}).items() if k!='body_retrieval'},
        'reopened':result.get('reopened'),'trees':result.get('retained_trees'),
    }
    if 'body_retrieval' in result.get('initial_recovery',{}):
        summary['initial_recovery']['body_retrieval'] = {
            k:v for k,v in result['initial_recovery']['body_retrieval'].items() if k!='records'}
    profile = result.get('profile_records',{})
    records = profile.get('records',[])
    if records:
        require(sha(evidence/'profile-receiver.stderr')==profile['stderr_sha256'],
                'profile stderr identity differs')
        origin = result['monotonic_origin_seconds']
        timings = []
        for record in records:
            wall = record['end_monotonic_ns']-record['begin_monotonic_ns']
            cpu = record['end_thread_cpu_ns']-record['begin_thread_cpu_ns']
            require(sum(p['exclusive_wall_ns'] for p in record['phases'])==wall,
                    f'wall partition differs for record {record["sequence"]}')
            require(sum(p['exclusive_cpu_ns'] for p in record['phases'])==cpu,
                    f'CPU partition differs for record {record["sequence"]}')
            timings.append({'sequence':record['sequence'],'operation':record['operation'],
                'outcome':record['outcome'],'candidate':record['candidate'],
                'relative_begin_seconds':record['begin_monotonic_ns']/1e9-origin,
                'relative_end_seconds':record['end_monotonic_ns']/1e9-origin,
                'wall_seconds':wall/1e9,'thread_cpu_seconds':cpu/1e9,
                'repair_blocks':record['repair_blocks'],'disconnected':record['disconnected'],
                'connected_with_candidate':record['connected_with_candidate']})
        winner = next(r for r in records if r['sequence']==profile['winner_sequence'])
        winner_timing = next(r for r in timings if r['sequence']==profile['winner_sequence'])
        phases = [{**p,'exclusive_wall_seconds':p['exclusive_wall_ns']/1e9,
                   'exclusive_cpu_seconds':p['exclusive_cpu_ns']/1e9,
                   'share_of_winner_wall':p['exclusive_wall_ns']/
                       (winner['end_monotonic_ns']-winner['begin_monotonic_ns'])}
                  for p in winner['phases']]
        phases.sort(key=lambda p:p['exclusive_wall_ns'],reverse=True)
        overlaps = [p for p in probes if p['started']<winner_timing['relative_end_seconds']
                    and p['started']+(p['request_seconds'] or p['seconds'])>
                        winner_timing['relative_begin_seconds']]
        summary['profile'] = {'session':profile['session'],'timings':timings,
            'winner_timing':winner_timing,'winner_phases':phases,
            'winner_undo_by_caller_phase':winner['undo_by_caller_phase'],
            'winner_validation_attempts':winner['validation_attempts'],
            'winner_validation_transactions':winner['validation_transactions'],
            'overlapping_winner_requests':overlaps,
            'attribution_note':'Exclusive phases partition envelopes. Inclusive and undo-replay attribution overlap those phases and must not be summed as additional time.'}
    else:
        summary['profile'] = None
        if result.get('completed'):
            require(False,'completed profile lacks validated recorder results')
    catalog = {'evidence':str(evidence),'files':[
        {'path':p.relative_to(evidence).as_posix(),'bytes':p.stat().st_size,'sha256':sha(p)}
        for p in sorted(evidence.rglob('*')) if p.is_file()]}
    catalog_path = OUT/'evidence-digests.json'
    with catalog_path.open('x') as stream:
        stream.write(json.dumps(catalog,indent=2)+'\n')
    summary['evidence_file_count']=len(catalog['files'])
    summary['evidence_catalog_sha256']=sha(catalog_path)
    summary['findings']=findings
    summary['raw_evidence_reconciled']=not findings
    with (OUT/'evidence-summary.json').open('x') as stream:
        stream.write(json.dumps(summary,indent=2)+'\n')
    print(json.dumps(summary,indent=2))

if __name__=='__main__':
    main()
