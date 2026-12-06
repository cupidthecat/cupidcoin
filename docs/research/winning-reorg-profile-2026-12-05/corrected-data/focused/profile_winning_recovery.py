#!/usr/bin/env python3
"""Corrected-source focused recovery profile; immutable inputs, no mining or wallet use."""
from contextlib import contextmanager
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import traceback

OUT = Path(__file__).resolve().parent
HELPER = OUT.parent/'release-comparison'/'qualify_extended_recovery.py'
HELPER_SHA = 'e8929338745afbaf1963b0f85a3e9ddfd5a3370b06886ec5c23a31896dd4f667'
HISTORY_SHA = 'c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69'
BASE = 'f1a4983f96113b57d0b82e8432c7c398ff03e9cf'
BASELINE_SPEC_SHA = 'c4f168374bc328533fced2125f2a5fd19bd5406ee3023babf2f03c7e69cb8f03'
STORAGE_SHA = 'e439b3aabdf8fe90319b942402b263243e5a3b639db9614ca140fed1728b6423'
h = None

def sha(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024*1024), b''):
            digest.update(chunk)
    return digest.hexdigest()

def require(condition, message):
    if not condition:
        raise AssertionError(message)

def verify_file(record, path=None):
    path = Path(path or record['path'])
    require(path.is_file() and not path.is_symlink(), f'input is not a regular file: {path}')
    require(path.stat().st_size == record['bytes'] and sha(path) == record['sha256'],
            f'input bytes changed: {path}')
    return path

def load_helper():
    require(sha(HELPER) == HELPER_SHA, 'frozen Release helper hash differs')
    spec = importlib.util.spec_from_file_location('frozen_release_helpers', HELPER)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module

@contextmanager
def profiled_receiver(directory, startup, source_peer):
    ordinary = h.ENV
    h.ENV = {**ordinary, 'CUPID_REORG_PROFILE_HEIGHT':'3001'}
    try:
        with h.service(directory, 'profile-receiver', startup=startup,
                       peer=source_peer, rpc=True) as service:
            # Only the receiver's spawn inherits the profiling selector.
            # Probes, later commands and provider retain the ordinary environment.
            h.ENV = ordinary
            yield service
    finally:
        h.ENV = ordinary

def check_initial_prefix(receiver, reference):
    checks = {}
    for name, receiver_query, source_query in (
            ('accepted', 'SELECT arrival,id,body_hash,work,state_hash FROM blocks ORDER BY arrival',
             'SELECT arrival,id,body_hash,work,state_hash FROM blocks WHERE arrival<=3200 ORDER BY arrival'),
            ('metadata', 'SELECT arrival,id,header,body_hash FROM block_metadata ORDER BY arrival',
             'SELECT arrival,id,header,body_hash FROM block_metadata WHERE arrival<=3200 ORDER BY arrival'),
            ('roots', 'SELECT block_id,root FROM branch_roots ORDER BY block_id',
             'SELECT r.block_id,r.root FROM branch_roots r JOIN blocks b ON b.id=r.block_id WHERE b.arrival<=3200 ORDER BY r.block_id')):
        actual, expected = h.sql(receiver,receiver_query),h.sql(reference,source_query)
        require(actual == expected and len(actual) == 3200,
                f'reconstructed initial {name} differs from canonical archive prefix')
        checks[name] = {'rows':len(actual),'sha256':h.row_digest(actual)}
    h.event('initial_prefix_verified',checks=checks)
    return checks

