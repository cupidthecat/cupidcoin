#!/usr/bin/env python3
"""Freeze exact storage expectations from the closed baseline; no node execution."""
from contextlib import closing
import hashlib
import json
from pathlib import Path
import shutil
import sqlite3

OUT=Path(__file__).resolve().parent
BASELINE=OUT.parent/'focused-profile'
RUN=BASELINE/'cupid-focused-recovery-profile-hsi6qwei'
ROOT=Path('/home/LOCAL_USER/cupid-focused-recovery-profile-hsi6qwei')
BUDGET=256*1024
PINNED={
    'input-manifest.json':'fd3d303c98fa35b69201bf544d9b0ab54be38740aae840ec89f05d0b34b914b1',
    'prepare_profile_inputs.py':'084d3df4e0f9473aa46fbec8c0fc892ffa7dc6f814bfc3ec4fe637899ac2247a',
    'repair-lineage-analysis.json':'b1831b4ce05d7a917ef7c63795a27d9dd06fddefcf676b6dc6f4c8ab4239d0df',
    'execution-spec.json':'c4f168374bc328533fced2125f2a5fd19bd5406ee3023babf2f03c7e69cb8f03',
}
def require(condition,message):
    if not condition:
        raise AssertionError(message)
def identity(path):
    digest=hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda:stream.read(1024*1024),b''):
            digest.update(chunk)
    return {'path':str(path),'bytes':path.stat().st_size,'sha256':digest.hexdigest()}
def row_digest(rows):
    canonical=[[v.hex() if isinstance(v,bytes) else v for v in row] for row in rows]
    return hashlib.sha256(json.dumps(canonical,separators=(',',':')).encode()).hexdigest()
def stopped(name):
    path=ROOT/name/'chainstate.sqlite'
    wal=path.with_name(path.name+'-wal')
    require(not wal.exists() or wal.stat().st_size==0, f'nonempty WAL: {wal}')
    return path,sqlite3.connect(path.as_uri()+'?mode=ro&immutable=1',uri=True)

