#!/usr/bin/env python3
"""Bounded regtest-only branch repair diagnostic using supported node commands."""
import argparse
from contextlib import closing, contextmanager
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import select
import shutil
import signal
import socket
import sqlite3
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--build-dir', type=Path, required=True,
                    help='Existing candidate build containing cupidcoin and cupidcoin-history')
parser.add_argument('--output-dir', type=Path, required=True,
                    help='Directory for a new copy of the run evidence')
parser.add_argument('--work-root', type=Path, default=Path(tempfile.gettempdir()),
                    help='Existing directory for a new disposable regtest workspace')
options = parser.parse_args()
BUILD = options.build_dir.resolve(strict=True)
CORE = BUILD / 'cupidcoin'
ARCHIVE = BUILD / 'cupidcoin-history'
OUT = options.output_dir.resolve()
OUT.mkdir(parents=True, exist_ok=True)
INPUTS = Path(__file__).resolve().parent
NETWORK = struct.pack('<I', 0x43555052)
WIRE_TAG = b'CupidCoin/wire/v1'
START = time.monotonic()
DEADLINE = START + 1200
ROOT = Path(tempfile.mkdtemp(prefix='cupid-branch-recovery-', dir=options.work_root))
LOGS = ROOT / 'evidence'
LOGS.mkdir()
(ROOT / 'temp').mkdir()
ENV = {**os.environ, 'TMPDIR': str(ROOT / 'temp'), 'SQLITE_TMPDIR': str(ROOT / 'temp')}
LOCK = threading.Lock()
EVENTS = (LOGS / 'events.jsonl').open('x', buffering=1)
COMMAND_COUNT = 0
ACTIVE = []
RESULT = {'started_utc': datetime.now(timezone.utc).isoformat(), 'workdir': str(ROOT),
          'plan_sha256': hashlib.sha256((INPUTS / 'PLAN.md').read_bytes()).hexdigest(),
          'criteria': {'probe_seconds': 2.0, 'probe_timeout_seconds': 5,
                       'cycle_seconds': 120, 'stop_seconds': 10,
                       'max_receiver_rss_bytes': 512 * 1024 * 1024,
                       'later_cycle_rss_increase_bytes': 32 * 1024 * 1024,
                       'whole_trial_seconds': 1200},
          'history_sizes': [256, 1024], 'cycles_per_size': 2,
          'repairs_per_cycle': 3, 'tree_interval': 32, 'recent_window': 32,
          'workload': 'coinbase-only regtest; loopback archival peer; no public traffic',
          'cycles': [], 'sizes': [], 'failures': []}


def event(kind, **data):
    item = {'t': time.monotonic() - START, 'kind': kind, **data}
    with LOCK:
        EVENTS.write(json.dumps(item, sort_keys=True) + '\n')
    if kind in ('size_prepare', 'service_ready', 'cycle_complete', 'size_complete', 'trial_failure'):
        print(json.dumps(item, sort_keys=True), flush=True)
    return item


def remaining(cap=120):
    value = DEADLINE - time.monotonic()
    if value <= 0:
        raise TimeoutError('twenty-minute trial bound reached')
    return min(cap, value)


def command(binary, *args, timeout=120):
    global COMMAND_COUNT
    COMMAND_COUNT += 1
    label = f'command-{COMMAND_COUNT:04d}'
    argv = [str(binary), *map(str, args)]
    started = time.monotonic()
    event('command_start', label=label, argv=argv)
    result = subprocess.run(argv, capture_output=True, text=True, env=ENV,
                            timeout=remaining(timeout))
    elapsed = time.monotonic() - started
    (LOGS / f'{label}.stdout').write_text(result.stdout)
    (LOGS / f'{label}.stderr').write_text(result.stderr)
    event('command_end', label=label, seconds=elapsed, returncode=result.returncode)
    if result.returncode:
        raise RuntimeError(f'{label} failed ({result.returncode}): {result.stderr.strip()}')
    return result.stdout.strip()


def node(directory, *args, **kwargs):
    return command(CORE, '--network', 'regtest', '--datadir', directory, *args, **kwargs)


def njson(directory, *args, **kwargs):
    return json.loads(node(directory, *args, **kwargs))


def sql(directory, query, params=()):
    uri = (directory / 'chainstate.sqlite').as_uri() + '?mode=ro'
    with closing(sqlite3.connect(uri, uri=True, timeout=5)) as db:
        return db.execute(query, params).fetchall()


