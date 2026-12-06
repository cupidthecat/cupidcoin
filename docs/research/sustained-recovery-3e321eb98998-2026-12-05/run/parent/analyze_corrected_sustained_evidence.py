#!/usr/bin/env python3
"""Reconcile copied closed sustained evidence; never query or inspect live node state."""
from collections import Counter
from datetime import datetime
import hashlib
import json
import math
from pathlib import Path
import statistics

out = Path(__file__).resolve().parent
supervision = json.loads((out/'supervision-result.json').read_text())
first = json.loads((out/'supervised.stdout').read_text().splitlines()[0])
evidence = out / Path(first['workdir']).name
result = json.loads((evidence/'result.json').read_text())
events = [json.loads(line) for line in (evidence/'events.jsonl').read_text().splitlines()]
expected_spec='79ab5c176bb7d86ca091594e4d33dd624f9b9fbf2d768ea42c0098d2c2bbc798'
expected_source='3e321eb98998db10019da058881cd97ea0348ef8'
spec=json.loads((evidence/'execution-spec.json').read_text())
findings = []
def require(test,message):
    if not test:
        findings.append(message)
def span(start,end):
    return (datetime.fromisoformat(end)-datetime.fromisoformat(start)).total_seconds()
def distribution(values):
    ordered = sorted(value for value in values if value is not None)
    if not ordered:
        return None
    return {'count':len(ordered),'min':ordered[0],'median':statistics.median(ordered),
            'p95_nearest_rank':ordered[max(0,math.ceil(.95*len(ordered))-1)],'max':ordered[-1]}
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()

summary = {
    'attempt':result['attempt'],'evidence':str(evidence),'completed':result.get('completed'),
    'candidate':result.get('candidate'),'execution_spec_sha256':result.get('execution_spec_sha256'),
    'result_identity':{'bytes':(evidence/'result.json').stat().st_size,'sha256':sha(evidence/'result.json')},
    'supervisor_identity':{'bytes':(out/'supervision-result.json').stat().st_size,'sha256':sha(out/'supervision-result.json')},
    'package':spec['artifacts']['package_archive'],'binaries':result.get('binaries'),
    'criteria':result['criteria'],
    'inner_passed':result.get('passed'),'supervisor_passed':supervision.get('passed'),
    'inner_monotonic_seconds':result['elapsed_seconds'],
    'inner_utc_span_seconds':span(result['started_utc'],result['finished_utc']),
    'supervisor_monotonic_seconds':supervision['elapsed_seconds'],
    'supervisor_utc_span_seconds':span(supervision['started_utc'],supervision['finished_utc']),
    'event_counts':dict(Counter(item['kind'] for item in events)),
    'cycles':[],
}
require(sha(evidence/'execution-spec.json')==sha(out/'execution-spec.json')==expected_spec
        ==result['execution_spec_sha256']==supervision['execution_spec_sha256'],
        'exact execution-spec binding differs')
require(result.get('candidate')==result.get('implementation')==supervision.get('candidate')
        ==spec['candidate']['source_revision']==expected_source,'exact candidate binding differs')
require(result['binaries']==spec['binaries'],'executed binary identities differ')
for name,expected in spec['controls'].items():
    require(sha(evidence/name)==sha(out/name)==expected,name+' frozen control differs')
for key,name in (('package_identity','release-package-identity.json'),
                 ('attestation_bundle','package-attestation.jsonl'),
                 ('attestation_verification','retained-bundle-verification.json')):
    require(sha(evidence/name)==spec['artifacts'][key]['sha256'],key+' retained provenance differs')
summary['inner_utc_minus_monotonic_seconds']=summary['inner_utc_span_seconds']-summary['inner_monotonic_seconds']
summary['supervisor_utc_minus_monotonic_seconds']=summary['supervisor_utc_span_seconds']-summary['supervisor_monotonic_seconds']
summary['clock_scope']='Unadjusted paired UTC and monotonic spans; their difference has no established cause.'
require(supervision['returncode'] == (0 if result.get('passed') else 1),
        'supervisor return code differs from inner diagnostic outcome')
summary['diagnostic_failures'] = result.get('failures',[])
for name,key in (('qualify_extended_recovery.py','harness_sha256'),('PLAN.md','plan_sha256')):
    actual = sha(evidence/name)
    require(actual == result[key] == supervision[key],name+' provenance hash differs')
require(not supervision['timed_out'] and not supervision['leftover_process_group'],
        'supervisor reports timeout or leftover children')
