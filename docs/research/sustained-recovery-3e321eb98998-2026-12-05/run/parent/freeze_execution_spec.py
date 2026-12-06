#!/usr/bin/env python3
"""Freeze a reviewed sustained package binding; never invoke a package or network tool."""
import argparse
from datetime import datetime, timezone
import hashlib
import importlib.util
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import stat
import tarfile
import tempfile
import xml.etree.ElementTree as ET

OUT=Path(__file__).resolve().parent
ROOT=OUT.parent.parent
CANDIDATE=ROOT/'candidate-3e321eb98998'
SOURCE='3e321eb98998db10019da058881cd97ea0348ef8'
TREE='81e6b08b5eceb6ff1939cbd2c691c710f8669598'
EPOCH=1796533493
TESTED='c7028f4114b79f53c7c928833fd28e002ffa65d8'
TOP='cupidcoin-testnet-v1-linux-x86_64-'+SOURCE[:12]
WORKFLOW='cupidthecat/cupidcoin/.github/workflows/testnet-packages.yml'
CONTROLS={
    'PLAN.md':'83b60293e7423a5706084fb8ebc162719d7e7b94345246d3fc84072e56bef5de',
    'qualify_extended_recovery.py':'5d4c348220886cae2d22238ac1f0be920c8096d9db69b3ab06b2a6d6ed9adb41',
    'supervise_extended_recovery.py':'59789f4bf3df04c5c7cfa0afa88bd00629f57f15beb6686c696a2fe228726de1',
    'qualification_inputs.py':'283a42b951e1777a4758b647f1832ca3f341147e666608039ea4eaadc7aed692',
    'BASELINE-CONTROLS.json':'303aac7c1125631ccd182dc064841b6e2c6b7f33ee2a18e6c2cb0d05eb76ec9c',
}
RUNS={
    'core':('47611299687','Core validation','push',('GCC','Clang sanitizers','GCC ARM64')),
    'windows':('47611299667','Windows wallet storage','push',('Wallet storage on Windows x64',)),
    'macos':('47611299727','macOS wallet storage','push',('Wallet storage on macOS arm64','Wallet storage on macOS x86_64')),
    'node':('47611337325','Linux testnet packages','workflow_dispatch',
            ('Package Linux x86_64','Package Linux aarch64','Attest the default-branch packages')),
    'wallet':('47611340253','Ubuntu testnet wallet packages','workflow_dispatch',
              ('Build Ubuntu wallet amd64','Build Ubuntu wallet arm64','Install Ubuntu wallet amd64',
               'Install Ubuntu wallet arm64','Attest the default-branch wallet packages')),
}
PRIOR={
    'regression_build':('winning-reorg-regression-build/build-record.json','69ddbf4d330a71de38b0318ba6493601250959b1286a7d6859c1452d77b8cb1d'),
    'regression_junit':('winning-reorg-regression-build/ctest-junit.xml','da88eef6a2d8be4dddaea952252962d3394890f6b6cb4678a646db16eb85b0c9'),
    'regression_reconciliation':('winning-reorg-regression-build/independent-reconciliation.json','e705db063a8616a63292a2f67b6d839deb593b95638eb0bb9e36abc8843d815d'),
    'regression_cleanup_resolution':('winning-reorg-regression-build/post-run-cleanup-resolution.json','a3479980a65870f978b03610f1046e1166b6a1ddecff51917cc1ec8d54419f3d'),
    'committed_source_binding':('winning-reorg-regression-build/committed-source-binding.json','eed43a1958f36b34f8e7efaf13545027d73017d7d28bb6fd4224e6def9fcad0b'),
    'focused_spec':('extended-recovery-worker/corrected-profile/execution-spec.json','96f05e1d422fc6e1aba78664b6cb230427d140c6f7b0d3e37cba027ad7b33674'),
    'focused_build':('retained-undo-profile-build/build-record.json','7b104513b7bda2e0b647c8f871b7da0fcd7690caf58acadef637ca2a34260db8'),
    'focused_result':('extended-recovery-worker/corrected-profile/cupid-corrected-recovery-profile-i0wzypr_/result.json','4e885b50f06c6c4ad9a280e8bd0e863d5d75892fba01188ec8525aca74e1e5c3'),
    'focused_supervision':('extended-recovery-worker/corrected-profile/supervision-result.json','b643c14a79a9ad8f3362f85d86488061325cf9ba36642afeea107d6761d9a439'),
    'focused_summary':('extended-recovery-worker/corrected-profile/evidence-summary.json','9e79c08a8c9012c90175fdabdbb3aaf4b22cfc291669022a9128785260982127'),
    'focused_catalog':('extended-recovery-worker/corrected-profile/evidence-digests.json','78de86d57a5f0d06e95fc21205365e16a4fe229fc60cec6b5c412ceac3c17a3f'),
    'failed_baseline_summary':('extended-recovery-worker/focused-profile/evidence-summary.json','a6f996b5870d526a7e6383c4a381dccfd1e78b9a1411ce1a93e4c2c0ed8da3bd'),
}
EXTRACTION_SHA='2709f5dacd507b20479ca6f58b72b80be4b483ebff71806f62a9e9c5fb2935d0'
CHECK_CAPTURE_SHA='5391bfa400a731665cd0cf7a6c8e7b82c1142395a6f06b3e07330e8aeb4b879f'