def reconstruct(manifest):
    h.begin_operation('preparation',300)
    old = Path(manifest['old_selected_snapshot']['path'])
    expected_files = manifest['old_selected_snapshot']['files']
    actual_names = sorted(path.relative_to(old).as_posix() for path in old.rglob('*') if path.is_file())
    require(actual_names == sorted(item['relative'] for item in expected_files),
            'old snapshot file inventory changed')
    for item in expected_files:
        verify_file(item)
    archive = verify_file(manifest['archive'])
    verify_file(manifest['source_result'])
    verify_file(manifest['source_supervision'])
    verify_file(manifest['archive_report_evidence'])
    receiver, reference = h.ROOT/'receiver', h.ROOT/'reference'
    shutil.copytree(old,receiver)
    for item in expected_files:
        verify_file(item,receiver/item['relative'])
    initial_old = h.njson(receiver,'info')
    require(initial_old['height']==3000 and initial_old['stored_blocks']==3000
            and initial_old['tip']==manifest['initial']['tip'], 'copied old selected state differs')
    report = json.loads(h.command(h.ARCHIVE,'restore','regtest',archive,reference,
                                  manifest['archive_report']['commitment'],timeout=300))
    require(report == manifest['archive_report'], 'restored provider archive report differs')
    h.migrate(reference)
    winner = h.njson(reference,'verify')
    require(winner['height']==3001 and winner['stored_blocks']==3511
            and winner['tip']==manifest['winner']['tip'], 'restored complete provider differs')
    with h.service(reference,'reconstruction-provider') as (peer,_):
        staged = h.njson(receiver,'sync',peer,'--stage-losing-forks','--max-blocks','200',
                         '--max-bytes','134217728','--max-time-ms','120000',timeout=150)
    require(staged['stop']=='block_limit' and staged['new_blocks']==200
            and staged['height']==3000, f'bounded reconstruction sync differs: {staged}')
    h.migrate(receiver)
    initial = h.njson(receiver,'verify')
    require(initial['height']==3000 and initial['stored_blocks']==3200
            and initial['tip']==manifest['initial']['tip'], 'reconstructed initial receiver differs')
    prefix = check_initial_prefix(receiver,reference)
    anchor = h.node(receiver,'restart-anchor')
    require(anchor == manifest['expected_anchor'], 'initial restart anchor differs')
    history = json.loads(h.command(h.ARCHIVE,'prune-history','regtest',archive,receiver,
                                  report['commitment'],anchor,300,timeout=300))
    trees = json.loads(h.command(h.ARCHIVE,'prune-branch-state','regtest',archive,receiver,
                                report['commitment'],anchor,300,128,timeout=300))
    before = h.counts(receiver)
    require(history['through_height']==2700 and trees['through_height']==2700,
            'initial cutoff differs')
    require(before == manifest['expected_pruned_counts'], 'pruned receiver counts differ')
    require(before['blocks']==3200 and before['omitted_bodies']==2900
            and before['omitted_trees']==2877, 'required recovery shape differs')
    rows = h.sql(reference,'SELECT header FROM block_metadata WHERE arrival BETWEEN 1 AND 16 ORDER BY arrival')
    require(len(rows)==16, 'common header page missing')
    genesis = rows[0][0][8:56].hex()
    require(genesis == manifest['genesis'], 'fixture genesis differs')
    page = bytes.fromhex(genesis)+b'\x01'+h.struct.pack('<I',16)+b''.join(row[0] for row in rows)
    h.finish_operation('preparation')
    h.RESULT['preparation_seconds'] = time.monotonic()-h.START
    require(h.RESULT['preparation_seconds']<=300, 'complete preparation exceeded bound')
    h.RESULT['preparation_complete'] = True
    h.RESULT['reconstruction'] = {'copied_old':initial_old,'archive_report':report,
        'bounded_sync':staged,'initial':initial,'winner':winner,'prefix':prefix,
        'anchor':anchor,'history_prune':history,'tree_prune':trees,'before':before}
    h.event('preparation_complete',seconds=h.RESULT['preparation_seconds'],
            reconstruction=h.RESULT['reconstruction'])
    return receiver,reference,anchor,genesis,page

