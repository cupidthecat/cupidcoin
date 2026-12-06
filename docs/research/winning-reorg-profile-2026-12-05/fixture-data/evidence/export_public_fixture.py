#!/usr/bin/env python3
"""Export a public regtest history from a verified disposable clone only."""
from contextlib import closing
from datetime import datetime, timezone
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time
import traceback

OUT=Path(__file__).resolve().parent
MANIFEST=OUT.parent/'extended-recovery-worker/corrected-profile/input-manifest.json'
MANIFEST_SHA='fd3d303c98fa35b69201bf544d9b0ab54be38740aae840ec89f05d0b34b914b1'
HISTORY=Path('/home/LOCAL_USER/cupid-attested-release-binaries-xuf64x5b/cupidcoin-history')
HISTORY_SHA='c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69'
LIMIT=180
BEGIN=time.monotonic()
DEADLINE=BEGIN+LIMIT
RESULT={'purpose':'Clone-only public regtest fixture export','started_utc':datetime.now(timezone.utc).isoformat(),
        'monotonic_origin_seconds':BEGIN,'completed':False,'passed':False,'commands':[],'failures':[]}
EVENTS=None

def now():
    return datetime.now(timezone.utc).isoformat()

def event(kind,**values):
    item={'kind':kind,'t':time.monotonic()-BEGIN,'utc':now(),**values}
    EVENTS.write(json.dumps(item,sort_keys=True)+'\n')
    EVENTS.flush()
    return item

def remaining(cap=None):
    left=DEADLINE-time.monotonic()
    if left<=0:
        raise TimeoutError('whole export deadline reached')
    return min(cap,left) if cap is not None else left

def identity(path):
    info=path.lstat()
    if not stat.S_ISREG(info.st_mode):
        raise RuntimeError('expected a regular non-symlink file: '+str(path))
    h=hashlib.sha256()
    with path.open('rb') as stream:
        for part in iter(lambda:stream.read(1024*1024),b''):
            remaining()
            h.update(part)
    return {'path':str(path),'bytes':info.st_size,'sha256':h.hexdigest()}

def inventory(root,files):
    if root.is_symlink() or not root.is_dir():
        raise RuntimeError('snapshot root is not an ordinary directory')
    expected={r['relative']:r for r in files}
    if len(expected)!=6 or set(expected)!={'blocks.log','chainstate.required','chainstate.sqlite',
                                          'fee-estimator.dat','mempool.age','mempool.dat'}:
        raise RuntimeError('unexpected frozen snapshot inventory')
    entries=list(root.iterdir())
    if {p.name for p in entries}!=set(expected):
        raise RuntimeError('extra or missing snapshot entry (including any WAL)')
    result=[]
    for name,want in sorted(expected.items()):
        got=identity(root/name)
        if got['bytes']!=want['bytes'] or got['sha256']!=want['sha256']:
            raise RuntimeError('snapshot file differs: '+name)
        result.append({**got,'relative':name})
    return result

def selected_history(root,manifest):
    with closing(sqlite3.connect((root/'chainstate.sqlite').as_uri()+'?mode=ro&immutable=1',uri=True)) as db:
        db.execute('PRAGMA query_only=ON')
        rows=db.execute('SELECT id,substr(body,1,132),work FROM blocks ORDER BY arrival').fetchall()
        tip=db.execute("SELECT value FROM metadata WHERE key='tip'").fetchone()[0]
        genesis=db.execute("SELECT value FROM metadata WHERE key='genesis'").fetchone()[0]
    if len(rows)!=3000 or tip.hex()!=manifest['old_selected_snapshot']['tip'] or genesis.hex()!=manifest['genesis']:
        raise RuntimeError('snapshot count/tip/genesis differs')
    parents={}
    work={}
    for block_id,header,block_work in rows:
        if len(block_id)!=48 or len(header)!=132 or block_id in parents:
            raise RuntimeError('invalid canonical block/header inventory')
        parents[block_id]=header[8:56]
        work[block_id]=block_work
    cursor=tip
    seen=set()
    while cursor!=genesis:
        if cursor in seen or cursor not in parents:
            raise RuntimeError('selected parent path is cyclic or incomplete')
        seen.add(cursor)
        cursor=parents[cursor]
    if len(seen)!=3000 or set(parents)!=seen or work[tip].hex()!=manifest['initial']['chainwork']:
        raise RuntimeError('selected height/work or complete selected path differs')
    return {'block_records':len(rows),'selected_height':len(seen),'tip':tip.hex(),
            'genesis':genesis.hex(),'work':work[tip].hex(),'all_records_on_selected_path':True}