def require(value,message):
    if not value:
        raise RuntimeError(message)

def digest(path):
    h=hashlib.sha256()
    with path.open('rb') as stream:
        for part in iter(lambda:stream.read(1024*1024),b''):
            h.update(part)
    return h.hexdigest()

def identity(path,expected=None):
    require(path.is_absolute() and stat.S_ISREG(path.lstat().st_mode),'expected ordinary absolute file: '+str(path))
    item={'path':str(path),'bytes':path.stat().st_size,'sha256':digest(path)}
    require(item['bytes']>0,'empty required artifact: '+str(path))
    require(expected is None or item['sha256']==expected,'artifact identity differs: '+str(path))
    return item

def read(path):
    return json.loads(path.read_bytes())

def source_fields(record):
    require((record.get('source_revision'),record.get('source_tree'),
             record.get('source_date_epoch'),record.get('source_ref'))
            ==(SOURCE,TREE,EPOCH,'refs/heads/main'),'exact source/tree/epoch/ref differs')

def policy(record):
    require(record.get('source_revision')==SOURCE and record.get('source_ref')=='refs/heads/main'
            and record.get('deny_self_hosted_runners') is True,'attestation verification policy differs')

def hosted_checks():
    path=CANDIDATE/'exact-source-checks.json'
    receipt=read(path)
    source_fields(receipt)
    require(receipt.get('applicable_jobs_passed')==14 and set(receipt.get('runs',{}))==set(RUNS),
            'complete fourteen-job workflow inventory is required')
    records={}
    for kind,(run_id,name,event,jobs) in RUNS.items():
        row=receipt['runs'][kind]
        relative='hosted-checks/'+kind+'.json'
        require((row['run_id'],row['workflow_name'],row['event'],row['expected_jobs'],row['record']['relative'])
                ==(run_id,name,event,len(jobs),relative),'workflow receipt entry differs: '+kind)
        item=identity(CANDIDATE/relative,row['record']['sha256'])
        require(item['bytes']==row['record']['bytes'],'hosted record byte length differs')
        raw=read(Path(item['path']))
        expected_url='https://github.com/cupidthecat/cupidcoin/actions/runs/'+run_id
        require((str(raw['databaseId']),raw['headSha'],raw['headBranch'],raw['workflowName'],
                 raw['event'],raw['status'],raw['conclusion'],raw['url'],row['url'])
                ==(run_id,SOURCE,'main',name,event,'completed','success',expected_url,expected_url),
                'raw hosted workflow is not exact-source completed success: '+kind)
        require(len(raw['jobs'])==len(jobs) and {j['name'] for j in raw['jobs']}==set(jobs)
                and all(j['status']=='completed' and j['conclusion']=='success' for j in raw['jobs']),
                'an expected hosted job is absent or unsuccessful: '+kind)
        records[kind]={'record':item,'run_id':run_id,'workflow_name':name,'event':event,'jobs':list(jobs),'url':expected_url}
    return {'receipt':identity(path),'records':records,
            'capture_control':identity(ROOT/'capture_checks_3e321eb98998.py',CHECK_CAPTURE_SHA),
            'scope':'Unsigned retained GitHub workflow records, checked separately from signed package attestations.'}