def recover(receiver,reference,anchor,genesis,page,manifest,storage):
    startup = ('--indexed-chain-metadata','--disk-selected-state',
               '--restart-anchor',anchor,'--allow-omitted-bodies')
    source_peer = h.endpoint()
    probes = None
    with profiled_receiver(receiver,startup,source_peer) as (peer,process):
        probes = h.Probes(process,receiver,peer,reference,genesis,page,
                          'focused-profile',manifest['initial']['tip'])
        probes.start()
        try:
            h.pause(3)
            probes.coverage('baseline')
            before_ids = h.omitted_ids(receiver)
            probes.mark('initial-winning-recovery',required=True)
            began = time.monotonic()
            deadline = h.begin_operation('initial-winning-recovery',300)
            with h.service(reference,'profile-reference',listen=source_peer,rpc=True) as (_,source):
                probes.source_process = source
                converged = h.wait_tip(receiver,manifest['winner']['tip'],deadline,
                                       'initial-winning-recovery')
                restored = h.restored_bodies(receiver,reference,before_ids,
                                              'initial-winning-recovery',require_signed=True)
                expected = manifest['expected_restored_bodies']
                require(restored['count']==468 and restored['signed_blocks']==30,
                        'initial restored body counts differ')
                require(sorted(restored['records'],key=lambda r:r['id']) ==
                        sorted(expected['records'],key=lambda r:r['id']),
                        'initial restored body identities differ from retained Release recovery')
                live = h.compare_live(receiver,reference,'initial-winning-recovery')
                expected_live = dict(manifest['expected_live_state'])
                require(storage['changed_live_proof_keys']==['retained_undo']
                        and storage['original_retained_undo']==expected_live['retained_undo'],
                        'storage expectation changes more than retained canonical undo')
                expected_live['retained_undo'] = storage['expected_retained_undo']
                require(live == expected_live,
                        'live state proofs differ from frozen corrected storage expectation')
                # compare_live remains unchanged: every retained undo byte must
                # first equal the complete reference, including all added rows.
                h.RESULT['storage_comparison'] = {
                    'original_retained_undo':storage['original_retained_undo'],
                    'expected_retained_undo':storage['expected_retained_undo'],
                    'actual_retained_undo':live['retained_undo'],
                    'added_records':live['retained_undo']['rows']-
                                    storage['original_retained_undo']['rows'],
                    'expected_added_records':storage['expected_added_records'],
                    'expected_added_canonical_payload_bytes':
                        storage['expected_added_canonical_payload_bytes'],
                    'all_other_original_live_proofs_unchanged':True,
                    'all_retained_undo_bytes_equal_complete_reference':True}
                require(h.RESULT['storage_comparison']['added_records']==463,
                        'additional canonical undo inventory differs')
                h.event('corrected_storage_verified',**h.RESULT['storage_comparison'])
                after = h.counts(receiver)
                require(after['blocks']==3511 and converged['tip_height']==3001,
                        'winning selected height or accepted count differs')
                h.finish_operation('initial-winning-recovery')
                recovery = {'seconds':time.monotonic()-began,'body_retrieval':restored,
                            'live_state':live,'after':after,'tip':converged}
                require(recovery['seconds']<=300, 'reported complete recovery duration exceeded 300 seconds')
                h.RESULT['initial_recovery'] = recovery
                h.event('initial_recovery_complete',**recovery)
                probes.mark('steady-after-recovery',required=True)
                h.pause(3)
                probes.mark('final-idle',required=True)
                h.pause(3)
                observations = probes.finish()
                h.RESULT['observations'] = observations
        finally:
            probes.stop_and_join()
    reopened = h.njson(receiver,*startup,'info')
    require(reopened['tip']==converged['tip'] and reopened['stored_blocks']==3511,
            'clean reopen differs from live state')
    # This supported maintenance runs only after both live equality and reopen.
    tree_proof = h.compare_trees(receiver,reference,startup,'focused-profile')
    h.RESULT['reopened'] = reopened
    h.RESULT['retained_trees'] = tree_proof
    h.event('profile_state_verified',reopened=reopened,trees=tree_proof)

