#!/usr/bin/env python3
"""Reconcile the closed corrected profile without running a node or changing input evidence."""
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
    manifest = json.loads((evidence/'input-manifest.json').read_text())
    storage = json.loads((OUT/'storage-expectations.json').read_text())
    baseline_dir = OUT.parent/'focused-profile'
    baseline_first = json.loads((baseline_dir/'supervised.stdout').read_text().splitlines()[0])
    baseline_result = json.loads((baseline_dir/Path(baseline_first['workdir']).name/'result.json').read_text())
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
    require(result['completed'] and result['passed'] and outer['passed'],
            'corrected focused run did not pass both outcomes')
    require(result['criteria']==baseline_result['criteria'],'diagnostic criteria changed')
    require(result['input_manifest_sha256']==sha(evidence/'input-manifest.json'),
            'input manifest identity differs')
    require(result['storage_expectations_sha256']==sha(OUT/'storage-expectations.json'),
            'frozen storage identity differs')
    require(result['initial_recovery']['seconds']<=result['criteria']['initial_recovery_seconds'],
            'complete recovery exceeds phase limit')
    require(result['preparation_seconds']<=result['criteria']['preparation_seconds'],
            'preparation exceeds phase limit')
    require(result['elapsed_seconds']<=result['criteria']['whole_seconds']
            and outer['elapsed_seconds']<=result['criteria']['whole_seconds'],
            'whole-run limit exceeded')
    require(result['reconstruction']['before']==manifest['expected_pruned_counts'],
            'initial pruned counts differ')
    require(result['reconstruction']['anchor']==manifest['expected_anchor'],
            'initial anchor differs')
    expected_live = dict(manifest['expected_live_state'])
    expected_live['retained_undo'] = result['execution_spec']['declared_storage_change']['expected_retained_undo']
    require(result['initial_recovery']['live_state']==expected_live,
            'live state differs from frozen complete reference/storage expectation')
    require(result['initial_recovery']['body_retrieval']==manifest['expected_restored_bodies'],
            'restored body identities or counts differ')
    require(result['storage_comparison']['all_retained_undo_bytes_equal_complete_reference']
            and result['storage_comparison']['all_other_original_live_proofs_unchanged'],
            'retained byte comparison did not pass')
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
    starts = [e for e in events if e['kind']=='command_start']
    require(Counter(e['label'] for e in starts)==Counter(e['label'] for e in commands),
            'command start/completion labels differ')
    require(all(c['returncode']==0 for c in commands),'nonzero command exit')
    require(all(s['returncode']==0 for s in services),'nonzero service exit')
    require(not failures,'late or failed response retained')
    require(not observed.get('monitor_errors'),'monitor errors retained')
    cap = result['criteria']['max_process_rss_bytes']
    require(all(s['VmRSS']<=cap and s['VmHWM']<=cap and
                (not s['source'] or (s['source']['VmRSS']<=cap and s['source']['VmHWM']<=cap))
                for s in samples),'observed RSS/high-water cap exceeded')
    coverage = {}
    for phase in observed['required_phases']:
        phase_probes = [p for p in probes if p['phase']==phase]
        phase_samples = [p for p in samples if p['phase']==phase]
        coverage[phase] = {'probes':dict(Counter(p['probe'] for p in phase_probes)),
                          'samples':len(phase_samples),
                          'source_samples':sum(bool(p['source']) for p in phase_samples)}
        require(all(coverage[phase]['probes'].get(kind,0)>0 for kind in ('rpc','headers'))
                and coverage[phase]['samples']>0,f'missing phase coverage: {phase}')
    error_events = [e for e in events if e['kind'] in ('monitor_error','watchdog_error','operation_timeout')]
    require(not error_events,'error event retained')
    summary = {
        'evidence':str(evidence),'result_identity':{'bytes':result_path.stat().st_size,'sha256':sha(result_path)},
        'supervisor_identity':{'bytes':outer_path.stat().st_size,'sha256':sha(outer_path)},
        'completed':result.get('completed'),'inner_passed':result.get('passed'),'supervisor_passed':outer['passed'],
        'diagnostic_failures':result.get('failures',[]),'exception':result.get('exception'),
        'inner_monotonic_seconds':result['elapsed_seconds'],'inner_utc_span_seconds':span(result),
        'supervisor_monotonic_seconds':outer['elapsed_seconds'],'supervisor_utc_span_seconds':span(outer),
        'inner_utc_minus_monotonic_seconds':span(result)-result['elapsed_seconds'],
        'supervisor_utc_minus_monotonic_seconds':span(outer)-outer['elapsed_seconds'],
        'clock_caveat':'Both UTC and monotonic readings are retained. Their differences have no established cause; thread CPU and monotonic wall readings must not be used to infer CPU utilization.',
        'coverage':coverage,'error_events':error_events,
        'storage_comparison':result['storage_comparison'],
        'state_and_maintenance_events':[e for e in events if e['kind'] in
            ('live_state_verified','profile_live_state_verified','bodies_recovered','phase','service_stop')],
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
        raw_stderr = [json.loads(line) for line in (evidence/'profile-receiver.stderr').read_text().splitlines()
                      if line.strip().startswith('{')]
        raw_records = [r for r in raw_stderr if r.get('type')=='reorg_profile']
        raw_sessions = [r for r in raw_stderr if r.get('type')=='reorg_profile_session_end']
        require(raw_records==records,'parsed profile records differ from raw stderr')
        require(raw_sessions==[profile['session']],'raw profile session summary differs')
        require(profile['session']['errors']==profile['session']['dropped']==0,
                'profile recorder errors or drops')
        require(profile['session']['attempts']==profile['session']['records']==len(records),
                'profile session record counts differ')
        require([r['sequence'] for r in records]==list(range(1,len(records)+1)),
                'profile record sequence differs')
        require(all(r['errors']==0 for r in records),'per-record recorder error')
        require(all('reorg_profile' not in p.read_text() for p in evidence.glob('*.stderr')
                    if p.name!='profile-receiver.stderr'),'profiling outside receiver stderr')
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
        require(winner['outcome']=='returned' and winner['added'] and winner['tip_changed']
                and winner['indexed_reorg'] and winner['paths_recorded'] and winner['commit_acknowledged']
                and winner['candidate']==manifest['winner']['tip']
                and (winner['disconnected'],winner['connected_existing'],winner['connected_with_candidate'])==(510,510,511),
                'exact committed winner proof differs')
        repairs = [r for r in records if r['operation']=='restore_branch'
                   and r['outcome']=='returned' and r['repair_blocks']>0]
        require(all(r['commit_acknowledged'] for r in repairs),'returned repair lacks commit acknowledgement')
        repair_identity = lambda r:{k:r[k] for k in
            ('sequence','target','replay_through','repair_blocks','repair_nodes','repair_roots','validation_attempts','validation_transactions')}
        baseline_repairs = [r for r in baseline_result['profile_records']['records']
                            if r['operation']=='restore_branch' and r['outcome']=='returned' and r['repair_blocks']>0]
        require([repair_identity(r) for r in repairs]==[repair_identity(r) for r in baseline_repairs],
                'recorded repair lineages differ from baseline')
        baseline_winner = next(r for r in baseline_result['profile_records']['records']
                              if r['sequence']==baseline_result['profile_records']['winner_sequence'])
        def winner_metrics(r):
            omitted = next(p for p in r['phases'] if p['phase']=='omitted_replay')
            validation = next(p for p in r['phases'] if p['phase']=='omitted_validation')
            return {'wall_seconds':(r['end_monotonic_ns']-r['begin_monotonic_ns'])/1e9,
                    'thread_cpu_seconds':(r['end_thread_cpu_ns']-r['begin_thread_cpu_ns'])/1e9,
                    'undo_reads':sum(p['reads'] for p in r['undo_by_caller_phase']),
                    'omitted_markers':sum(p['omitted_markers'] for p in r['undo_by_caller_phase']),
                    'retained_decodes':sum(p['retained_decodes'] for p in r['undo_by_caller_phase']),
                    'validation_attempts':r['validation_attempts'],
                    'validation_transactions':r['validation_transactions'],
                    'omitted_replay_inclusive_seconds':omitted['inclusive_wall_ns']/1e9,
                    'caller_replay_stamp_seconds':sum(p['replay_wall_ns'] for p in r['undo_by_caller_phase'])/1e9,
                    'omitted_validation_exclusive_seconds':validation['exclusive_wall_ns']/1e9}
        summary['focused_comparison'] = {
            'baseline_result_sha256':sha(baseline_dir/Path(baseline_first['workdir']).name/'result.json'),
            'baseline_passed':baseline_result['passed'],'corrected_passed':result['passed'],
            'baseline_winner':winner_metrics(baseline_winner),'corrected_winner':winner_metrics(winner),
            'baseline_probe_maxima':baseline_result['observations']['max_probe_seconds'],
            'corrected_probe_maxima':observed['max_probe_seconds'],
            'same_recorded_repair_identities':[repair_identity(r) for r in repairs],
            'scope':'One matched focused instrumented diagnostic per source, with fixed signed inputs and criteria. Host scheduling/filesystem caches and clock behavior remain uncontrolled; this does not establish a sustained or shipping-build release result.'}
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
            'cpu_exceeds_wall_records':[t['sequence'] for t in timings if t['thread_cpu_seconds']>t['wall_seconds']],
            'returned_repairs':[repair_identity(r) for r in repairs],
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
    print(json.dumps({'summary_sha256':sha(OUT/'evidence-summary.json'),
                      'catalog_sha256':sha(catalog_path),'evidence_file_count':len(catalog['files']),
                      'inner_passed':result['passed'],'supervisor_passed':outer['passed'],
                      'raw_evidence_reconciled':not findings,'findings':findings,
                      'probe_counts':summary['probe_counts'],'max_probe_seconds':summary['max_probe_seconds'],
                      'comparison':summary.get('focused_comparison')},indent=2))
    if findings:
        raise SystemExit(1)

if __name__=='__main__':
    main()