def command(label,argv,cap):
    allowed=remaining(cap)
    started=time.monotonic()
    record={'label':label,'argv':[str(x) for x in argv],'started_utc':now(),
            't':started-BEGIN,'limit_seconds':allowed,'timed_out':False}
    RESULT['commands'].append(record)
    event('command_start',**record)
    process=None
    with (OUT/(label+'.stdout')).open('x') as output, (OUT/(label+'.stderr')).open('x') as errors:
        try:
            env=dict(os.environ)
            env.pop('CUPID_REORG_PROFILE_HEIGHT',None)
            process=subprocess.Popen(record['argv'],stdout=output,stderr=errors,env=env)
            record['pid']=process.pid
            record['process_group']=os.getpgid(process.pid)
            if record['process_group']!=os.getpgrp():
                raise RuntimeError('helper escaped supervised process group')
            event('command_spawn',label=label,pid=process.pid,process_group=record['process_group'])
            try:
                record['returncode']=process.wait(timeout=allowed)
            except subprocess.TimeoutExpired:
                record['timed_out']=True
                process.terminate()
                try:
                    record['returncode']=process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    record['returncode']=process.wait(timeout=5)
            record['seconds']=time.monotonic()-started
            record['finished_utc']=now()
            event('command_end',**record)
            if record['timed_out'] or record['returncode']!=0 or record['seconds']>allowed:
                raise RuntimeError(label+' failed or completed after its deadline')
            remaining()
        finally:
            if process is not None and process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
    return json.loads((OUT/(label+'.stdout')).read_text())