def verify_profile_records():
    path = h.LOGS/'profile-receiver.stderr'
    raw = path.read_text()
    require(raw.endswith('\n'), 'receiver stderr lacks a complete terminal line')
    records, summaries, order = [], [], []
    for line in raw.splitlines():
        if 'reorg_profile' not in line:
            continue
        item = json.loads(line)
        require(item.get('version')==1, 'unknown profiler record version')
        order.append(item.get('type'))
        if item.get('type')=='reorg_profile':
            records.append(item)
        elif item.get('type')=='reorg_profile_session_end':
            summaries.append(item)
        else:
            raise AssertionError('unknown profiler record type')
    require(len(summaries)==1 and order[-1]=='reorg_profile_session_end',
            'exactly one final receiver profiler summary is required')
    summary = summaries[0]
    require(summary['height']==3001 and summary['attempt_capacity']==128
            and summary['stack_capacity']==16 and summary['output_capacity']==32768,
            'profiler configuration differs from the reviewed recorder')
    require(summary['attempts']==summary['records']==len(records)>0
            and summary['dropped']==0 and summary['errors']==0,
            'profiler lost a record or reported an error')
    require([r['sequence'] for r in records]==list(range(1,len(records)+1)),
            'profiler sequence is incomplete')
    for record in records:
        require(record['errors']==0 and record['maximum_depth']<=16,
                'profiler record has capture errors')
        require(record['operation'] in ('accept_block','restore_branch')
                and record['outcome'] in ('returned','body_unavailable','branch_unavailable'),
                'profiler retained an unexpected operation/exception outcome')
        wall = record['end_monotonic_ns']-record['begin_monotonic_ns']
        cpu = record['end_thread_cpu_ns']-record['begin_thread_cpu_ns']
        require(wall>=0 and cpu>=0, 'profiler envelope clock went backward')
        phases = record['phases']
        require(phases and len({p['phase'] for p in phases})==len(phases),
                'profiler phase inventory is empty or duplicated')
        for phase in phases:
            require(all(isinstance(phase[key],int) and phase[key]>=0 for key in (
                'calls','unwound','exclusive_wall_ns','inclusive_wall_ns',
                'exclusive_cpu_ns','inclusive_cpu_ns')), 'profiler phase value is invalid')
            require(phase['unwound']<=phase['calls'], 'phase unwind count exceeds calls')
        for undo in record['undo_by_caller_phase']:
            require(undo['replay_completed']+undo['replay_unwound']<=undo['replay_started'],
                    'replay outcomes exceed started replay count')
        require(sum(p['exclusive_wall_ns'] for p in phases)==wall
                and sum(p['exclusive_cpu_ns'] for p in phases)==cpu,
                'exclusive phase sums do not partition the measured envelopes')
    manifest = json.loads((OUT/'input-manifest.json').read_text())
    winners = [r for r in records if r['operation']=='accept_block'
               and r['outcome']=='returned' and r['added'] and r['tip_changed']]
    require(len(winners)==1, 'expected exactly one successful final winning acceptance')
    winner = winners[0]
    require(winner['height']==3001 and winner['candidate']==manifest['winner']['tip']
            and winner['previous_tip']==manifest['initial']['tip']
            and winner['paths_recorded'] and winner['indexed_reorg'] and winner['commit_acknowledged']
            and winner['disconnected']==510 and winner['connected_existing']==510
            and winner['connected_with_candidate']==511,
            'profiled winning acceptance differs from the canonical reorganization')
    repairs = [r for r in records if r['operation']=='restore_branch'
               and r['outcome']=='returned' and r['repair_blocks']>0]
    require(repairs, 'live branch-repair captures are missing')
    require(all(r['commit_acknowledged'] for r in repairs),
            'a completed live branch repair lacks commit acknowledgement')
    expected_phases = {'fork_paths','scratch_reconstruction','parent_key_check',
                       'primary_apply','selected_state_check','node_policy','owner_prepare',
                       'primary_commit','pending_persistence','fee_publication'}
    require(expected_phases.issubset({p['phase'] for p in winner['phases'] if p['calls']>0}),
            'successful winner lacks required attribution phases')
    require(sum(u['omitted_markers'] for u in winner['undo_by_caller_phase'])>0
            and sum(u['replay_started'] for u in winner['undo_by_caller_phase'])>0
            and sum(u['replay_completed'] for u in winner['undo_by_caller_phase'])>0,
            'successful winner lacks actual omitted-undo replay attribution')
    for other in h.LOGS.glob('*.stderr'):
        if other != path:
            require('reorg_profile' not in other.read_text(),
                    f'profiling was unexpectedly enabled outside receiver: {other.name}')
    result = {'session':summary,'records':records,'winner_sequence':winner['sequence'],
              'returned_repairs':len(repairs),'stderr_sha256':sha(path),
              'attribution':'Exclusive phases partition envelopes; inclusive and replay-attribution timings overlap.'}
    (h.LOGS/'profile-records.json').write_text(json.dumps(result,indent=2))
    h.event('profile_records_verified',records=len(records),winner_sequence=winner['sequence'],
            returned_repairs=len(repairs),summary=summary)
    return result

