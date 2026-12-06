#!/usr/bin/env python3
"""Reproduce only the exit-sampling assumption; no CupidCoin process is started."""
import argparse
import hashlib
import inspect
import json
from pathlib import Path
import platform
import subprocess
import time
from datetime import datetime, timezone

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output-dir', type=Path, required=True)
args = parser.parse_args()
out = args.output_dir.resolve()
out.mkdir(parents=True, exist_ok=False)
source = inspect.getsource(subprocess.Popen._internal_poll)
(out/'python-subprocess-internal-poll.txt').write_text(source)
result = {'utc':datetime.now(timezone.utc).isoformat(),'python':platform.python_version(),
          'source':subprocess.__file__,'internal_poll_sha256':hashlib.sha256(source.encode()).hexdigest(),
          'purpose':'controlled child-exit case, not reconstruction of uncaptured first-run /proc status'}
process = subprocess.Popen(['/bin/true'])
held = process._waitpid_lock.acquire()
try:
    deadline = time.monotonic()+2
    while True:
        raw = Path(f'/proc/{process.pid}/status').read_text()
        fields = {line.split(':',1)[0]:line.split(':',1)[1].strip()
                  for line in raw.splitlines() if ':' in line}
        if fields.get('State','').startswith(('Z','X')):
            break
        if time.monotonic() >= deadline:
            raise TimeoutError('child did not reach terminal state')
        time.sleep(0.001)
    first = process.poll()
    second = process.poll()
    memory_missing = not {'VmRSS','VmHWM'}.issubset(fields)
    result.update(pid=process.pid,waitpid_lock_held=held,
                  observed_fields={k:fields.get(k) for k in ('Name','State','Pid','PPid','VmRSS','VmHWM')},
                  first_poll=first,second_poll=second,memory_missing=memory_missing,
                  original_sampler_would_raise=first is None and memory_missing and second is None)
finally:
    process._waitpid_lock.release()
    result['reaped_exit_code'] = process.wait(timeout=5)
result['reproduced'] = result['original_sampler_would_raise'] and result['reaped_exit_code'] == 0
(out/'exit-sampling-diagnosis.json').write_text(json.dumps(result,indent=2))
print(json.dumps(result,indent=2))
if not result['reproduced']:
    raise SystemExit(1)