command_ends = [item for item in events if item['kind']=='command_end']
stops = [item for item in events if item['kind']=='service_stop']
summary['failed_commands'] = [item for item in command_ends if item['returncode']]
require(not summary['failed_commands'] or not result.get('passed'),
        'an inner pass ignored a nonzero command')
require(all(item['returncode']==0 and item['seconds']<=10 for item in stops),'service exit gate differs')
summary['command_completions'] = len(command_ends)
command_starts=[e for e in events if e['kind']=='command_start']
command_spawns=[e for e in events if e['kind']=='command_spawn']
require(Counter(e['label'] for e in command_starts)==Counter(e['label'] for e in command_ends)
        ==Counter(e['label'] for e in command_spawns),'command lifecycle labels differ')
summary['runtime_error_events']=[e for e in events if e['kind'] in
    ('trial_failure','watchdog_failure','monitor_failure','command_timeout','command_cancelled',
     'offer_transport_failure','process_memory_limit','process_memory_unresolved')]
require(not result.get('passed') or not summary['runtime_error_events'],'passing result ignored a runtime failure')
growth_payments=[e for e in events if e['kind']=='signed_batch' and '-growth-' in e.get('label','')]
summary['active_payment_count']=len(growth_payments)
summary['growth_payments_by_cycle']=dict(Counter(e['label'].split('-growth-')[0] for e in growth_payments))
require(not result.get('completed') or len(growth_payments)==60,'completed run lacks sixty active payments')
summary['service_stops'] = stops
summary['peak_disposable_bytes'] = max((e['bytes'] for e in events if e['kind']=='disposable_bytes'),default=0)
require(not result.get('passed') or summary['peak_disposable_bytes']<=4*1024**3,
        'passing result ignored disposable-file limit')
require(not result.get('passed') or all(e['VmRSS']<=512*1024**2 and e['VmHWM']<=512*1024**2
        and (not e['source'] or (e['source']['VmRSS']<=512*1024**2 and e['source']['VmHWM']<=512*1024**2))
        for e in events if e['kind']=='resource'),'passing result ignored sampled RSS/high-water limit')
summary['exit_sampling_resolutions'] = [e for e in events if e['kind']=='process_memory_exit_resolved']
summary['signed_batches'] = len([e for e in events if e['kind']=='signed_batch'])
require(summary['signed_batches']==len(result['signed_batches']),'signed batch count differs')
require(all(e['confirmed']['status']=='confirmed' for e in result['signed_batches']),
        'a recorded payment lacks confirmed status')
require(not result.get('completed') or len(result['cycles'])==3,
        'a completed result lacks three complete cycles')
