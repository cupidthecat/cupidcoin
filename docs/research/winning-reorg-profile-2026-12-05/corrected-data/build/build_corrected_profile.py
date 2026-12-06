#!/usr/bin/env python3
"""Capture and build the corrected diagnostic only after closed regression success."""
from datetime import datetime, timezone
import argparse
import gzip
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import subprocess
import tarfile
import tempfile
import time
import traceback
import xml.etree.ElementTree as ET

OUT=Path(__file__).resolve().parent
PREP=OUT.parent/'extended-recovery-worker'/'corrected-profile'/'source-preparation'
REG=OUT.parent/'winning-reorg-regression-build'
BASELINE=OUT.parent/'winning-reorg-profile-build'
WORKTREE=Path('/mnt/c/Users/LOCAL_USER/cupidcoin/build/profile-retained-undo')
BASE='f1a4983f96113b57d0b82e8432c7c398ff03e9cf'
PINS={
    'baseline_record':'6fe5ae0be3cbf3ecfaaf78a7c22532ee780ed9144301847430beec3d64952441',
    'candidate_manifest':'4f5cce57cd3c35143c3a57000280c6a2fe86c331f4eae94e0474de31ab9995b6',
    'base_archive':'c667639f4bbcdf4029836218ae73b9d99a38c056d5004ead8311cfd233bccaec',
    'production_full':'8761864566308b1916484972b38f895edeb7713c54a3646a71ba183548a06051',
    'production_runtime':'3d73892fba6834a9ed5008cb22b9fe59d4f4d84d146f2f1344cf82d5a0b949b3',
    'instrumentation':'2d6dcb762b2475d488f50cfe09b506116ee0a123928ad54832d8d6d0c6b38b08',
    'cleanup_resolution':'a3479980a65870f978b03610f1046e1166b6a1ddecff51917cc1ec8d54419f3d',
    'independent_regression':'e705db063a8616a63292a2f67b6d839deb593b95638eb0bb9e36abc8843d815d',
}
EXPECTED={
    'CMakeLists.txt':'c2ee6f6b2dae329a634fdefd0843e673ede3f5ea6453f9c66dbbb712637b4db4',
    'src/node.cpp':'3789a6d51efddbf82b22ecd9df1b0dc813dd73f005a0ec69d0dc507a82f7d94c',
    'src/chain.cpp':'a352e79726c8d01c366709f712e7cd7bde3dd282db23b634e83e46b9290f07e2',
    'src/chainstate.cpp':'5d46d62c8c607756967a48a508fbd100b64306b763510038c87192122ea8040e',
    'src/persistent_undo.cpp':'4afcdf46d39dd6b10c2d2e51e0e817f202b9e42efc847268401f7eede9cc32dd',
    'src/main.cpp':'3c5db43fd3f4eec1be6221e4fc578d1642ea2f9c1c50b158c0dd41f620bbde25',
    'benchmarks/reorg_timing.hpp':'f8f96644d9eb46a5cae10ccf888bff785ddab15ca5bd5f7a1fc8ee35772f67f0',
    'benchmarks/reorg_timing.cpp':'90514e336362759fb600069b6a31d1d9f32873bf980e6c0fd6c64a2676e83e12',
}
START=time.monotonic()
ENV=None
WRITE_RECORD=False
RECORD={'source_revision':BASE,'build_configuration':'Release',
        'purpose':'Corrected-source diagnostic; no node execution and no release qualification claim',
        'started_utc':datetime.now(timezone.utc).isoformat(),'commands':[],'completed':False}

def require(condition,message):
    if not condition:
        raise AssertionError(message)

def identity(path):
    path=Path(path)
    require(path.is_file() and not path.is_symlink(),f'not a regular input: {path}')
    digest=hashlib.sha256()
    with path.open('rb') as stream:
        for block in iter(lambda:stream.read(1024*1024),b''):
            digest.update(block)
    return {'path':str(path),'bytes':path.stat().st_size,'sha256':digest.hexdigest()}

