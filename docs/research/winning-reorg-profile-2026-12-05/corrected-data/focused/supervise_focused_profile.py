#!/usr/bin/env python3
"""Run the extended diagnostic in its own process group with a whole-run deadline."""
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

OUT = Path(__file__).resolve().parent
HARNESS = OUT / 'profile_winning_recovery.py'
parser = argparse.ArgumentParser()
parser.add_argument('--execution-spec', required=True, type=Path)
parser.add_argument('--spec-sha256', required=True)
args = parser.parse_args()
if hashlib.sha256(args.execution_spec.read_bytes()).hexdigest() != args.spec_sha256:
    raise RuntimeError('frozen execution specification hash differs')
LIMIT = 900
started = time.monotonic()
started_utc = datetime.now(timezone.utc).isoformat()
result = {'attempt':1,'configuration':'corrected-source-instrumented-winning-recovery','started_utc':started_utc,'limit_seconds':LIMIT,
          'harness_sha256':hashlib.sha256(HARNESS.read_bytes()).hexdigest(),
          'plan_sha256':hashlib.sha256((OUT/'PLAN.md').read_bytes()).hexdigest(),
          'execution_spec_sha256':args.spec_sha256,
          'timed_out':False,'leftover_process_group':False}

def signal_group(pid, signum):
    try:
        os.killpg(pid,signum)
    except ProcessLookupError:
        pass

with (OUT/'supervised.stdout').open('x') as output, (OUT/'supervised.stderr').open('x') as errors:
    child = subprocess.Popen([sys.executable,str(HARNESS),'--execution-spec',str(args.execution_spec.resolve()),
                              '--spec-sha256',args.spec_sha256],stdout=output,stderr=errors,
                             env={**os.environ,'CUPID_FOCUSED_SUPERVISED':'1'},
                             start_new_session=True)
    result['pid'] = child.pid
    try:
        result['returncode'] = child.wait(timeout=max(0.001,LIMIT-(time.monotonic()-started)))
    except subprocess.TimeoutExpired:
        result['timed_out'] = True
        signal_group(child.pid,signal.SIGTERM)
        try:
            result['returncode'] = child.wait(timeout=10)
        except subprocess.TimeoutExpired:
            signal_group(child.pid,signal.SIGKILL)
            result['returncode'] = child.wait(timeout=5)
    finally:
        # Every node and client inherits this fresh group. A surviving descendant
        # makes supervision fail and is stopped; no existing service shares it.
        try:
            os.killpg(child.pid,0)
        except ProcessLookupError:
            pass
        else:
            result['leftover_process_group'] = True
            signal_group(child.pid,signal.SIGTERM)
            time.sleep(0.2)
            signal_group(child.pid,signal.SIGKILL)
result['elapsed_seconds'] = time.monotonic()-started
result['finished_utc'] = datetime.now(timezone.utc).isoformat()
result['passed'] = (result.get('returncode') == 0 and not result['timed_out']
                    and not result['leftover_process_group'] and result['elapsed_seconds'] <= LIMIT)
(OUT/'supervision-result.json').write_text(json.dumps(result,indent=2))
print(json.dumps(result),flush=True)
sys.exit(0 if result['passed'] else 1)