def counts(directory):
    return {'blocks': sql(directory, 'SELECT count(*) FROM blocks')[0][0],
            'omitted_bodies': sql(directory, 'SELECT count(*) FROM block_bodies WHERE body IS NULL')[0][0],
            'omitted_trees': sql(directory, 'SELECT count(*) FROM branch_omissions')[0][0],
            'branch_nodes': sql(directory, 'SELECT count(*) FROM branch_nodes')[0][0],
            'tip': sql(directory, "SELECT hex(value) FROM metadata WHERE key='tip'")[0][0].lower()}


def frame(kind, payload):
    digest = hashlib.sha3_384(struct.pack('<I', len(WIRE_TAG)) + WIRE_TAG +
                             NETWORK + bytes([kind]) + payload).digest()[:16]
    return b'CPRP2P01' + bytes([kind]) + struct.pack('<I', len(payload)) + digest + payload


def set_deadline(sock, deadline):
    budget = deadline - time.monotonic()
    if budget <= 0:
        raise TimeoutError('five-second complete peer probe deadline')
    sock.settimeout(budget)


def send(sock, payload, deadline):
    set_deadline(sock, deadline)
    sock.sendall(payload)


def read_exact(sock, count, deadline):
    chunks = []
    while count:
        set_deadline(sock, deadline)
        part = sock.recv(count)
        if not part:
            raise EOFError('peer closed before the complete frame')
        chunks.append(part)
        count -= len(part)
    return b''.join(chunks)


def response(sock, deadline):
    header = read_exact(sock, 29, deadline)
    if header[:8] != b'CPRP2P01':
        raise AssertionError('response magic differs')
    kind, length = header[8], struct.unpack_from('<I', header, 9)[0]
    if length > 4 * 1024 * 1024:
        raise AssertionError('response exceeds one block')
    payload = read_exact(sock, length, deadline)
    if frame(kind, payload) != header + payload:
        raise AssertionError('response checksum differs')
    return kind, payload


def handshake(sock, genesis, deadline):
    hello = struct.pack('<I', 2) + NETWORK + bytes.fromhex(genesis)
    send(sock, frame(1, hello), deadline)
    if response(sock, deadline) != (1, hello):
        raise AssertionError('greeting differs')


def header_probe(endpoint, genesis, tip):
    host, port = endpoint.split(':')
    deadline = time.monotonic() + 5
    with socket.create_connection((host, int(port)), timeout=5) as sock:
        handshake(sock, genesis, deadline)
        locator = struct.pack('<I', 1) + bytes.fromhex(tip)
        send(sock, frame(2, locator), deadline)
        expected = bytes.fromhex(tip) + b'\0' + struct.pack('<I', 0)
        if response(sock, deadline) != (7, expected):
            raise AssertionError('same-tip ordinary header page differs')
        send(sock, frame(4, b''), deadline)


def offer(endpoint, genesis, block_id, block):
    host, port = endpoint.split(':')
    deadline = time.monotonic() + 5
    with socket.create_connection((host, int(port)), timeout=5) as sock:
        handshake(sock, genesis, deadline)
        send(sock, frame(11, block[:132]), deadline)
        kind, data = response(sock, deadline)
        if kind == 6 and data == bytes.fromhex(block_id):
            return 'accepted'
        if kind == 12 and not data:
            return 'deferred'
        if (kind, data) != (8, bytes.fromhex(block_id)):
            raise AssertionError(f'unexpected offered-header reply {kind}')
        send(sock, frame(3, block), deadline)
        kind, data = response(sock, deadline)
        if kind == 6 and data == bytes.fromhex(block_id):
            return 'accepted'
        if kind == 255 and not data:
            return 'rejected'
        raise AssertionError(f'unexpected offered-body reply {kind}')


def directory_bytes(directory):
    total = 0
    for path in directory.iterdir():
        try:
            if path.is_file():
                total += path.stat().st_size
        except FileNotFoundError:
            pass
    return total