def pinned(path,expected):
    item=identity(path)
    require(item['sha256']==expected,f'frozen input changed: {path}')
    return item

def save_record():
    if WRITE_RECORD:
        (OUT/'build-record.json').write_text(json.dumps(RECORD,indent=2)+'\n')

def group_exists(pid):
    try:
        os.killpg(pid,0)
        return True
    except ProcessLookupError:
        return False

def run(label,argv,cwd=None,timeout=1800):
    began=time.monotonic()
    row={'label':label,'argv':list(map(str,argv)),'cwd':str(cwd) if cwd else None,
         'started_utc':datetime.now(timezone.utc).isoformat(),'timeout_seconds':timeout}
    RECORD['commands'].append(row)
    save_record()
    print(json.dumps({'phase':label,'argv':row['argv']}),flush=True)
    process=None
    try:
        with (OUT/f'{label}.log').open('x') as output:
            process=subprocess.Popen(row['argv'],cwd=cwd,env=ENV,stdout=output,
                                     stderr=subprocess.STDOUT,start_new_session=True)
            row['pid']=process.pid
            row['returncode']=process.wait(timeout=timeout)
    except BaseException:
        if process is not None and process.poll() is None:
            os.killpg(process.pid,signal.SIGTERM)
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid,signal.SIGKILL)
                process.wait(timeout=5)
            row['interrupted_returncode']=process.returncode
        raise
    finally:
        if process is not None:
            row['leftover_process_group']=group_exists(process.pid)
            if row['leftover_process_group']:
                os.killpg(process.pid,signal.SIGTERM)
                time.sleep(0.2)
                if group_exists(process.pid):
                    os.killpg(process.pid,signal.SIGKILL)
        row['elapsed_seconds']=time.monotonic()-began
        row['finished_utc']=datetime.now(timezone.utc).isoformat()
        if (OUT/f'{label}.log').is_file():
            row['log']=identity(OUT/f'{label}.log')
        save_record()
    require(row.get('returncode')==0 and not row.get('leftover_process_group'),
            f'{label} failed or left a process group; no automatic retry')