def main():
    global h
    parser = argparse.ArgumentParser()
    parser.add_argument('--execution-spec',required=True,type=Path)
    parser.add_argument('--spec-sha256',required=True)
    args = parser.parse_args()
    require(os.environ.get('CUPID_FOCUSED_SUPERVISED')=='1',
            'execute only through the focused supervisor')
    spec_bytes = args.execution_spec.read_bytes()
    require(hashlib.sha256(spec_bytes).hexdigest()==args.spec_sha256,
            'execution specification hash differs')
    spec = json.loads(spec_bytes)
    require(spec['source_revision']==BASE and spec['build_configuration']=='Release',
            'profile must use the reviewed candidate Release source/configuration')
    require(spec['history']['sha256']==HISTORY_SHA, 'archive helper identity differs')
    core, archive = verify_file(spec['core']),verify_file(spec['history'])
    verify_file(spec['instrumentation_patch'])
    verify_file(spec['production_patch'])
    require(spec['baseline_execution_spec']['sha256']==BASELINE_SPEC_SHA,
            'failed focused baseline identity differs')
    verify_file(spec['baseline_execution_spec'])
    storage_path = OUT/'storage-expectations.json'
    require(spec['storage_expectations']['sha256']==STORAGE_SHA
            and sha(storage_path)==STORAGE_SHA, 'frozen storage expectation differs')
    verify_file(spec['storage_expectations'],storage_path)
    storage = json.loads(storage_path.read_text())
    require(storage['baseline_failed'] and storage['expected_added_records']==463
            and storage['expected_retained_undo']['rows']==1074
            and storage['per_repair_new_undo_budget_bytes']==262144,
            'reviewed canonical undo storage expectation differs')
    manifest_path = OUT/'input-manifest.json'
    require(sha(manifest_path)==spec['input_manifest_sha256'], 'input manifest hash differs')
    manifest = json.loads(manifest_path.read_text())
    h = load_helper()
    h.CORE, h.ARCHIVE = core, archive
    h.MAX_TOTAL, h.MAX_SETUP = 900,300
    h.START = time.monotonic()
    h.DEADLINE = h.START+h.MAX_TOTAL
    h.ROOT = Path(tempfile.mkdtemp(prefix='cupid-corrected-recovery-profile-',dir='/home/LOCAL_USER'))
    h.LOGS = h.ROOT/'evidence'
    h.LOGS.mkdir()
    (h.ROOT/'temp').mkdir(mode=0o700)
    h.ENV = {**os.environ,'TMPDIR':str(h.ROOT/'temp'),'SQLITE_TMPDIR':str(h.ROOT/'temp')}
    h.ENV.pop('CUPID_REORG_PROFILE_HEIGHT',None)
    h.EVENTS = (h.LOGS/'events.jsonl').open('x',buffering=1)
    h.RESULT = {'configuration':'corrected-source-instrumented-winning-recovery','completed':False,
        'started_utc':h.utc(),'workdir':str(h.ROOT),'source_revision':BASE,
        'monotonic_origin_seconds':h.START,
        'monotonic_clock':time.get_clock_info('monotonic').implementation,
        'execution_spec':spec,'execution_spec_sha256':args.spec_sha256,
        'input_manifest_sha256':sha(manifest_path),'helper_sha256':HELPER_SHA,
        'storage_expectations_sha256':STORAGE_SHA,'baseline_execution_spec_sha256':BASELINE_SPEC_SHA,
        'driver_sha256':sha(Path(__file__)),'plan_sha256':sha(OUT/'PLAN.md'),
        'platform':platform.uname()._asdict(),'loadavg_start':os.getloadavg(),
        'criteria':{'whole_seconds':900,'preparation_seconds':300,
                    'initial_recovery_seconds':300,'probe_seconds':2,'probe_timeout_seconds':5,
                    'max_process_rss_bytes':h.MAX_RSS,'max_disposable_bytes':h.MAX_DISK},
        'preparation_complete':False,'failures':[]}
    for path in (Path(__file__),OUT/'supervise_focused_profile.py',OUT/'PLAN.md',
                 OUT/'prepare_profile_inputs.py',OUT/'prepare_corrected_profile_inputs.py',
                 storage_path,manifest_path,args.execution_spec,HELPER):
        shutil.copy2(path,h.LOGS/path.name)
    shutil.copy2(Path(spec['instrumentation_patch']['path']),h.LOGS/'instrumentation.patch')
    shutil.copy2(Path(spec['production_patch']['path']),h.LOGS/'production.patch')
    h.WATCHDOG_THREAD = threading.Thread(target=h.watchdog,daemon=True)
    h.WATCHDOG_THREAD.start()
    h.event('profile_start',criteria=h.RESULT['criteria'])
    print(json.dumps({'workdir':str(h.ROOT),'driver_sha256':h.RESULT['driver_sha256']}),flush=True)
    fixture = reconstruct(manifest)
    recover(*fixture,manifest,storage)
    h.RESULT['profile_records'] = verify_profile_records()
    h.RESULT['completed'] = True