def process_sample(process, directory):
    status = {}
    for line in Path(f'/proc/{process.pid}/status').read_text().splitlines():
        key, _, value = line.partition(':')
        if key in ('VmRSS', 'VmHWM', 'VmSize', 'Threads'):
            status[key] = int(value.split()[0]) * (1024 if key != 'Threads' else 1)
    if status.get('VmRSS', 0) <= 0 or status.get('VmHWM', 0) <= 0:
        raise RuntimeError('live receiver resource sample lacks positive RSS/high-water RSS')
    io = {}
    for line in Path(f'/proc/{process.pid}/io').read_text().splitlines():
        key, _, value = line.partition(':')
        io[key] = int(value.strip())
    unlinked = {}
    for fd in Path(f'/proc/{process.pid}/fd').iterdir():
        try:
            target = os.readlink(fd)
            info = fd.stat()
            if target.endswith(' (deleted)') and stat.S_ISREG(info.st_mode):
                unlinked[(info.st_dev, info.st_ino)] = info.st_size
        except FileNotFoundError:
            pass
    return {**status, 'io': io, 'named_directory_bytes': directory_bytes(directory),
            'open_unlinked_regular_bytes': sum(unlinked.values())}


class Probes:
    def __init__(self, process, directory, endpoint, genesis, tip, label):
        self.process, self.directory, self.endpoint = process, directory, endpoint
        self.genesis, self.tip, self.label = genesis, tip, label
        self.stop = threading.Event()
        self.phase = 'baseline'
        self.records = []
        self.samples = []
        self.thread_errors = []
        self.threads = [threading.Thread(target=self.guard, args=(kind, self.probe, kind), daemon=True)
                        for kind in ('rpc', 'headers')]
        self.threads.append(threading.Thread(target=self.guard, args=('resource', self.sample), daemon=True))

    def guard(self, name, function, *args):
        try:
            function(*args)
        except BaseException as failure:
            error = {'monitor': name, 'error': f'{type(failure).__name__}: {failure}'}
            self.thread_errors.append(error)
            self.stop.set()
            try:
                event('monitor_failure', cycle=self.label, **error)
            except BaseException:
                pass

    def start(self):
        for thread in self.threads:
            thread.start()

    def probe(self, kind):
        while not self.stop.is_set():
            started, phase = time.monotonic(), self.phase
            error = None
            try:
                if kind == 'headers':
                    header_probe(self.endpoint, self.genesis, self.tip)
                else:
                    result = subprocess.run([str(CORE), '--network', 'regtest', '--datadir',
                                             str(self.directory), 'rpc-info'], capture_output=True,
                                            text=True, timeout=5, env=ENV)
                    if result.returncode:
                        raise RuntimeError(result.stderr.strip())
                    info = json.loads(result.stdout)
                    if info['tip'] != self.tip:
                        raise AssertionError('RPC selected tip changed after a losing offer')
            except Exception as failure:
                error = f'{type(failure).__name__}: {failure}'
            duration = time.monotonic() - started
            record = event('probe', cycle=self.label, phase=phase, probe=kind,
                           seconds=duration, error=error)
            self.records.append(record)
            self.stop.wait(0.05 if kind == 'rpc' else 0.10)

    def sample(self):
        while not self.stop.is_set():
            if self.process.poll() is not None:
                raise RuntimeError('receiver exited while resource sampling was active')
            sample = event('resource', cycle=self.label, phase=self.phase,
                           **process_sample(self.process, self.directory))
            self.samples.append(sample)
            self.stop.wait(0.10)

    def finish(self):
        self.stop.set()
        for thread in self.threads:
            thread.join(timeout=6)
            if thread.is_alive():
                raise RuntimeError('probe thread did not stop')
        if self.thread_errors:
            RESULT.setdefault('monitor_errors', []).extend(self.thread_errors)
            raise RuntimeError(f'{self.label}: evidence monitor failed: {self.thread_errors}')
        if self.process.poll() is not None:
            raise RuntimeError('receiver exited before evidence collection finished')
        if not self.samples or not {'baseline', 'final-idle'}.issubset(s['phase'] for s in self.samples):
            raise RuntimeError('resource evidence is missing baseline or final-idle samples')
        for kind in ('rpc', 'headers'):
            measured = [record for record in self.records if record['probe'] == kind]
            if not measured or not {'baseline', 'final-idle'}.issubset(record['phase'] for record in measured):
                raise RuntimeError(f'{kind} evidence is missing baseline or final-idle probes')
        return {'probe_counts': {kind: sum(r['probe'] == kind for r in self.records)
                                 for kind in ('rpc', 'headers')},
                'max_probe_seconds': {kind: max((r['seconds'] for r in self.records
                                               if r['probe'] == kind), default=0)
                                      for kind in ('rpc', 'headers')},
                'probe_failures': [r for r in self.records if r['error'] or r['seconds'] > 2],
                'peak_rss_bytes': max(s['VmHWM'] for s in self.samples),
                'peak_named_directory_bytes': max((s['named_directory_bytes'] for s in self.samples), default=0),
                'peak_open_unlinked_regular_bytes': max((s['open_unlinked_regular_bytes'] for s in self.samples), default=0),
                'resource_samples': len(self.samples),
                'max_sampling_gap_seconds': max((b['t']-a['t'] for a, b in zip(self.samples, self.samples[1:])), default=0),
                'monitor_errors': self.thread_errors}


