#!/usr/bin/env python3
"""Derive closed-run repair lineages from recorded counters and immutable headers.

No node commands, database writes, or workload execution.
"""
from contextlib import closing
import hashlib
import json
from pathlib import Path
import sqlite3
import struct

OUT = Path(__file__).resolve().parent
EVIDENCE = OUT/'cupid-focused-recovery-profile-hsi6qwei'
ROOT = Path('/home/LOCAL_USER/cupid-focused-recovery-profile-hsi6qwei')
SOURCE = Path('/home/LOCAL_USER/cupid-winning-reorg-profile-0kt4ts2j/src/src/chainstate.cpp')
SOURCE_SHA = 'f87c1a0a1338b76edc6fd8df23d1aa6dac10c4f5c976df9ebd8191c41bf4a51f'

def require(condition, message):
    if not condition:
        raise AssertionError(message)

def identity(path):
    digest = hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda: stream.read(1024*1024), b''):
            digest.update(chunk)
    return {'path':str(path),'bytes':path.stat().st_size,'sha256':digest.hexdigest()}

def row_digest(rows):
    canonical = [[v.hex() if isinstance(v,bytes) else v for v in row] for row in rows]
    return hashlib.sha256(json.dumps(canonical,separators=(',',':')).encode()).hexdigest()

def open_stopped(name):
    path = ROOT/name/'chainstate.sqlite'
    wal = path.with_name(path.name+'-wal')
    require(not wal.exists() or wal.stat().st_size == 0, f'nonempty WAL: {wal}')
    return path, sqlite3.connect(path.as_uri()+'?mode=ro&immutable=1',uri=True)