for cycle in result['cycles']:
    label = f"cycle-{cycle['cycle']}"
    probes = [e for e in events if e['kind']=='probe' and e['cycle']==label]
    resources = [e for e in events if e['kind']=='resource' and e['cycle']==label]
    cold = [e for e in events if e['kind']=='cold_repair_complete' and e['cycle']==label]
    row = {key:cycle[key] for key in ('cycle','cutoff','before','after','reference_after','active_seconds',
                                      'peak_rss_bytes','source_peak_rss_bytes','peak_named_directory_bytes',
                                      'peak_open_unlinked_regular_bytes','max_sampling_gap_seconds')}
    row['live_state_before_stop']=cycle['live_state_before_stop']
    row['reopened']=cycle['reopened']
    row['probes'] = {}
    row['phase_maximum_seconds'] = {}
    for probe in probes:
        phase = probe['phase']
        for group in ('growth','steady','cold-parent'):
            if phase.startswith(group):
                phase = group
                break
        maxima = row['phase_maximum_seconds'].setdefault(phase,{})
        maxima[probe['probe']] = max(maxima.get(probe['probe'],0),probe['seconds'])
    row['cold_repairs'] = [{k:e[k] for k in ('parent_height','ancestor_height','seconds')}
                           | {'restored_bodies':e['body_retrieval']['count']} for e in cold]
    row['resource_samples'] = len(resources)
    row['source_resource_samples'] = sum(e['source'] is not None for e in resources)
    row['steady_first_quarter'] = cycle['steady_first_quarter']
    row['steady_last_quarter'] = cycle['steady_last_quarter']
    row['materialized_nodes'] = cycle['trees_before_next_maintenance']['materialized_nodes']['rows']
    row['authenticated_collection'] = cycle['trees_before_next_maintenance']['authenticated_collection']
    require(len(resources)==cycle['resource_samples'],label+' resource sample count differs')
    require(max(e['VmHWM'] for e in resources)==cycle['peak_rss_bytes'],label+' receiver peak differs')
    require(max(e['source']['VmHWM'] for e in resources if e['source'] is not None)==cycle['source_peak_rss_bytes'],
            label+' source peak differs')
    require(len(cold)==3,label+' cold repair count differs')
    for kind in ('rpc','headers'):
        matching = [e for e in probes if e['probe']==kind]
        row['probes'][kind] = {'complete_seconds':distribution([e['seconds'] for e in matching]),
                              'request_seconds':distribution([e['request_seconds'] for e in matching]),
                              'failures':sum(e['error'] is not None or e['seconds']>2 for e in matching)}
        require(len(matching)==cycle['probe_counts'][kind],label+' '+kind+' probe count differs')
        require(max(e['seconds'] for e in matching)==cycle['max_probe_seconds'][kind],label+' '+kind+' maximum differs')
        require(row['probes'][kind]['failures']==sum(e['probe']==kind for e in cycle['probe_failures']),
                label+' '+kind+' reported failure count differs')
        for phase in cycle['required_phases']:
            require(any(e['phase']==phase for e in matching),label+' '+kind+' missing phase '+phase)
    for phase in cycle['required_phases']:
        require(any(e['phase']==phase for e in resources),label+' missing resource phase '+phase)
    require(300<=cycle['active_seconds']<=450,label+' active interval outside frozen bounds')
    require(cycle['cutoff']==(2700,3981,5261)[cycle['cycle']-1],label+' cutoff differs')
    require(len(cycle['growth_batches'])==20,label+' growth-batch count differs')
    require(cycle['reopened']['height']==3001+cycle['cycle']*1280,
            label+' selected height differs from fixed growth')
    live=[e for e in events if e['kind']=='live_state_verified' and e['cycle']==label]
    window=[e for e in events if e['kind']=='active_window_complete' and e['cycle']==label]
    cycle_stops=[e for e in stops if e['label'] in (label,label+'-reference')]
    require(len(live)==len(window)==1 and len(cycle_stops)==2,label+' live/stop event coverage differs')
    if live and window and cycle_stops:
        require(live[0]['checks']==cycle['live_state_before_stop'],label+' retained live proof differs')
        require(live[0]['t']<window[0]['t']<min(e['t'] for e in cycle_stops),
                label+' live proof did not precede both service stops')
        row['proof_order']={'live_t':live[0]['t'],'window_complete_t':window[0]['t'],
                            'stops':[{k:e[k] for k in ('label','t','returncode')} for e in cycle_stops]}
    for repair in cold:
        require(repair['replies'][0]=='rejected' and repair['replies'][-1]=='accepted',
                label+' cold-repair reply contract differs')
        require(repair['after']['tip']==repair['before']['tip']
                and repair['after']['blocks']==repair['before']['blocks']+1,
                label+' losing repair changed selected history or record count')
        require(repair['body_retrieval']['count']==repair['parent_height']%128
                ==repair['before']['omitted_trees']-repair['after']['omitted_trees'],
                label+' actual body/lineage recovery differs')
        require(repair['seconds']<=180,label+' repair duration exceeds fixed bound')
    summary['cycles'].append(row)

summary['all_observed_cycles'] = []
for label in sorted({e['cycle'] for e in events if e['kind']=='resource'}):
    probes = [e for e in events if e['kind']=='probe' and e['cycle']==label]
    resources = [e for e in events if e['kind']=='resource' and e['cycle']==label]
    growth = [e for e in events if e['kind']=='converged' and e['phase'].startswith(label+'-growth-')]
    repairs = [e for e in events if e['kind']=='cold_repair_complete' and e['cycle']==label]
    phase_maxima = {}
    for probe in probes:
        phase = probe['phase']
        for group in ('growth','steady','cold-parent'):
            if phase.startswith(group):
                phase = group
                break
        maxima = phase_maxima.setdefault(phase,{})
        maxima[probe['probe']] = max(maxima.get(probe['probe'],0),probe['seconds'])
    summary['all_observed_cycles'].append({
        'cycle':label,'completed':any(e['kind']=='cycle_complete' and e['cycle']==label for e in events),
        'completed_growth_batches':len(growth),'completed_cold_repairs':len(repairs),
        'last_converged_height':growth[-1]['info']['tip_height'] if growth else None,
        'probes':{kind:distribution([e['seconds'] for e in probes if e['probe']==kind]) for kind in ('rpc','headers')},
        'failed_probes':[e for e in probes if e['error'] or e['seconds']>2],
        'resource_samples':len(resources),'peak_receiver_rss':max(e['VmHWM'] for e in resources),
        'peak_reference_rss':max((e['source']['VmHWM'] for e in resources if e['source']),default=None),
        'peak_named_directory_bytes':max(e['named_directory_bytes'] for e in resources),
        'peak_open_unlinked_regular_bytes':max(e['open_unlinked_regular_bytes'] for e in resources),
        'phase_maximum_seconds':phase_maxima,
        'cold_repairs':[{k:e[k] for k in ('parent_height','ancestor_height','seconds')}
                        | {'restored_bodies':e['body_retrieval']['count'],
                           'signed_block_bodies':e['body_retrieval']['signed_blocks']} for e in repairs]})
