#!/usr/bin/env python3
"""Freeze the completed corrected diagnostic for launch review; never run the node."""
import argparse
import hashlib
import json
from pathlib import Path

OUT=Path(__file__).resolve().parent
BUILD_EVIDENCE=OUT.parents[1]/'retained-undo-profile-build'
BASELINE=OUT.parent/'focused-profile'
BASE='f1a4983f96113b57d0b82e8432c7c398ff03e9cf'
INPUT_SHA='fd3d303c98fa35b69201bf544d9b0ab54be38740aae840ec89f05d0b34b914b1'
STORAGE_SHA='e439b3aabdf8fe90319b942402b263243e5a3b639db9614ca140fed1728b6423'
BASELINE_SPEC_SHA='c4f168374bc328533fced2125f2a5fd19bd5406ee3023babf2f03c7e69cb8f03'
CONTROLS={
    'profile_winning_recovery.py':'dca8842b83d81788e8e93779bee1981f6a0e366fb92100b8bafd8153f04121d3',
    'supervise_focused_profile.py':'60510de9f92162bf059cdcf4ac7983fbe308353d56a170aba414da57cafdaa22',
    'PLAN.md':'3a4f6540f916e176782997bffb95a6cdf04c71b15494b6aef58dd51d687db7f9',
    'prepare_profile_inputs.py':'084d3df4e0f9473aa46fbec8c0fc892ffa7dc6f814bfc3ec4fe637899ac2247a',
    'prepare_corrected_profile_inputs.py':'7cfba0c81ba567107034d986f69356dbdd7163f17ed257db10ab801ed693473b',
}
def identity(path):
    path=Path(path)
    if not path.is_file() or path.is_symlink():
        raise AssertionError(f'not a regular input: {path}')
    digest=hashlib.sha256()
    with path.open('rb') as stream:
        for chunk in iter(lambda:stream.read(1024*1024),b''):
            digest.update(chunk)
    return {'path':str(path),'bytes':path.stat().st_size,'sha256':digest.hexdigest()}
def check(record):
    actual=identity(record['path'])
    if actual!=record:
        raise AssertionError(f'changed input identity: {record["path"]}')
    return actual
def pinned(path,digest):
    record=identity(path)
    if record['sha256']!=digest:
        raise AssertionError(f'changed frozen input: {path}')
    return record