@contextmanager
def service(directory, label, startup=(), peer=None, rpc=False):
    with socket.socket() as reservation:
        reservation.bind(('127.0.0.1', 0))
        port = reservation.getsockname()[1]
    endpoint = f'127.0.0.1:{port}'
    argv = [str(CORE), '--network', 'regtest', '--datadir', str(directory), *startup,
            'run', '--listen', endpoint]
    if peer:
        argv += ['--connect', peer, '--max-outbound', '2', '--refresh-ms', '5000',
                 '--retry-initial-ms', '250', '--retry-max-ms', '1000']
    if rpc:
        argv += ['--local-rpc']
    out_path, err_path = LOGS / f'{label}.stdout', LOGS / f'{label}.stderr'
    with out_path.open('x') as out, err_path.open('x') as err:
        process = subprocess.Popen(argv, stdout=out, stderr=err, text=True, env=ENV)
        ACTIVE.append(process)
        event('service_start', label=label, argv=argv, pid=process.pid, endpoint=endpoint)
        ready_until = time.monotonic() + remaining(120)
        try:
            while True:
                if process.poll() is not None:
                    raise RuntimeError(f'{label} exited before readiness: {err_path.read_text()}')
                if out_path.stat().st_size:
                    first = out_path.read_text().splitlines()[0]
                    if not first.startswith('Running regtest peer service'):
                        raise RuntimeError(f'{label} unexpected first output: {first}')
                    break
                if time.monotonic() >= ready_until:
                    raise TimeoutError(f'{label} did not become ready')
                time.sleep(0.05)
            event('service_ready', label=label, pid=process.pid)
            yield endpoint, process
        finally:
            stopped = time.monotonic()
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
                    RESULT['failures'].append(f'{label}: exceeded ten-second clean stop')
            ACTIVE.remove(process)
            event('service_stop', label=label, seconds=time.monotonic()-stopped,
                  returncode=process.returncode)
            if process.returncode:
                raise RuntimeError(f'{label} service exit {process.returncode}: {err_path.read_text()}')


def prepare(height):
    base = ROOT / f'height-{height}'
    base.mkdir()
    source, receiver = base / 'reference', base / 'receiver'
    parents = [height - offset for offset in (65, 129, 193)]
    owner = node(base / 'unused', 'owner-address', 'aa' * 48)
    current = 0
    snapshots = {}
    parent_ids = {}
    for target in sorted(parents):
        info = njson(source, 'mine', target-current, owner)
        current = target
        prefix = base / f'prefix-{target}'
        shutil.copytree(source, prefix)
        snapshots[target] = prefix
        parent_ids[target] = info['tip']
    initial = njson(source, 'mine', height-current, owner)
    for migration in ('enable-branch-state', 'enable-block-metadata', 'separate-block-bodies', 'enable-undo-omissions'):
        njson(source, migration)
    shutil.copytree(source, receiver)
    branches = []
    for cycle in range(2):
        batch = []
        for ordinal, target in enumerate(parents):
            branch = base / f'side-{cycle}-{ordinal}'
            shutil.copytree(snapshots[target], branch)
            public = hashlib.sha3_384(f'{height}/{cycle}/{ordinal}'.encode()).hexdigest()
            side_owner = node(base / 'unused', 'owner-address', public)
            info = njson(branch, 'mine', 1, side_owner)
            blockfile = base / f'side-{cycle}-{ordinal}.block'
            node(branch, 'export-block', info['tip'], blockfile)
            njson(source, 'import-block', blockfile)
            batch.append({'height': target, 'parent': parent_ids[target],
                          'id': info['tip'], 'file': blockfile})
        branches.append(batch)
    reference = njson(source, 'verify')
    archive = base / 'reference.archive'
    report = json.loads(command(ARCHIVE, 'export', 'regtest', source, archive))
    assert report['block_records'] == height + 6 and reference['tip'] == initial['tip']
    return base, source, receiver, initial, branches, archive, report