def main():
    global EVENTS
    parser=argparse.ArgumentParser()
    parser.add_argument('--driver-sha256',required=True)
    parser.add_argument('--plan-sha256',required=True)
    args=parser.parse_args()
    if os.environ.get('CUPID_FIXTURE_EXPORT_SUPERVISED')!='1':
        raise RuntimeError('use the reviewed supervisor')
    RESULTS_PATH=OUT/'export-result.json'
    if RESULTS_PATH.exists() or (OUT/'old-selected-3000.archive').exists():
        raise RuntimeError('export output already exists; automatic retry is forbidden')
    EVENTS=(OUT/'events.jsonl').open('x')
    originals=None
    manifest=None
    try:
        RESULT['driver']=identity(Path(__file__).resolve())
        RESULT['plan']=identity(OUT/'PLAN.md')
        if RESULT['driver']['sha256']!=args.driver_sha256 or RESULT['plan']['sha256']!=args.plan_sha256:
            raise RuntimeError('frozen control identity differs')
        RESULT['manifest']=identity(MANIFEST)
        RESULT['history']=identity(HISTORY)
        if RESULT['manifest']['sha256']!=MANIFEST_SHA or RESULT['history']['sha256']!=HISTORY_SHA or RESULT['history']['bytes']!=9152112:
            raise RuntimeError('frozen manifest/helper identity differs')
        manifest=json.loads(MANIFEST.read_text())
        originals=Path(manifest['old_selected_snapshot']['path'])
        RESULT['original_before']=inventory(originals,manifest['old_selected_snapshot']['files'])
        RESULT['selected_history']=selected_history(originals,manifest)
        complete=Path(manifest['archive']['path'])
        RESULT['complete_provider_before']=identity(complete)
        if RESULT['complete_provider_before']!=manifest['archive']:
            raise RuntimeError('complete provider archive identity differs')
        root=Path(tempfile.mkdtemp(prefix='cupid-public-fixture-export-',dir='/home/LOCAL_USER'))
        clone=root/'snapshot'
        clone.mkdir(mode=0o700)
        RESULT['workdir']=str(root)
        RESULT['clone']=str(clone)
        print(json.dumps({'workdir':str(root),'clone':str(clone)}),flush=True)
        for item in RESULT['original_before']:
            remaining()
            destination=clone/item['relative']
            with Path(item['path']).open('rb') as source, destination.open('xb') as target:
                shutil.copyfileobj(source,target,1024*1024)
            destination.chmod(0o600)
        RESULT['clone_before']=inventory(clone,manifest['old_selected_snapshot']['files'])
        if selected_history(clone,manifest)!=RESULT['selected_history']:
            raise RuntimeError('clone selected history differs')
        event('verified_clone',clone=str(clone),history=RESULT['selected_history'])
        archive=root/'old-selected-3000.archive'
        exported=command('export',[HISTORY,'export','regtest',clone,archive],120)
        expected={'genesis':manifest['genesis'],'parameters':manifest['archive_report']['parameters'],
                  'tip':manifest['old_selected_snapshot']['tip'],'work':manifest['initial']['chainwork'],
                  'block_records':3000,'source_bound':True}
        if any(exported.get(k)!=v for k,v in expected.items()) or not re.fullmatch('[0-9a-f]{96}',exported.get('commitment','')):
            raise RuntimeError('exported archive report differs from frozen selected history')
        RESULT['export_report']=exported
        verified=command('verify',[HISTORY,'verify','regtest',archive,exported['commitment']],60)
        RESULT['verify_report']=verified
        if verified!=exported:
            raise RuntimeError('commitment-bound verification differs from export')
        RESULT['archive']=identity(archive)
        if RESULT['archive']['bytes']!=exported['archive_bytes'] or RESULT['archive']['bytes']>32*1024*1024:
            raise RuntimeError('archive size differs or exceeds the fixture output bound')
        RESULT['clone_after_history']=selected_history(clone,manifest)
        if RESULT['clone_after_history']!=RESULT['selected_history']:
            raise RuntimeError('clone history changed during export')
        destination=OUT/'old-selected-3000.archive'
        with archive.open('rb') as source, destination.open('xb') as target:
            shutil.copyfileobj(source,target,1024*1024)
        RESULT['public_archive_candidate']=identity(destination)
        if any(RESULT['public_archive_candidate'][k]!=RESULT['archive'][k] for k in ('bytes','sha256')):
            raise RuntimeError('copied public archive differs')
        event('archive_verified',archive=RESULT['public_archive_candidate'],commitment=exported['commitment'])
        RESULT['completed']=True
    except BaseException as exc:
        RESULT['failures'].append(type(exc).__name__+': '+str(exc))
        RESULT['exception']=traceback.format_exc()
    finally:
        if originals is not None and manifest is not None:
            try:
                RESULT['original_after']=inventory(originals,manifest['old_selected_snapshot']['files'])
                RESULT['complete_provider_after']=identity(Path(manifest['archive']['path']))
                if RESULT['original_after']!=RESULT.get('original_before') or RESULT['complete_provider_after']!=RESULT.get('complete_provider_before'):
                    raise RuntimeError('original inputs changed')
                RESULT['originals_unchanged']=True
            except BaseException as exc:
                RESULT['originals_unchanged']=False
                RESULT['failures'].append('final original-input check: '+type(exc).__name__+': '+str(exc))
        RESULT['elapsed_seconds']=time.monotonic()-BEGIN
        RESULT['finished_utc']=now()
        RESULT['passed']=bool(RESULT['completed'] and RESULT.get('originals_unchanged') and not RESULT['failures']
                              and RESULT['elapsed_seconds']<=LIMIT)
        event('export_finished',passed=RESULT['passed'],completed=RESULT['completed'],failures=RESULT['failures'])
        EVENTS.close()
        with RESULTS_PATH.open('x') as stream:
            stream.write(json.dumps(RESULT,indent=2)+'\n')
    print(json.dumps({'passed':RESULT['passed'],'completed':RESULT['completed'],'failures':RESULT['failures'],
                      'result':str(RESULTS_PATH)}),flush=True)
    return 0 if RESULT['passed'] else 1

if __name__=='__main__':
    sys.exit(main())

