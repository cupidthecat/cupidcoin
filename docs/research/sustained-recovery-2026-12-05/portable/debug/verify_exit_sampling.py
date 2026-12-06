#!/usr/bin/env python3
"""Verify only the watchdog exit-sampling correction; no CupidCoin node starts."""
import argparse
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import threading
import time
from unittest.mock import patch

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output-dir', type=Path, required=True)
args = parser.parse_args()
inputs = Path(__file__).resolve().parent
out = args.output_dir.resolve()
out.mkdir(parents=True, exist_ok=False)
spec = importlib.util.spec_from_file_location('extended_recovery',inputs/'qualify_extended_recovery.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
module.START = time.monotonic()
outcomes = []

def reset_events():
    module.EVENTS = io.StringIO()

def events():
    return [json.loads(line) for line in module.EVENTS.getvalue().splitlines()]

def clean(process):
    if process.poll() is None:
        process.terminate()
    return process.wait(timeout=5)

reset_events()
child = subprocess.Popen(['/bin/true'])
child._waitpid_lock.acquire()
release = None
try:
    deadline = time.monotonic()+2
    while 'State:\tZ' not in Path(f'/proc/{child.pid}/status').read_text():
        if time.monotonic() >= deadline:
            raise TimeoutError('controlled child did not become a zombie')
        time.sleep(0.001)
    release = threading.Timer(0.02,child._waitpid_lock.release)
    release.start()
    module.check_process_memory(child)
    release.join()
    records = events()
    if child.wait(timeout=5) != 0:
        raise AssertionError('normal child did not exit successfully')
    if [r['kind'] for r in records] != ['process_memory_missing','process_memory_exit_resolved']:
        raise AssertionError('corrected helper did not observe and resolve the exit transition')
    if 'State:\tZ' not in records[0]['status']:
        raise AssertionError('terminal status was not retained')
    outcomes.append({'case':'normal exited child while another waiter owns lock',
                     'passed':True,'exit_code':child.returncode,'events':records})
finally:
    if release is None:
        child._waitpid_lock.release()
    elif release.is_alive():
        release.join()
    clean(child)

original_read = Path.read_text
for name,snapshot,expected in (
    ('live child still missing metrics',
     'Name:\tsleep\nState:\tS (sleeping)\n',
     'did not exit within 0.1 seconds'),
    ('partial snapshot over high-water limit',
     f'Name:\tsleep\nState:\tS (sleeping)\nVmHWM:\t{module.MAX_RSS//1024+1} kB\n',
     'exceeds 512 MiB RSS/high-water'),
):
    reset_events()
    child = subprocess.Popen(['/bin/sleep','1'])
    target = Path(f'/proc/{child.pid}/status')
    def controlled_read(path,*args,**kwargs):
        if path == target:
            return snapshot + f'Pid:\t{child.pid}\n'
        return original_read(path,*args,**kwargs)
    try:
        began = time.monotonic()
        with patch.object(Path,'read_text',controlled_read):
            try:
                module.check_process_memory(child)
            except RuntimeError as error:
                message = str(error)
            else:
                raise AssertionError('invalid memory snapshot was accepted')
        if expected not in message or child.poll() is not None:
            raise AssertionError('expected failure or child liveness differs')
        records = events()
        if name.startswith('live'):
            if [r['kind'] for r in records] != ['process_memory_missing','process_memory_unresolved']:
                raise AssertionError('running-process failure evidence differs')
        elif [r['kind'] for r in records] != ['process_memory_limit']:
            raise AssertionError('partial high-water violation was not retained')
        outcomes.append({'case':name,'passed':True,'seconds':time.monotonic()-began,
                         'error':message,'status_source':'controlled snapshot for an actual running child',
                         'events':records})
    finally:
        clean(child)

result = {'scope':'sampler-only regression checks; no CupidCoin command or workload',
          'passed':all(item['passed'] for item in outcomes),'cases':outcomes}
(out/'exit-sampling-verification.json').write_text(json.dumps(result,indent=2))
print(json.dumps(result,indent=2))