def row_digest(rows):
    canonical = [[value.hex() if isinstance(value, bytes) else value for value in row] for row in rows]
    return hashlib.sha256(json.dumps(canonical, separators=(',', ':')).encode()).hexdigest()


def compare_before_reindex(receiver, reference, startup, accepted_count):
    observations = {}
    checks = {
        'accepted_records': ('SELECT arrival,id,body_hash,work,state_hash FROM blocks '
                             'WHERE arrival<=? ORDER BY arrival', (accepted_count,)),
        'branch_roots': ('SELECT r.block_id,r.root FROM branch_roots r JOIN blocks b ON b.id=r.block_id '
                         'WHERE b.arrival<=? ORDER BY r.block_id', (accepted_count,)),
        'selected_coins': ('SELECT * FROM coins ORDER BY outpoint', ()),
        'selected_history': ('SELECT id FROM transaction_ids ORDER BY id', ()),
    }
    for label, (query, params) in checks.items():
        actual, expected = sql(receiver, query, params), sql(reference, query, params)
        if actual != expected:
            raise AssertionError(f'pre-reindex live {label} differs from reference')
        observations[label] = {'rows': len(actual), 'sha256': row_digest(actual)}
    retained = sql(receiver, 'SELECT arrival,body FROM block_bodies WHERE body IS NOT NULL ORDER BY arrival')
    expected_bodies = dict(sql(reference, 'SELECT arrival,body FROM block_bodies WHERE arrival<=?', (accepted_count,)))
    if any(expected_bodies.get(arrival) != body for arrival, body in retained):
        raise AssertionError('pre-reindex retained canonical body differs from reference')
    observations['retained_bodies'] = {'rows': len(retained), 'sha256': row_digest(retained)}
    # The supported collector authenticates every currently promised tree,
    # including every repaired root, before removing only unreachable garbage.
    # It cannot repair a missing/corrupt reachable node or alter accepted state.
    observations['authenticated_collection'] = njson(receiver, *startup, 'collect-branch-garbage')
    current_nodes = sql(receiver, 'SELECT hash,node FROM branch_nodes ORDER BY hash')
    expected_nodes = dict(sql(reference, 'SELECT hash,node FROM branch_nodes'))
    if not current_nodes or any(expected_nodes.get(key) != value for key, value in current_nodes):
        raise AssertionError('pre-reindex reachable tree nodes differ from the complete reference')
    observations['materialized_nodes'] = {'rows': len(current_nodes), 'sha256': row_digest(current_nodes)}
    event('pre_reindex_live_state_verified', accepted_count=accepted_count, checks=observations)
    return observations