def main():
    result_path = EVIDENCE/'result.json'
    profile_path = EVIDENCE/'profile-records.json'
    manifest_path = OUT/'input-manifest.json'
    result = json.loads(result_path.read_text())
    profiles = json.loads(profile_path.read_text())
    manifest = json.loads(manifest_path.read_text())
    require(result['completed'] and not result['passed'], 'wrong closed baseline result')
    require(identity(SOURCE)['sha256']==SOURCE_SHA, 'profile source changed')
    records = profiles['records']
    winner = next(r for r in records if r['sequence']==profiles['winner_sequence'])
    repairs = [r for r in records if r['operation']=='restore_branch'
               and r['outcome']=='returned' and r['repair_blocks']>0]
    require(len(repairs)==6, 'repair record count changed')
    require(all(r['commit_acknowledged'] and r['repair_blocks']==r['repair_roots']
                and r['repair_blocks']==r['validation_attempts'] for r in repairs),
            'repair validation/commit evidence differs')
    ref_path, ref = open_stopped('reference')
    recv_path, recv = open_stopped('receiver')
    before_identities = [identity(ref_path),identity(recv_path)]
    with closing(ref),closing(recv):
        query = 'SELECT arrival,id,body_hash,work,state_hash FROM blocks ORDER BY arrival'
        reference_rows = ref.execute(query).fetchall()
        receiver_rows = recv.execute(query).fetchall()
        require(reference_rows==receiver_rows and len(reference_rows)==3511,
                'closed accepted histories differ')
        require(row_digest(reference_rows)==manifest['expected_live_state']['accepted_records']['sha256'],
                'accepted history differs from frozen live proof')
        prefix = [row for row in reference_rows if row[0]<=3200]
        require(len(prefix)==3200 and row_digest(prefix)==result['reconstruction']['prefix']['accepted']['sha256'],
                'initial accepted prefix differs')
        rows = ref.execute('SELECT b.id,b.arrival,m.header,b.undo FROM blocks b '
                           'JOIN block_metadata m ON m.id=b.id ORDER BY b.arrival').fetchall()
        require(len(rows)==3511 and len({row[0] for row in rows})==3511,
                'canonical graph incomplete')
        graph = {}
        canonical_undo = {}
        for block_id,arrival,header,undo in rows:
            require(len(header)==132, 'canonical header size differs')
            graph[block_id] = {'arrival':arrival,'height':struct.unpack_from('<Q',header,116)[0],
                               'previous':header[8:56]}
            require(not undo.startswith(b'UND1'), 'reference contains omitted undo')
            canonical_undo[block_id] = undo
        post_omissions = {row[0] for row in recv.execute('SELECT block_id FROM branch_omissions')}
        post_undo = dict(recv.execute('SELECT id,undo FROM blocks'))
        require(len(post_omissions)==result['initial_recovery']['after']['omitted_trees'],
                'closed tree omission count differs from live proof')
        require(len(post_undo)==3511, 'closed undo inventory differs')
        retained_undo = recv.execute('SELECT arrival,undo FROM blocks ORDER BY arrival').fetchall()
        retained_undo = [row for row in retained_undo if not row[1].startswith(b'UND1')]
        require({'rows':len(retained_undo),'sha256':row_digest(retained_undo)}
                ==manifest['expected_live_state']['retained_undo'],
                'closed retained undo differs from live proof')

    def info(block_id):
        if block_id not in graph:
            require(block_id.hex()==manifest['genesis'], 'missing canonical ancestor')
            return {'id':block_id.hex(),'height':0,'arrival':0,'branch':'genesis'}
        row=graph[block_id]
        return {'id':block_id.hex(),'height':row['height'],'arrival':row['arrival'],
                'branch':'common' if row['height']<=2490 else
                         ('old_selected_A' if row['arrival']<=3000 else 'competing_B')}

    old_tip = bytes.fromhex(manifest['initial']['tip'])
    new_parent = bytes.fromhex(winner['target'])
    old_ancestors = set()
    cursor=old_tip
    while cursor in graph:
        old_ancestors.add(cursor)
        cursor=graph[cursor]['previous']
    new_path=[]
    cursor=new_parent
    while cursor not in old_ancestors:
        require(cursor in graph, 'new branch lacks common ancestor')
        new_path.append(cursor)
        cursor=graph[cursor]['previous']
    common=cursor
    old_path=[]
    cursor=old_tip
    while cursor!=common:
        old_path.append(cursor)
        cursor=graph[cursor]['previous']
    require(info(common)['height']==2490 and len(old_path)==len(new_path)==510,
            'fork path differs from recorded 510/511 reorganization')
    require(graph[bytes.fromhex(winner['candidate'])]['previous']==new_parent,
            'winner parent mismatch')
    fork_ids=set(old_path+new_path)
    require(len(fork_ids)==1020, 'fork paths unexpectedly overlap')

    initial_omissions = {bid for bid,row in graph.items()
                         if row['arrival']<=3200 and row['height']<=2700 and row['height']%128!=0}
    initial_undo_omissions = {bid for bid,row in graph.items()
                             if row['arrival']<=3200 and row['height']<=2700}
    require(len(initial_omissions)==2877 and len(initial_undo_omissions)==2900,
            'frozen pruning predicate does not reproduce initial counts')
    remaining=set(initial_omissions)
    repaired=set()
    lineages=[]
    for record in repairs:
        target=bytes.fromhex(record['target'])
        ancestor=target
        lineage=[]
        while ancestor in remaining:
            lineage.append(ancestor)
            require(len(lineage)<=256, 'derived repair exceeds original replay bound')
            ancestor=graph[ancestor]['previous']
        lineage.reverse()
        base_length=len(lineage)
        require(base_length>0, 'recorded repair has empty derived base lineage')
        following=[]
        through=None
        if record['replay_through']:
            through=bytes.fromhex(record['replay_through'])
            cursor=through
            while cursor!=target and len(following)<255:
                require(cursor in graph, 'recorded replay hint missing from canonical history')
                if graph[cursor]['height']<=graph[target]['height']:
                    break
                following.append(cursor)
                cursor=graph[cursor]['previous']
            if cursor==target:
                following.reverse()
            else:
                following=[]
        needed=record['repair_blocks']-base_length
        require(0<=needed<=len(following), 'recorded repair count cannot follow canonical lineage')
        lineage.extend(following[:needed])
        require(len(lineage)==record['repair_blocks']<=256 and len(set(lineage))==len(lineage),
                'derived repair size mismatch')
        require(all(bid in remaining for bid in lineage), 'repair includes retained branch root')
        require(not (set(lineage)&repaired), 'successful repairs overlap')
        cursor=ancestor
        for bid in lineage:
            require(graph[bid]['previous']==cursor, 'derived lineage not contiguous')
            cursor=bid
        groups=[]
        for bid in lineage:
            item=info(bid)
            if groups and groups[-1]['branch']==item['branch'] and groups[-1]['last_height']+1==item['height']:
                groups[-1]['last_height']=item['height']
                groups[-1]['blocks']+=1
            else:
                groups.append({'branch':item['branch'],'first_height':item['height'],
                               'last_height':item['height'],'blocks':1})
        canonical_bytes=sum(len(canonical_undo[bid]) for bid in lineage)
        marker_bytes=sum(len(post_undo[bid]) for bid in lineage)
        require(all(post_undo[bid].startswith(b'UND1') for bid in lineage),
                'baseline repair unexpectedly retained canonical undo')
        lineages.append({'sequence':record['sequence'],'recorded_target':info(target),
                         'recorded_replay_through':info(through) if through else None,
                         'derived_retained_ancestor':info(ancestor),'derived_final_block':info(lineage[-1]),
                         'base_blocks':base_length,'lookahead_blocks':needed,
                         'recorded_replayed_blocks':record['repair_blocks'],
                         'recorded_restored_roots':record['repair_roots'],
                         'recorded_validation_attempts':record['validation_attempts'],
                         'recorded_commit_acknowledged':record['commit_acknowledged'],
                         'recorded_nodes':record['repair_nodes'],
                         'monotonic_seconds':(record['end_monotonic_ns']-record['begin_monotonic_ns'])/1e9,
                         'derived_ranges':groups,
                         'canonical_undo_payload_bytes':canonical_bytes,
                         'remaining_marker_payload_bytes':marker_bytes,
                         'payload_difference_bytes':canonical_bytes-marker_bytes,
                         'ordered_derived_lineage':[info(bid) for bid in lineage]})
        repaired.update(lineage)
        remaining.difference_update(lineage)
    require(remaining==post_omissions,
            'derived omission identities do not exactly match stopped post-recovery state')
    require(len(repaired)==463 and len(initial_omissions)-len(post_omissions)==463,
            'repair identity/count reconciliation differs')
    actual_undo_omissions={bid for bid,undo in post_undo.items() if undo.startswith(b'UND1')}
    require(actual_undo_omissions==initial_undo_omissions,
            'baseline post-recovery undo omissions differ from frozen initial pruning predicate')
    final_omitted=fork_ids&actual_undo_omissions
    require(len(final_omitted)==410, 'final fork omitted-undo set differs from recorder count')
    for caller in winner['undo_by_caller_phase']:
        require(caller['reads']==1020 and caller['omitted_markers']==410,
                'winner per-caller read/omission counts differ from canonical paths')
    intersection=final_omitted&repaired
    excluded=final_omitted-repaired
    def ordered(ids):
        return sorted(ids,key=lambda bid:(info(bid)['branch'],graph[bid]['height']))
    def payload(ids):
        return {'records':len(ids),'canonical_bytes':sum(len(canonical_undo[bid]) for bid in ids),
                'baseline_marker_bytes':sum(len(post_undo[bid]) for bid in ids),
                'difference_bytes':sum(len(canonical_undo[bid])-len(post_undo[bid]) for bid in ids)}
    after_identities=[identity(ref_path),identity(recv_path)]
    require(before_identities==after_identities,'read-only database identity changed')
    artifact={
        'method':'Read-only immutable SQLite comparison and deterministic lineage derivation; no node or workload.',
        'evidence_scope':[
            'Recorder directly captured target, optional replay hint, replayed block/root/validation counts and commit acknowledgement.',
            'Pre-recovery omission IDs and per-block replay IDs were not recorded. Initial IDs are derived from frozen cutoff 2700, interval 128 and exact first 3200 accepted records.',
            'Each ordered lineage is derived from canonical parent headers and recorded target/count/hint. Lookahead length uses the recorded successful replay count; transient body availability is not inferred.',
            'The union of derived removals exactly reconciles every actual post-recovery branch-omission ID. Source validates each replayed block, checks accepted undo commitment/root and commits atomically.',
            'Undo-byte quantities are BLOB payload measurements, not SQLite page growth, process memory, or a performance forecast.',
            'Baseline qualification remains failed; this analysis does not change either recorded outcome.'
        ],
        'identities':{'analysis_script':identity(Path(__file__)),'result':identity(result_path),
                      'profile_records':identity(profile_path),'manifest':identity(manifest_path),
                      'source':identity(SOURCE),'stopped_databases':before_identities},
        'source_locations':{'lineage':'src/chainstate.cpp:2412-2483',
                            'validation_and_commit':'src/chainstate.cpp:2740-2823',
                            'pruning_predicate':'src/chainstate.cpp:2854-2862'},
        'common_ancestor':info(common),
        'old_path_blocks':len(old_path),'new_existing_path_blocks':len(new_path),
        'initial_derived_tree_omissions':len(initial_omissions),
        'actual_post_tree_omissions':len(post_omissions),
        'all_post_omission_ids_match_derived':True,
        'repair_count':len(lineages),'derived_unique_repaired_blocks':len(repaired),
        'lineages':lineages,
        'final_fork_actual_omitted_undo':len(final_omitted),
        'derived_previously_validated_omitted_fork_undo':len(intersection),
        'omitted_fork_undo_outside_derived_repair_lineages':[info(bid) for bid in ordered(excluded)],
        'payloads':{'all_repaired':payload(repaired),'repaired_final_fork_omissions':payload(intersection),
                    'all_final_fork_omissions':payload(final_omitted)},
        'derived_initial_tree_omission_ids':sorted(bid.hex() for bid in initial_omissions),
        'actual_post_tree_omission_ids':sorted(bid.hex() for bid in post_omissions),
        'actual_final_fork_omitted_undo_ids':[info(bid) for bid in ordered(final_omitted)],
        'derived_repaired_final_fork_omitted_undo_ids':[info(bid) for bid in ordered(intersection)]
    }
    output=OUT/'repair-lineage-analysis.json'
    require(not output.exists(), 'analysis artifact already exists; do not overwrite')
    output.write_text(json.dumps(artifact,indent=2)+'\n')
    print(json.dumps({'artifact':identity(output),'repair_count':len(lineages),
                      'repaired':len(repaired),'omitted_fork_undo':len(final_omitted),
                      'derived_previously_validated':len(intersection),
                      'outside':[info(bid) for bid in ordered(excluded)],
                      'ranges':[{'sequence':r['sequence'],'ranges':r['derived_ranges'],
                                 'canonical_undo_payload_bytes':r['canonical_undo_payload_bytes']}
                                for r in lineages],
                      'payloads':artifact['payloads']},indent=2))

if __name__=='__main__':
    main()