def main():
    identities={}
    for name,digest in PINNED.items():
        item=identity(BASELINE/name)
        require(item['sha256']==digest,f'baseline input changed: {name}')
        identities[name]=item
    result_path=RUN/'result.json'
    baseline_result=json.loads(result_path.read_text())
    require(identity(result_path)['sha256']=='0cd599f0c084b8512edab1f413608bcb1839e34ff8ff940021163bbd4770f3e3',
            'closed baseline result changed')
    require(baseline_result['completed'] and not baseline_result['passed'],
            'baseline outcome must remain failed')
    manifest=json.loads((BASELINE/'input-manifest.json').read_text())
    lineage=json.loads((BASELINE/'repair-lineage-analysis.json').read_text())
    require(lineage['all_post_omission_ids_match_derived'] and lineage['repair_count']==6
            and lineage['derived_unique_repaired_blocks']==463,
            'reviewed lineage derivation differs')
    reference_path,reference=stopped('reference')
    receiver_path,receiver=stopped('receiver')
    databases=[identity(reference_path),identity(receiver_path)]
    with closing(reference),closing(receiver):
        reference_rows=reference.execute('SELECT arrival,id,undo FROM blocks ORDER BY arrival').fetchall()
        receiver_rows=receiver.execute('SELECT arrival,id,undo FROM blocks ORDER BY arrival').fetchall()
    require(len(reference_rows)==len(receiver_rows)==3511,'canonical accepted count differs')
    ref={bid:(arrival,undo) for arrival,bid,undo in reference_rows}
    actual={bid:(arrival,undo) for arrival,bid,undo in receiver_rows}
    baseline_retained=[(arrival,undo) for arrival,bid,undo in receiver_rows if not undo.startswith(b'UND1')]
    baseline_proof={'rows':len(baseline_retained),'sha256':row_digest(baseline_retained)}
    require(baseline_proof==manifest['expected_live_state']['retained_undo'],
            'baseline retained undo proof differs')
    baseline_ids={bid for arrival,bid,undo in receiver_rows if not undo.startswith(b'UND1')}
    new_ids=set()
    by_repair=[]
    for repair in lineage['lineages']:
        ids=[bytes.fromhex(row['id']) for row in repair['ordered_derived_lineage']]
        require(not (set(ids)&new_ids),'derived repair sets overlap')
        require(not (set(ids)&baseline_ids),'derived repair includes already retained undo')
        require(len(ids)==repair['recorded_replayed_blocks'],'derived repair size differs')
        payload=sum(len(ref[bid][1]) for bid in ids)
        require(payload==repair['canonical_undo_payload_bytes'] and payload<=BUDGET,
                'complete canonical repair payload exceeds retention budget')
        require(all(actual[bid][1].startswith(b'UND1') and not ref[bid][1].startswith(b'UND1')
                    for bid in ids),'expected undo materialization state differs')
        by_repair.append({'baseline_sequence':repair['sequence'],'blocks':len(ids),
                          'canonical_undo_payload_bytes':payload,'budget_bytes':BUDGET,
                          'within_budget':True,'ids':[bid.hex() for bid in ids]})
        new_ids.update(ids)
    require(len(baseline_ids)==611 and len(new_ids)==463,'baseline/new retained inventory differs')
    expected_ids=baseline_ids|new_ids
    expected_rows=[(arrival,undo) for arrival,bid,undo in reference_rows if bid in expected_ids]
    require(len(expected_rows)==1074 and all(not undo.startswith(b'UND1') for _,undo in expected_rows),
            'corrected expected retained rows differ')
    require(databases==[identity(reference_path),identity(receiver_path)],'source DB changed')
    artifact={
        'purpose':'Exact additional canonical undo storage expected from the reviewed repair-retention change.',
        'method':'The unchanged compare_live helper must still compare every retained undo BLOB byte against the complete live reference. The focused driver also requires this exact ordered arrival/undo digest and count.',
        'changed_live_proof_keys':['retained_undo'],
        'original_retained_undo':baseline_proof,
        'expected_retained_undo':{'rows':len(expected_rows),'sha256':row_digest(expected_rows)},
        'expected_added_records':463,
        'expected_added_canonical_payload_bytes':sum(len(ref[bid][1]) for bid in new_ids),
        'replaced_omission_marker_payload_bytes':sum(len(actual[bid][1]) for bid in new_ids),
        'per_repair_new_undo_budget_bytes':BUDGET,
        'expected_added_ids_in_arrival_order':[bid.hex() for arrival,bid,undo in reference_rows if bid in new_ids],
        'expected_retained_arrivals':[arrival for arrival,_ in expected_rows],
        'per_repair':by_repair,
        'baseline_result':identity(result_path),
        'baseline_supervision':identity(BASELINE/'supervision-result.json'),
        'baseline_failed':True,
        'baseline_provenance':identities,
        'stopped_databases':databases,
        'preparation_script':identity(Path(__file__)),
        'scope':[
            'Same immutable signed history, body retrieval shape and state checks as the failed focused baseline.',
            'All seven other original live proof dictionaries must remain exact.',
            'This is a pre-run storage expectation, not a measured corrected result.',
            'Each repair set is derived from the prior recorded target/hint/count and canonical graph, with all final branch-omission identities reconciled; per-block replay IDs were not directly recorded.',
            'If the corrected run retains a different undo subset, it fails this frozen expectation; do not revise it from a successful state result.',
            'Payload bytes do not predict SQLite page growth, memory use or timing.',
        ],
    }
    target=OUT/'storage-expectations.json'
    require(not target.exists(),'storage expectation artifact already exists')
    for name in ('input-manifest.json','prepare_profile_inputs.py'):
        destination=OUT/name
        require(not destination.exists(),f'copied baseline input already exists: {destination}')
        shutil.copyfile(BASELINE/name,destination)
        require(identity(destination)['sha256']==PINNED[name],'copied baseline bytes changed')
    target.write_text(json.dumps(artifact,indent=2)+'\n')
    print(json.dumps({'storage_expectations':identity(target),
                      'original':artifact['original_retained_undo'],
                      'expected':artifact['expected_retained_undo'],
                      'added_records':artifact['expected_added_records'],
                      'added_payload_bytes':artifact['expected_added_canonical_payload_bytes'],
                      'copied_input_manifest':identity(OUT/'input-manifest.json')},indent=2))

if __name__=='__main__':
    main()