def run_size(height):
    event('size_prepare', height=height)
    base, source, receiver, initial, branches, archive, reference = prepare(height)
    anchor = node(receiver, 'restart-anchor')
    reference_anchor = node(source, 'restart-anchor')
    peaks = []
    with service(source, f'archive-{height}') as (peer, _):
        for cycle in range(2):
            label = f'height-{height}-cycle-{cycle+1}'
            if cycle:
                previous = ['--indexed-chain-metadata', '--disk-selected-state', '--restart-anchor',
                            anchor, '--allow-omitted-bodies']
                anchor = node(receiver, *previous, 'restart-anchor')
            history = json.loads(command(ARCHIVE, 'prune-history', 'regtest', archive, receiver,
                                         reference['commitment'], anchor, 32))
            trees = json.loads(command(ARCHIVE, 'prune-branch-state', 'regtest', archive, receiver,
                                       reference['commitment'], anchor, 32, 32))
            before = counts(receiver)
            startup = ['--indexed-chain-metadata', '--disk-selected-state', '--restart-anchor',
                       anchor, '--allow-omitted-bodies']
            repairs = []
            cycle_started = time.monotonic()
            with service(receiver, label, startup=startup, peer=peer, rpc=True) as (endpoint, process):
                probes = Probes(process, receiver, endpoint, reference['genesis'], initial['tip'], label)
                probes.start()
                try:
                    time.sleep(3)
                    for index, branch in enumerate(branches[cycle]):
                        if not sql(receiver, 'SELECT 1 FROM branch_omissions WHERE block_id=?',
                                   (bytes.fromhex(branch['parent']),)):
                            raise AssertionError('planned repair parent is not explicitly omitted')
                        observed_before = counts(receiver)
                        probes.phase = f'repair-{index+1}'
                        started = time.monotonic()
                        block = branch['file'].read_bytes()
                        replies = []
                        while True:
                            remaining()
                            if time.monotonic() - cycle_started > 120:
                                raise TimeoutError(f'{label}: cycle exceeded 120 seconds')
                            try:
                                reply = offer(endpoint, reference['genesis'], branch['id'], block)
                            except (TimeoutError, EOFError, OSError) as failure:
                                reply = f'{type(failure).__name__}: {failure}'
                            replies.append(reply)
                            event('offer', cycle=label, parent=branch['parent'], block=branch['id'], reply=reply)
                            if reply == 'accepted':
                                break
                            time.sleep(0.25)
                        observed_after = counts(receiver)
                        if replies[0] != 'rejected':
                            raise AssertionError(f'initial omitted-parent offer did not reject: {replies[0]}')
                        if (observed_before['omitted_trees'] - observed_after['omitted_trees'] != 31 or
                            observed_before['omitted_bodies'] - observed_after['omitted_bodies'] != 31):
                            raise AssertionError('live repair did not restore the planned 31 trees and bodies')
                        if observed_after['tip'] != initial['tip']:
                            raise AssertionError('losing repair changed selected tip')
                        repairs.append({'parent_height': branch['height'], 'ancestor_height': branch['height']-31,
                                        'parent': branch['parent'], 'accepted_id': branch['id'],
                                        'seconds': time.monotonic()-started, 'replies': replies,
                                        'before': observed_before, 'after': observed_after})
                        probes.phase = f'idle-after-{index+1}'
                        time.sleep(3)
                    probes.phase = 'final-idle'
                    time.sleep(5)
                finally:
                    observations = probes.finish()
            elapsed = time.monotonic()-cycle_started
            reopened = njson(receiver, *startup, 'info')
            if reopened['tip'] != initial['tip'] or reopened['stored_blocks'] != height + 3*(cycle+1):
                raise AssertionError('reopened receiver does not match accepted losing history')
            live_state = compare_before_reindex(receiver, source, startup, height + 3*(cycle+1))
            record = {'height': height, 'cycle': cycle+1, 'seconds': elapsed,
                      'history_prune': history, 'tree_prune': trees, 'before': before,
                      'repairs': repairs, 'reopened': reopened,
                      'verified_live_state_before_reindex': live_state, **observations}
            RESULT['cycles'].append(record)
            peaks.append(record['peak_rss_bytes'])
            if observations['probe_failures']:
                RESULT['failures'].append(f'{label}: {len(observations["probe_failures"])} probe gate failures')
            if record['peak_rss_bytes'] > 512*1024*1024:
                RESULT['failures'].append(f'{label}: receiver peak RSS exceeds 512 MiB')
            if elapsed > 120:
                RESULT['failures'].append(f'{label}: cycle exceeded 120 seconds')
            event('cycle_complete', cycle=label, seconds=elapsed, peak_rss_bytes=record['peak_rss_bytes'],
                  max_probe_seconds=record['max_probe_seconds'])
            (LOGS / 'partial-result.json').write_text(json.dumps(RESULT, indent=2))
    if peaks[1] > peaks[0] + 32*1024*1024:
        RESULT['failures'].append(f'height-{height}: second-cycle peak RSS grows by more than 32 MiB')
    recovery = json.loads(command(ARCHIVE, 'restore-omissions', 'regtest', archive, receiver,
                                  reference['commitment'], '--reindex'))
    verified = njson(receiver, 'verify')
    restored_anchor = node(receiver, 'restart-anchor')
    restored_archive = base / 'restored.archive'
    exported = json.loads(command(ARCHIVE, 'export', 'regtest', receiver, restored_archive))
    expected_sha = hashlib.sha256(archive.read_bytes()).hexdigest()
    actual_sha = hashlib.sha256(restored_archive.read_bytes()).hexdigest()
    if (expected_sha != actual_sha or restored_anchor != reference_anchor or
        verified['tip'] != initial['tip'] or exported != reference):
        raise AssertionError('full restoration/reindex differs from reference history')
    result = {'height': height, 'reference': reference, 'restore': recovery, 'verified': verified,
              'reference_anchor': reference_anchor, 'restored_anchor': restored_anchor,
              'reference_archive_sha256': expected_sha, 'restored_archive_sha256': actual_sha,
              'receiver_counts_after_full_reindex': counts(receiver),
              'peak_rss_bytes_by_cycle': peaks}
    RESULT['sizes'].append(result)
    event('size_complete', height=height, archive_sha256=actual_sha)