def main():
    global WRITE_RECORD,ENV
    parser=argparse.ArgumentParser()
    parser.add_argument('--regression-record-sha256',required=True)
    args=parser.parse_args()
    require(not (OUT/'build-record.json').exists(),'build attempt exists; do not overwrite')
    regression_identity=pinned(REG/'build-record.json',args.regression_record_sha256)
    regression=json.loads((REG/'build-record.json').read_text())
    require(regression.get('completed') and regression.get('passed')
            and regression.get('source_and_binaries_unchanged')
            and regression['source_revision']==BASE,
            'ordinary regression is not closed and successful')
    require(regression['test_selection']['selected_count']==99
            and regression['ctest']['tests']==99
            and regression['ctest']['returncode']==0
            and not regression['ctest']['failed_or_skipped'],
            'required 99-test regression gate did not pass')
    require(all(row.get('returncode')==0 and row.get('finished_utc')
                for row in regression['commands']),
            'a regression command is unfinished or failed')
    remaining=[row['pid'] for row in regression['commands']
               if row.get('pid') and group_exists(row['pid'])]
    require(not remaining,f'regression process groups still exist: {remaining}')
    cleanup_identity=pinned(REG/'post-run-cleanup-resolution.json',PINS['cleanup_resolution'])
    cleanup=json.loads((REG/'post-run-cleanup-resolution.json').read_text())
    require(cleanup['cleanup_scope_closed']
            and cleanup['build_record_sha256']==args.regression_record_sha256,
            'independent cleanup scope did not close for this regression')
    original_cleanup=pinned(REG/'post-run-process-check.json',cleanup['original_check_sha256'])
    independent_identity=pinned(REG/'independent-reconciliation.json',PINS['independent_regression'])
    independent=json.loads((REG/'independent-reconciliation.json').read_text())
    require(independent['passed'] and independent['selected_tests']==99
            and independent['cleanup_read_denials_resolved_outside_regression'],
            'independent regression reconciliation did not pass')
    junit=Path(regression['ctest']['junit']['path'])
    require(identity(junit)==regression['ctest']['junit'],'closed regression JUnit identity changed')
    cases=list(ET.parse(junit).getroot().iter('testcase'))
    require(len(cases)==99 and {case.attrib['name'] for case in cases}
            ==set(regression['test_selection']['selected'])
            and all(not any(child.tag in ('failure','error','skipped') for child in case)
                    for case in cases),'closed regression JUnit differs')
    baseline_identity=pinned(BASELINE/'build-record.json',PINS['baseline_record'])
    baseline=json.loads((BASELINE/'build-record.json').read_text())
    require(baseline['completed'],'original diagnostic build was not complete')
    candidate_identity=pinned(REG/'source-manifest.json',PINS['candidate_manifest'])
    candidate_rows=json.loads((REG/'source-manifest.json').read_text())
    candidate={row['relative']:row for row in candidate_rows}
    require(len(candidate)==len(candidate_rows),'candidate manifest duplicate paths')
    reviewed=pinned(PREP/'instrumentation.patch',PINS['instrumentation'])
    full=pinned(PREP/'production-full.patch',PINS['production_full'])
    runtime=pinned(PREP/'production.patch',PINS['production_runtime'])
    epoch=int(baseline['environment_overrides']['SOURCE_DATE_EPOCH'])
    ENV={**os.environ,'LC_ALL':'C','SOURCE_DATE_EPOCH':str(epoch)}
    ENV.pop('CUPID_REORG_PROFILE_HEIGHT',None)
    WRITE_RECORD=True
    RECORD.update({
        'regression_record':regression_identity,'regression_tests':99,
        'regression_junit':identity(junit),'regression_process_groups_absent':True,
        'regression_cleanup_resolution':cleanup_identity,
        'regression_original_cleanup_check':original_cleanup,
        'regression_independent_reconciliation':independent_identity,
        'baseline_build_record':baseline_identity,'candidate_manifest':candidate_identity,
        'source_base_epoch':regression['source_epoch'],
        'environment_overrides':{'LC_ALL':'C','SOURCE_DATE_EPOCH':str(epoch)},
        'epoch_note':'Build SOURCE_DATE_EPOCH matches the failed diagnostic environment; candidate base commit epoch is recorded separately.',
        'source_composition':'Base f1a4983 plus complete tested eight-file patch plus the separately reviewed diagnostic instrumentation.',
        'build_controls':[identity(Path(__file__))]+[identity(PREP/name) for name in (
            'prepare_instrumentation_rebind.py','incorporate_tested_files.py',
            'verify_instrumentation_composition.py','patch-rebinding.json',
            'tested-source-composition.json','instrumentation-review.json',
            'frozen-changed-files.json')],
    })
    save_record()
    for name,record in [('production.patch',full),('production-runtime.patch',runtime),
                        ('instrumentation.patch',reviewed)]:
        target=OUT/name
        require(not target.exists(),f'output already exists: {target}')
        shutil.copyfile(record['path'],target)
        require(identity(target)['sha256']==record['sha256'],'copied patch changed')
    RECORD['production_patch']=identity(OUT/'production.patch')
    RECORD['runtime_only_patch']=identity(OUT/'production-runtime.patch')
    RECORD['instrumentation_patch']=identity(OUT/'instrumentation.patch')
    RECORD['base_archive']=pinned(REG/'base-source.tar',PINS['base_archive'])
    root=Path(tempfile.mkdtemp(prefix='cupid-retained-undo-profile-',dir='/home/LOCAL_USER'))
    source,build=root/'src',root/'build'
    source.mkdir()
    RECORD['workdir']=str(root)
    print(json.dumps({'phase':'source-capture','workdir':str(root)}),flush=True)
    expected_paths=set(candidate)|set(EXPECTED)
    actual_paths={p.relative_to(WORKTREE).as_posix() for p in WORKTREE.rglob('*')
                  if p.is_file() and '.git' not in p.relative_to(WORKTREE).parts}
    require(actual_paths==expected_paths,'diagnostic worktree inventory differs from full candidate plus recorder')
    baseline_manifest=json.loads((BASELINE/'source-manifest.json').read_text())
    baseline_modes={row['relative']:row['mode'] for row in baseline_manifest}
    inventory=[]
    for name in sorted(expected_paths):
        path=WORKTREE/name
        require(not path.is_symlink(),'unexpected source symlink')
        data=path.read_bytes()
        digest=hashlib.sha256(data).hexdigest()
        expected=EXPECTED.get(name,candidate.get(name,{}).get('sha256'))
        require(digest==expected,f'complete diagnostic source differs: {name}')
        mode=candidate[name]['mode'] if name in candidate else baseline_modes[name]
        destination=source/name
        destination.parent.mkdir(parents=True,exist_ok=True)
        destination.write_bytes(data)
        destination.chmod(mode)
        row=identity(destination)
        require(row['sha256']==digest,'fresh source copy changed')
        row.update({'relative':name,'mode':mode})
        inventory.append(row)
    RECORD['source_file_count']=len(inventory)
    RECORD['full_candidate_manifest_matched_except_reviewed_instrumentation']=True
    RECORD['reviewed_changed_files']=[identity(WORKTREE/name) for name in EXPECTED]
    (OUT/'source-manifest.json').write_text(json.dumps(inventory,indent=2)+'\n')
    RECORD['source_manifest']=identity(OUT/'source-manifest.json')
    with (OUT/'instrumented-source.tar.gz').open('xb') as raw:
        with gzip.GzipFile(fileobj=raw,mode='wb',filename='',mtime=0) as zipped:
            with tarfile.open(fileobj=zipped,mode='w|') as archive:
                for row in inventory:
                    info=tarfile.TarInfo('src/'+row['relative'])
                    info.size,info.mode,info.mtime=row['bytes'],row['mode'],regression['source_epoch']
                    with Path(row['path']).open('rb') as content:
                        archive.addfile(info,content)
    RECORD['source_archive']=identity(OUT/'instrumented-source.tar.gz')
    print(json.dumps({'phase':'source-frozen','files':len(inventory),
                      'manifest':RECORD['source_manifest'],'archive':RECORD['source_archive']}),flush=True)
    versions={name:subprocess.check_output(argv,env=ENV,text=True).strip() for name,argv in {
        'compiler':['/usr/bin/g++','--version'],'compiler_version':['/usr/bin/g++','-dumpfullversion'],
        'cmake':['cmake','--version'],'ninja':['ninja','--version'],
        'linker':['ld','--version'],'git':['git','--version']}.items()}
    require(versions==baseline['toolchain'],'baseline toolchain versions changed')
    tool_binaries={name:identity(Path(shutil.which(name)).resolve())
                   for name in ('g++','cmake','ninja','ld','git')}
    cc1plus=subprocess.check_output(['/usr/bin/g++','-print-prog-name=cc1plus'],env=ENV,text=True).strip()
    tool_binaries['cc1plus']=identity(cc1plus)
    require(tool_binaries==baseline['tool_binaries'],'baseline tool binaries changed')
    dependencies=[identity(row['path']) for row in baseline['dependencies']]
    require(dependencies==baseline['dependencies'],'baseline dependencies changed')
    RECORD['toolchain']=versions
    RECORD['tool_binaries']=tool_binaries
    RECORD['dependencies']=dependencies
    RECORD['host']={'system':platform.system(),'release':platform.release(),
                    'machine':platform.machine(),'logical_cpus':os.cpu_count()}
    configure=next(row['argv'] for row in baseline['commands'] if row['label']=='configure')
    old_root=Path(baseline['workdir'])
    configure=[arg.replace(str(old_root/'src'),str(source)).replace(str(old_root/'build'),str(build))
               for arg in configure]
    run('configure',configure)
    run('build',['cmake','--build',str(build),'--target','cupidcoin-reorg-profile','--parallel','2'])
    for name in ('CMakeCache.txt','compile_commands.json','build.ninja','CMakeFiles/rules.ninja',
                 'CMakeFiles/CMakeConfigureLog.yaml'):
        path=build/name
        if path.is_file():
            shutil.copy2(path,OUT/name.replace('/','_'))
    cache=(build/'CMakeCache.txt').read_text().splitlines()
    prefixes=('CMAKE_BUILD_TYPE:','CMAKE_CXX_COMPILER:','CMAKE_CXX_FLAGS:',
              'CMAKE_CXX_FLAGS_RELEASE:','CMAKE_EXE_LINKER_FLAGS:',
              'CMAKE_GENERATOR:','OPENSSL_CRYPTO_LIBRARY:','OPENSSL_INCLUDE_DIR:',
              'SQLite3_LIBRARY:','SQLite3_INCLUDE_DIR:','BUILD_TESTING:',
              'CUPID_BENCHMARKS:','CUPID_QT_WALLET:','CUPID_SANITIZERS:','CUPID_FUZZING:')
    RECORD['selected_cache']=[line for line in cache if line.startswith(prefixes)]
    require(RECORD['selected_cache']==baseline['selected_cache'],'baseline selected build flags changed')
    def selected_commands(path,normal_root):
        rows=json.loads(path.read_text())
        selected={}
        for row in rows:
            if '-DCUPID_REORG_TIMING=1' not in row['command']:
                continue
            relative=Path(row['file']).relative_to(normal_root/'src').as_posix()
            selected[relative]=row['command'].replace(str(normal_root/'src'),'<SOURCE>').replace(
                str(normal_root/'build'),'<BUILD>')
        require(len(selected)==51,'diagnostic compile command count differs')
        return selected
    old_commands=selected_commands(BASELINE/'compile_commands.json',old_root)
    new_commands=selected_commands(build/'compile_commands.json',root)
    require(old_commands==new_commands,'diagnostic compile flags differ after path normalization')
    RECORD['baseline_configuration_and_compile_commands_equal']=True
    RECORD['profile_compile_commands']=len(new_commands)
    binary=build/'cupidcoin-reorg-profile'
    RECORD['core']=identity(binary)
    run('binary-elf',['readelf','-h','-d',str(binary)])
    shutil.copy2(binary,OUT/'cupidcoin-reorg-profile')
    RECORD['binary_evidence_copy']=identity(OUT/'cupidcoin-reorg-profile')
    for row in inventory:
        require(identity(row['path'])['sha256']==row['sha256'],
                f'source changed during diagnostic compilation: {row["relative"]}')
    RECORD['source_unchanged_after_build']=True
    RECORD['build_metadata']=[identity(OUT/name) for name in (
        'CMakeCache.txt','compile_commands.json','build.ninja',
        'CMakeFiles_rules.ninja','CMakeFiles_CMakeConfigureLog.yaml')]
    RECORD['completed']=True
    print(json.dumps({'completed':True,'core':RECORD['core'],'source_manifest':RECORD['source_manifest'],
                      'workdir':str(root),'profile_compile_commands':len(new_commands)}),flush=True)

if __name__=='__main__':
    try:
        main()
    except BaseException as error:
        RECORD['error']=f'{type(error).__name__}: {error}'
        RECORD['traceback']=traceback.format_exc()
        raise
    finally:
        RECORD['elapsed_seconds']=time.monotonic()-START
        RECORD['finished_utc']=datetime.now(timezone.utc).isoformat()
        save_record()