def require(condition,message):
    if not condition:
        raise AssertionError(message)

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('--build-record-sha256',required=True)
    args=parser.parse_args()
    build_path=BUILD_EVIDENCE/'build-record.json'
    build_identity=pinned(build_path,args.build_record_sha256)
    build=json.loads(build_path.read_text())
    require(build['completed'] and build['source_revision']==BASE
            and build['build_configuration']=='Release'
            and build['regression_tests']==99
            and build['regression_process_groups_absent']
            and build['full_candidate_manifest_matched_except_reviewed_instrumentation']
            and build['baseline_configuration_and_compile_commands_equal']
            and build['profile_compile_commands']==51
            and build['source_unchanged_after_build'],
            'corrected diagnostic build did not satisfy frozen provenance checks')
    require(all(row.get('returncode')==0 and not row.get('leftover_process_group')
                for row in build['commands']),'build command failed or left descendants')
    require(build['production_patch']['sha256']=='8761864566308b1916484972b38f895edeb7713c54a3646a71ba183548a06051'
            and build['runtime_only_patch']['sha256']=='3d73892fba6834a9ed5008cb22b9fe59d4f4d84d146f2f1344cf82d5a0b949b3'
            and build['instrumentation_patch']['sha256']=='2d6dcb762b2475d488f50cfe09b506116ee0a123928ad54832d8d6d0c6b38b08',
            'production/instrumentation composition differs')
    verified=[]
    for key in ('core','binary_evidence_copy','production_patch','runtime_only_patch',
                'instrumentation_patch','base_archive','source_manifest','source_archive',
                'regression_record','regression_junit','baseline_build_record','candidate_manifest',
                'regression_cleanup_resolution','regression_original_cleanup_check',
                'regression_independent_reconciliation'):
        verified.append(check(build[key]))
    for record in build['dependencies']+list(build['tool_binaries'].values())+build['build_controls']+build['reviewed_changed_files']:
        verified.append(check(record))
    for command in build['commands']:
        verified.append(check(command['log']))
    metadata=[check(record) for record in build['build_metadata']]
    regression_dir=BUILD_EVIDENCE.parent/'winning-reorg-regression-build'
    committed_binding=pinned(regression_dir/'committed-source-binding.json',
        'eed43a1958f36b34f8e7efaf13545027d73017d7d28bb6fd4224e6def9fcad0b')
    committed=json.loads((regression_dir/'committed-source-binding.json').read_text())
    require(committed['source_revision']=='c7028f4114b79f53c7c928833fd28e002ffa65d8'
            and committed['parent']==BASE
            and committed['complete_committed_diff_matches_frozen_tested_patch']
            and committed['full_patch_sha256']==build['production_patch']['sha256']
            and committed['regression_record_sha256']==build['regression_record']['sha256'],
            'separate committed-source binding differs from measured source')
    committed_patch=pinned(regression_dir/'committed-source.patch',committed['full_patch_sha256'])
    controls={name:pinned(OUT/name,digest) for name,digest in CONTROLS.items()}
    manifest=pinned(OUT/'input-manifest.json',INPUT_SHA)
    storage=pinned(OUT/'storage-expectations.json',STORAGE_SHA)
    storage_contents=json.loads((OUT/'storage-expectations.json').read_text())
    require(storage_contents['baseline_failed'] and storage_contents['expected_added_records']==463
            and storage_contents['expected_retained_undo']=={
                'rows':1074,'sha256':'3ffb185b1172937a695c237800f7f10ee7653c140a2bb37bd318920e52cc32fb'},
            'reviewed corrected storage expectation differs')
    baseline_spec=pinned(BASELINE/'execution-spec.json',BASELINE_SPEC_SHA)
    helper=pinned(OUT.parent/'release-comparison'/'qualify_extended_recovery.py',
                  'e8929338745afbaf1963b0f85a3e9ddfd5a3370b06886ec5c23a31896dd4f667')
    history=pinned('/home/LOCAL_USER/cupid-attested-release-binaries-xuf64x5b/cupidcoin-history',
                   'c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69')
    require(history['bytes']==9152112,'attested history helper size differs')
    spec={
        'purpose':'One corrected-source focused diagnostic, prepared for final launch review; this specification does not authorize execution.',
        'source_revision':BASE,'build_configuration':'Release',
        'core':build['core'],'history':history,
        'production_patch':build['production_patch'],'runtime_only_patch':build['runtime_only_patch'],
        'instrumentation_patch':build['instrumentation_patch'],
        'source_composition':'Exact base plus complete eight-file tested working-tree patch plus rebound instrumentation; runtime-only patch is retained as a separately labeled subset.',
        'production_commit_equivalence':{'record':committed_binding,'contents':committed,
                                         'committed_full_diff':committed_patch,
                                         'scope':'Separate equivalence evidence; the captured diagnostic source and build were not rebased or altered.'},
        'baseline_execution_spec':baseline_spec,
        'storage_expectations':storage,
        'declared_storage_change':{
            'original_retained_undo':storage_contents['original_retained_undo'],
            'expected_retained_undo':storage_contents['expected_retained_undo'],
            'added_records':463,'added_canonical_payload_bytes':96879,
            'all_other_seven_live_proofs':'Exact original dictionaries; compare_live remains unchanged.',
            'derivation':'Frozen baseline canonical graph, pruning policy and recorded repair target/hint/counts, with every final omission ID reconciled; per-block replay IDs were not directly recorded.',
            'mismatch_policy':'A different retained subset is a diagnostic failure, not permission to replace the expected digest.'
        },
        'input_manifest_sha256':INPUT_SHA,'input_manifest':manifest,
        'controls':controls,'frozen_helper':helper,
        'build_record':build_identity,'build_record_contents':build,
        'build_metadata':metadata,'verified_build_inputs':verified,
        'freeze_control':identity(Path(__file__)),
        'profile_selector':{'environment':'CUPID_REORG_PROFILE_HEIGHT','value':'3001','scope':'receiver spawn only'},
        'comparison_limits':'GCC 13 tool binaries, dependencies, selected flags, SOURCE_DATE_EPOCH and normalized diagnostic compile commands match the failed focused baseline. Source includes the frozen production change. Instrumentation, host scheduling, caches and unresolved clock differences still limit timing inference; this is not an attested shipping binary or completed sustained qualification.',
        'expected_outcomes':'Require every original input/body/accepted/selected/recorder/resource/time check, the separately frozen storage expectation, and both inner/supervisor outcomes. Preserve all failures. No automatic retry or execution authorization.',
    }
    output=OUT/'execution-spec.json'
    with output.open('x') as stream:
        stream.write(json.dumps(spec,indent=2)+'\n')
    print(json.dumps({'execution_spec':identity(output),'core':spec['core'],
                      'build_record':build_identity,
                      'verified_build_input_count':len(verified),'controls':controls},indent=2))

if __name__=='__main__':
    main()