def main():
    shutil.copy2(INPUTS / 'PLAN.md', LOGS / 'PLAN.md')
    shutil.copy2(INPUTS / 'REVIEW_NOTES.md', LOGS / 'REVIEW_NOTES.md')
    shutil.copy2(Path(__file__), LOGS / 'qualify_branch_recovery.py')
    RESULT['platform'] = {key: value for key, value in platform.uname()._asdict().items()
                          if key != 'node'}
    RESULT['loadavg_start'] = os.getloadavg()
    RESULT['cpu_count'] = os.cpu_count()
    RESULT['cpuinfo_model'] = next((line.split(':', 1)[1].strip()
                                    for line in Path('/proc/cpuinfo').read_text().splitlines()
                                    if line.startswith('model name')), 'unknown')
    RESULT['binaries'] = {str(path): {'sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                                     'bytes': path.stat().st_size}
                          for path in (CORE, ARCHIVE)}
    RESULT['harness_sha256'] = hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    RESULT['version'] = command(CORE, '--version')
    RESULT['cmake_build_type'] = [line for line in (BUILD / 'CMakeCache.txt').read_text().splitlines()
                                  if line.startswith(('CMAKE_BUILD_TYPE:', 'CMAKE_CXX_COMPILER:'))]
    event('trial_start', workdir=str(ROOT), criteria=RESULT['criteria'], plan_sha256=RESULT['plan_sha256'])
    print(json.dumps({'workdir': str(ROOT), 'plan_sha256': RESULT['plan_sha256']}), flush=True)
    for height in (256, 1024):
        run_size(height)
    RESULT['completed'] = True


try:
    main()
except BaseException as failure:
    RESULT['completed'] = False
    RESULT['exception'] = f'{type(failure).__name__}: {failure}'
    RESULT['traceback'] = traceback.format_exc()
    RESULT['failures'].append(RESULT['exception'])
    event('trial_failure', error=RESULT['exception'])
finally:
    for process in list(ACTIVE):
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=5)
    RESULT['elapsed_seconds'] = time.monotonic()-START
    RESULT['finished_utc'] = datetime.now(timezone.utc).isoformat()
    RESULT['loadavg_end'] = os.getloadavg()
    if RESULT['elapsed_seconds'] > RESULT['criteria']['whole_trial_seconds']:
        RESULT['failures'].append('whole diagnostic exceeded the frozen twenty-minute bound')
    RESULT['passed'] = bool(RESULT.get('completed')) and not RESULT['failures']
    EVENTS.close()
    (LOGS / 'result.json').write_text(json.dumps(RESULT, indent=2))
    destination = OUT / ROOT.name
    shutil.copytree(LOGS, destination)
    RESULT['elapsed_seconds'] = time.monotonic()-START
    RESULT['finished_utc'] = datetime.now(timezone.utc).isoformat()
    elapsed_failure = 'whole diagnostic exceeded the frozen twenty-minute bound'
    if RESULT['elapsed_seconds'] > RESULT['criteria']['whole_trial_seconds'] and elapsed_failure not in RESULT['failures']:
        RESULT['failures'].append(elapsed_failure)
    RESULT['passed'] = bool(RESULT.get('completed')) and not RESULT['failures']
    (LOGS / 'result.json').write_text(json.dumps(RESULT, indent=2))
    (destination / 'result.json').write_text(json.dumps(RESULT, indent=2))
    print(json.dumps({'passed': RESULT['passed'], 'completed': RESULT.get('completed'),
                      'elapsed_seconds': RESULT['elapsed_seconds'], 'failures': RESULT['failures'],
                      'evidence': str(destination), 'workdir': str(ROOT)}), flush=True)

sys.exit(0 if RESULT['passed'] else 1)