if __name__ == '__main__':
    try:
        main()
    except BaseException as error:
        if h is None:
            raise
        h.RESULT['exception'] = f'{type(error).__name__}: {error}'
        h.RESULT['traceback'] = traceback.format_exc()
        h.RESULT['failures'].append(h.RESULT['exception'])
        if h.EVENTS is not None:
            h.event('profile_failure',error=h.RESULT['exception'])
    finally:
        if h is not None:
            with h.ACTIVE_LOCK:
                active = list(h.ACTIVE)
            for process in active:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)
            h.WATCHDOG_DONE.set()
            if h.WATCHDOG_THREAD is not None:
                h.WATCHDOG_THREAD.join()
            if h.EVENTS is not None:
                h.EVENTS.close()
            h.RESULT['elapsed_seconds'] = time.monotonic()-h.START
            h.RESULT['finished_utc'] = h.utc()
            h.RESULT['loadavg_end'] = os.getloadavg()
            if h.RESULT['elapsed_seconds']>900:
                h.RESULT['failures'].append('focused profile exceeded 900 seconds')
            h.RESULT['passed'] = bool(h.RESULT.get('completed')) and not h.RESULT['failures']
            if h.LOGS is not None:
                (h.LOGS/'result.json').write_text(json.dumps(h.RESULT,indent=2))
                destination = OUT/h.ROOT.name
                shutil.copytree(h.LOGS,destination)
                h.RESULT['elapsed_seconds'] = time.monotonic()-h.START
                h.RESULT['finished_utc'] = h.utc()
                if h.RESULT['elapsed_seconds']>900 and 'focused profile exceeded 900 seconds' not in h.RESULT['failures']:
                    h.RESULT['failures'].append('focused profile exceeded 900 seconds')
                h.RESULT['passed'] = bool(h.RESULT.get('completed')) and not h.RESULT['failures']
                (h.LOGS/'result.json').write_text(json.dumps(h.RESULT,indent=2))
                (destination/'result.json').write_text(json.dumps(h.RESULT,indent=2))
                print(json.dumps({'passed':h.RESULT['passed'],'completed':h.RESULT.get('completed'),
                                  'failures':h.RESULT['failures'],'evidence':str(destination)}),flush=True)
    sys.exit(0 if h is not None and h.RESULT.get('passed') else 1)