def prior_provenance():
    items={key:identity(ROOT/relative,expected) for key,(relative,expected) in PRIOR.items()}
    values={key:read(Path(item['path'])) for key,item in items.items() if key!='regression_junit'}
    binding=values['committed_source_binding']
    require(binding['source_revision']==TESTED and binding['source_tree']==TREE
            and binding['complete_committed_diff_matches_frozen_tested_patch'] is True
            and binding['full_patch_sha256']=='8761864566308b1916484972b38f895edeb7713c54a3646a71ba183548a06051',
            'tested production commit equivalence differs')
    cases=list(ET.parse(items['regression_junit']['path']).getroot().iter('testcase'))
    require(len(cases)==99 and len({c.attrib['name'] for c in cases})==99
            and all(c.find('failure') is None and c.find('error') is None and c.find('skipped') is None for c in cases),
            'ordinary regression no longer proves all 99 selected cases passed')
    require(values['regression_reconciliation']['passed']
            and values['regression_reconciliation']['selected_tests']==99
            and values['regression_cleanup_resolution']['cleanup_scope_closed'],
            'ordinary regression or cleanup remains unresolved')
    result=values['focused_result']; outer=values['focused_supervision']; summary=values['focused_summary']
    require(result['completed'] and result['passed'] and not result['failures']
            and outer['passed'] and outer['returncode']==0 and not outer['timed_out']
            and not outer['leftover_process_group'],'prior corrected focused evidence is not a clean pass')
    require(result['execution_spec_sha256']==items['focused_spec']['sha256']
            and summary['evidence_catalog_sha256']==items['focused_catalog']['sha256']
            and summary['result_identity']['sha256']==items['focused_result']['sha256']
            and summary['supervisor_identity']['sha256']==items['focused_supervision']['sha256']
            and summary['raw_evidence_reconciled'],'focused provenance linkage differs')
    require(values['focused_spec']['production_commit_equivalence']['contents']==binding
            and values['focused_spec']['build_record']['sha256']==items['focused_build']['sha256'],
            'focused source/build binding differs')
    require(not values['failed_baseline_summary']['inner_passed'],'failed baseline outcome changed')
    return {'artifacts':items,'tested_commit':TESTED,'identical_candidate_tree':TREE,
            'scope':'Pins previously independently reconciled regression/focused evidence; it does not rerun tests or supply external security review.'}

