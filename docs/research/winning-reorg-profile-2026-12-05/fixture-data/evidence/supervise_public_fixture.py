#!/usr/bin/env python3
"""Supervise the clone-only fixture export through final evidence copying."""
from datetime import datetime, timezone
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

OUT=Path(__file__).resolve().parent
DRIVER=OUT/'export_public_fixture.py'
LIMIT=180
parser=argparse.ArgumentParser()
parser.add_argument('--driver-sha256',required=True)
parser.add_argument('--plan-sha256',required=True)
args=parser.parse_args()
for path,expected in ((DRIVER,args.driver_sha256),(OUT/'PLAN.md',args.plan_sha256)):
    if hashlib.sha256(path.read_bytes()).hexdigest()!=expected:
        raise RuntimeError('frozen control hash differs: '+str(path))
started=time.monotonic()
result={'attempt':1,'purpose':'Clone-only public fixture export',
        'started_utc':datetime.now(timezone.utc).isoformat(),'limit_seconds':LIMIT,
        'driver_sha256':args.driver_sha256,'plan_sha256':args.plan_sha256,
        'timed_out':False,'leftover_process_group':False}
def signal_group(pid,sig):
    try:
        os.killpg(pid,sig)
    except ProcessLookupError:
        pass
with (OUT/'supervised.stdout').open('x') as output, (OUT/'supervised.stderr').open('x') as errors:
    child=subprocess.Popen([sys.executable,str(DRIVER),'--driver-sha256',args.driver_sha256,
                            '--plan-sha256',args.plan_sha256],stdout=output,stderr=errors,
                            env={**os.environ,'CUPID_FIXTURE_EXPORT_SUPERVISED':'1'},
                            start_new_session=True)
    result['pid']=child.pid
    try:
        result['returncode']=child.wait(timeout=max(0.001,LIMIT-(time.monotonic()-started)))
    except subprocess.TimeoutExpired:
        result['timed_out']=True
        signal_group(child.pid,signal.SIGTERM)
        try:
            result['returncode']=child.wait(timeout=5)
        except subprocess.TimeoutExpired:
            signal_group(child.pid,signal.SIGKILL)
            result['returncode']=child.wait(timeout=5)
    finally:
        try:
            os.killpg(child.pid,0)
        except ProcessLookupError:
            pass
        else:
            result['leftover_process_group']=True
            signal_group(child.pid,signal.SIGTERM)
            time.sleep(0.2)
            signal_group(child.pid,signal.SIGKILL)
result['elapsed_seconds']=time.monotonic()-started
result['finished_utc']=datetime.now(timezone.utc).isoformat()
result['passed']=bool(result.get('returncode')==0 and not result['timed_out']
                      and not result['leftover_process_group'] and result['elapsed_seconds']<=LIMIT)
with (OUT/'supervision-result.json').open('x') as stream:
    stream.write(json.dumps(result,indent=2)+'\n')
print(json.dumps(result),flush=True)
sys.exit(0 if result['passed'] else 1)