initial = next((e for e in events if e['kind']=='initial_recovery_complete'),None)
if initial:
    summary['initial_recovery'] = {k:v for k,v in initial.items() if k!='body_retrieval'}
    summary['initial_recovery']['body_retrieval'] = {k:v for k,v in initial['body_retrieval'].items() if k!='records'}
final = result.get('final')
if final:
    summary['final'] = final
    for name,key in (('final-reference.archive','reference_archive_sha256'),
                     ('final-recovered.archive','restored_archive_sha256')):
        require(sha(evidence/name)==final[key],name+' digest differs')
    require(final['reference_archive_sha256']==final['restored_archive_sha256'],
            'full archive byte digests differ')
summary['preparation_monotonic_seconds'] = result.get('preparation_seconds')
summary['total_active_monotonic_seconds'] = result.get('active_seconds')
summary['scope']='Finite local regtest package qualification with a same-implementation reference; no independent operator, external security or independent rebuild claim.'
if result.get('completed'):
    require(summary['preparation_monotonic_seconds']<=900,'preparation limit exceeded')
    require(summary['inner_monotonic_seconds']<=2700 and summary['supervisor_monotonic_seconds']<=2700,
            'whole-run limit exceeded')
    require(900<=summary['total_active_monotonic_seconds']<=1350,'total active-window bounds differ')
    require(sum(len(c['cold_repairs']) for c in result['cycles'])==9,'completed run lacks nine repairs')
    require(final is not None,'completed run lacks final replay proof')
    if final:
        require(final['reference_anchor']==final['restored_anchor'],'final anchors differ')
        require(final['verified']['height']==6841 and final['receiver_counts']['blocks']==7360,
                'final fixed-workload height/record count differs')
        final_event=next(e for e in events if e['kind']=='final_replay_verified')
        require(all(e['t']<final_event['t'] for e in events if e['kind']=='live_state_verified'),
                'final replay did not follow all live proofs')
    require(not result.get('passed') or all(not c['probe_failures'] and not c['monitor_errors']
                                          for c in result['cycles']),
            'passing result ignored observation failures')
summary['findings'] = findings
summary['raw_evidence_reconciled'] = not findings
catalog = {'evidence':str(evidence),'files':[
    {'path':str(path.relative_to(evidence)),'bytes':path.stat().st_size,'sha256':sha(path)}
    for path in sorted(evidence.rglob('*')) if path.is_file()]}
with (out/'evidence-digests.json').open('x') as stream:
    stream.write(json.dumps(catalog,indent=2)+'\n')
summary['evidence_file_count'] = len(catalog['files'])
summary['evidence_catalog_sha256'] = sha(out/'evidence-digests.json')
with (out/'evidence-summary.json').open('x') as stream:
    stream.write(json.dumps(summary,indent=2)+'\n')
print(json.dumps({'summary_sha256':sha(out/'evidence-summary.json'),
                  'catalog_sha256':sha(out/'evidence-digests.json'),
                  'evidence_file_count':summary['evidence_file_count'],
                  'inner_passed':summary['inner_passed'],'supervisor_passed':summary['supervisor_passed'],
                  'completed':summary['completed'],'raw_evidence_reconciled':not findings,
                  'findings':findings,'event_counts':summary['event_counts'],
                  'active_payments':summary['active_payment_count'],
                  'inner_monotonic_seconds':summary['inner_monotonic_seconds'],
                  'inner_utc_span_seconds':summary['inner_utc_span_seconds'],
                  'supervisor_monotonic_seconds':summary['supervisor_monotonic_seconds'],
                  'supervisor_utc_span_seconds':summary['supervisor_utc_span_seconds']},indent=2))
if findings:
    raise SystemExit(1)