def package_binding():
    archive=CANDIDATE/'node/linux-x86_64'/(TOP+'.tar.gz')
    verified_path=CANDIDATE/'verified-packages.json'
    receipt_path=CANDIDATE/'retained-bundle-verification.json'
    identity_path=CANDIDATE/'release-package-identity.json'
    local_path=CANDIDATE/'local-x86-package-qualification.json'
    verified=read(verified_path); receipt=read(receipt_path); package=read(identity_path); local=read(local_path)
    policy(verified); policy(receipt)
    require(receipt.get('attestation_source')=='retained local bundles supplied with --bundle',
            'saved-bundle verification receipt is required')
    expected_names={
        'cupidcoin-testnet-v1-linux-x86_64-'+SOURCE[:12]+'.tar.gz':WORKFLOW,
        'cupidcoin-testnet-v1-linux-aarch64-'+SOURCE[:12]+'.tar.gz':WORKFLOW,
        **{'cupidcoin-testnet-wallet_0.1.0~testnet.'+str(EPOCH)+'+git'+SOURCE[:12]+'_'+arch+'.deb':
           'cupidthecat/cupidcoin/.github/workflows/testnet-wallet-packages.yml' for arch in ('amd64','arm64')},
    }
    require(len(verified['subjects'])==len(receipt['subjects'])==4
            and {s['file'] for s in verified['subjects']}==set(expected_names)
            and {s['file'] for s in receipt['subjects']}==set(expected_names),'four verified candidate subjects are required')
    old={s['file']:s for s in verified['subjects']}
    bundles={}
    for row in receipt['subjects']:
        name=row['file']
        require(row['signer_workflow']==expected_names[name]
                and all(row[k]==old[name][k] for k in ('file','sha256','signer_workflow')),
                'online/saved verification policy differs')
        require(re.fullmatch('[0-9a-f]{64}',row['sha256'])
                and row['bundle']=='sha256-'+row['sha256']+'.jsonl','unexpected bundle basename')
        bundles[name]=identity(CANDIDATE/'attestations'/row['bundle'],row['bundle_sha256'])
    subject=next(s for s in receipt['subjects'] if s['file']==archive.name)
    archive_id=identity(archive,subject['sha256'])
    receipt_id=identity(receipt_path)
    local_id=identity(local_path)
    require(package['archive']==str(archive) and package['archive_sha256']==archive_id['sha256']
            and package['attestation_verification']==str(receipt_path)
            and package['attestation_verification_sha256']==receipt_id['sha256']
            and package['local_package_qualification_sha256']==local_id['sha256']
            and package['extraction_control_sha256']==EXTRACTION_SHA,'extraction provenance differs')
    extraction=identity(ROOT/'extract_candidate_3e321eb98998.py',EXTRACTION_SHA)
    require((local['source_revision'],local['target'],local['package_layout'])==(SOURCE,'linux-x86_64',2),
            'local package exercise identity differs')
    checks=('verified_without_commitment','verified_with_commitment','rejected_wrong_commitment',
            'restored_and_node_verified','disk_verified_without_commitment','disk_verified_with_commitment',
            'disk_rejected_wrong_commitment','disk_scratch_clean','disk_location_matches',
            'rejected_wrong_body_checksum','recovered_source_body')
    require(local['history_archive']['profile']=='regtest' and local['history_archive']['block_records']==3
            and all(local['history_archive'].get(k) is True for k in checks),'local package exercise has an unmet gate')
    binary_dir=Path(package['binary_directory'])
    require(binary_dir.is_absolute() and stat.S_ISDIR(binary_dir.lstat().st_mode)
            and set(p.name for p in binary_dir.iterdir())=={'cupidcoin','cupidcoin-history'},
            'extracted binary directory differs')
    member_identities={}
    with tarfile.open(archive,'r:gz') as tar:
        members=tar.getmembers()
        require(len(members)<=64 and len({m.name for m in members})==len(members),'unexpected/duplicate archive members')
        def payload(name,limit):
            member=tar.getmember(TOP+'/'+name)
            require(member.isfile() and 0<member.size<=limit,'expected bounded regular archive member: '+name)
            data=tar.extractfile(member).read(member.size+1)
            require(len(data)==member.size,'archive member byte length differs')
            member_identities[name]={'bytes':len(data),'sha256':hashlib.sha256(data).hexdigest()}
            return data
        info_raw=payload('BUILD-INFO.json',128*1024)
        build=json.loads(info_raw)
        require(build==package['build_info'] and member_identities['BUILD-INFO.json']['sha256']==package['build_info_sha256'],
                'actual package BUILD-INFO differs')
        require((build['source_revision'],build['source_date_epoch'],build['target'],build['profile'],build['package_layout'])
                ==(SOURCE,EPOCH,'linux-x86_64','testnet-v1',2),'BUILD-INFO source/configuration differs')
        require(build['toolchain'].get('cxx') and build['linked_static_libraries'].get('libcrypto.a')
                and build['linked_static_libraries'].get('libsqlite3.a'),'toolchain/dependency identities absent')
        for name in ('cupidcoin','cupidcoin-history'):
            data=payload('bin/'+name,64*1024*1024)
            item=identity(binary_dir/name)
            require(os.access(binary_dir/name,os.X_OK)
                    and {k:item[k] for k in ('sha256','bytes')}==member_identities['bin/'+name]==package['binaries'][name]
                    and item['sha256']==build['sha256']['bin/'+name]==local['binary_sha256']['bin/'+name],
                    'extracted/package/local executable identities differ: '+name)
    require(digest(archive)==archive_id['sha256'],'archive changed during binding')
    artifacts={'package_archive':archive_id,'package_identity':identity(identity_path),
               'attestation_bundle':bundles[archive.name],'attestation_verification':receipt_id}
    provenance={'verified_packages':identity(verified_path),'local_package_qualification':local_id,
                'extraction_control':extraction,'member_identities':member_identities,'saved_bundles':bundles,
                'attestation_scope':'Binds the retained result of completed gh signature verification and its actual saved bundles. This freezer performs hash/policy consistency checks, not cryptographic verification; unsigned local receipts are not signatures.'}
    return artifacts,package,provenance

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--freeze',action='store_true',help='Write only after root authorizes the completed inputs')
    parser.add_argument('--expected-freezer-sha256',required=True)
    parser.add_argument('--scratch-parent',type=Path,default=Path('/home/LOCAL_USER'))
    args=parser.parse_args()
    require(args.freeze,'Preparation only: --freeze requires separate root authorization')
    control=identity(Path(__file__).resolve(),args.expected_freezer_sha256)
    destination=OUT/'execution-spec.json'
    require(not destination.exists() and not (OUT/'freeze-receipt.json').exists(),'frozen output already exists')
    require(args.scratch_parent.is_absolute() and stat.S_ISDIR(args.scratch_parent.lstat().st_mode)
            and os.access(args.scratch_parent,os.W_OK|os.X_OK),'ordinary writable Linux scratch parent required')
    for name,expected in CONTROLS.items():
        identity(OUT/name,expected)
    example=read(OUT/'execution-spec.example.json')
    require(example['controls']==CONTROLS,'accepted control example differs')
    candidate_path=CANDIDATE/'candidate-source.json'
    candidate=read(candidate_path)
    source_fields(candidate)
    require(candidate['tested_commit']==TESTED and candidate['complete_tree_matches_tested_commit'] is True,
            'main candidate no longer equals the tested complete tree')
    workflow=hosted_checks()
    prior=prior_provenance()
    artifacts,package,package_provenance=package_binding()
    spec={
        'schema_version':1,'state':'frozen-for-reviewed-execution',
        'configuration':'corrected-attested-release-funded-a-to-b',
        'purpose':'Frozen inputs for independent review and separate root launch authorization; freezing does not start the trial.',
        'candidate':{'source_revision':SOURCE,'source_tree':TREE,'source_date_epoch':EPOCH,
                     'source_ref':'refs/heads/main','target':'linux-x86_64','profile':'testnet-v1',
                     'build_configuration':'Release'},
        'binary_directory':package['binary_directory'],'scratch_parent':str(args.scratch_parent),
        'binaries':package['binaries'],'artifacts':artifacts,'controls':CONTROLS,
        'provenance':{'candidate_source':identity(candidate_path),'hosted_checks':workflow,
                      'package':package_provenance,'prior_accepted_evidence':prior,
                      'freezer_control':control,
                      'measurement_scope':'Fresh signed regtest history with the accepted unchanged sustained workload. Prior focused timing is not a shipping result and neither supplies external security review.'},
    }
    encoded=(json.dumps(spec,indent=2)+'\n').encode()
    # Validate the proposed bytes with the unchanged loader before publishing the
    # actual execution spec. This staging directory contains controls only.
    module_spec=importlib.util.spec_from_file_location('frozen_qualification_inputs',OUT/'qualification_inputs.py')
    module=importlib.util.module_from_spec(module_spec)
    module_spec.loader.exec_module(module)
    with tempfile.TemporaryDirectory(prefix='cupid-spec-check-',dir=args.scratch_parent) as temporary:
        directory=Path(temporary)
        for name in CONTROLS:
            shutil.copyfile(OUT/name,directory/name)
        (directory/'execution-spec.json').write_bytes(encoded)
        loaded=module.load_inputs(directory)
        require(loaded['spec_sha256']==hashlib.sha256(encoded).hexdigest(),'accepted loader saw different spec bytes')
    with destination.open('xb') as stream:
        stream.write(encoded)
    receipt={'created_utc':datetime.now(timezone.utc).isoformat(),'source_revision':SOURCE,
             'execution_spec':identity(destination),'freezer_control':control,
             'accepted_loader_validation_passed':True,'package_or_node_executed':False,
             'network_tool_invoked':False,'trial_authorized_by_this_receipt':False}
    with (OUT/'freeze-receipt.json').open('x') as stream:
        stream.write(json.dumps(receipt,indent=2)+'\n')
    print(json.dumps(receipt,indent=2))

if __name__=='__main__':
    main()

