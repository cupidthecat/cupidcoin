#!/usr/bin/env python3
"""Sustained, disposable regtest qualification of live signed history recovery."""
from contextlib import closing, contextmanager
import argparse
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import signal
import socket
import sqlite3
import stat
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import traceback

BUILD = Path('.')
CORE, ARCHIVE = BUILD / 'cupidcoin', BUILD / 'cupidcoin-history'
INPUTS = Path(__file__).resolve().parent
OUT = None
WORK_ROOT = Path(tempfile.gettempdir())
EXPECTED_BINARIES = {
    'cupidcoin': 'ea1ae705cfb3677d851359844f21e2f3e2fdd4673c61ccd5b80879832c1e8924',
    'cupidcoin-history': 'c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69',
}
NETWORK = struct.pack('<I', 0x43555052)
WIRE_TAG = b'CupidCoin/wire/v1'
PASSWORD = os.urandom(24).hex() + '\n'
MAX_TOTAL, MAX_SETUP = 2700, 900
MAX_RSS, MAX_DISK = 512 * 1024 * 1024, 4 * 1024 ** 3
WINDOW_SECONDS, BATCH_INTERVAL, BATCHES, BLOCKS_PER_BATCH = 300, 15, 20, 64
LOCK = threading.Lock()
ACTIVE_LOCK = threading.Lock()
ABORT = threading.Event()
WATCHDOG_DONE = threading.Event()
WATCHDOG_THREAD = None
OPERATION_BOUND = None
ACTIVE = []
COMMAND_COUNT = 0
PAYMENT_COUNT = 0
ROOT = LOGS = EVENTS = ENV = START = DEADLINE = None
RESULT = {
    'attempt': 1,
    'configuration': 'attested-release-funded-a-to-b',
    'build_configuration': 'Release',
    'previous_attempt': str(INPUTS.parent.parent / 'attempt-2/result.json.gz'),
    'previous_debug_controls': {
        'harness_sha256':'f1edbb33ac41c8f5c7fae9e9ac7abd16b3654676c71513e76c694a84728f6eaf',
        'supervisor_sha256':'d403b11ed1689776079cd49bf30cb0257fb81d7bc9cfc1fa18eb41868875d68e',
        'plan_sha256':'17d7d8ee381fdcde1c50554c68a150a1561d673f56293e0c0fa176af35898f85',
    },
    'fixture_change': 'Only active windows use wallet A to pay B; setup, mining reward owner B, transaction counts and every diagnostic limit are unchanged.',
    'active_payment_budget_atoms': 6000060000,
    'funding_review': {
        'path':str(INPUTS.parent.parent / 'attempt-2/funding-review-independent.json'),
        'sha256':'9cc4081ba4df9491343b33312826d839ac48f91c41221793f694ed1784e8330e',
        'original_sha256':'a3abdfe397026bd28360c190080c9858bc1bcdf8aa55f04069979122d5a0712b',
        'initial_wallet_a_mature_atoms':1491684021013,
    },
    'implementation': '4d3ed9ecc194ddd6a1c82a69c311ee5115038c70',
    'equivalent_debug_implementation': '3cf29bc06e1158c141eae8ae3cc827ce6578c298',
    'candidate': '4d3ed9ecc194ddd6a1c82a69c311ee5115038c70',
    'criteria': {'probe_seconds': 2.0, 'probe_timeout_seconds': 5,
                 'initial_recovery_seconds': 300, 'cold_repair_seconds': 180,
                 'batch_convergence_seconds': 60, 'minimum_window_seconds': 300,
                 'maximum_window_seconds': 450, 'stop_seconds': 10,
                 'max_process_rss_bytes': MAX_RSS, 'max_disposable_bytes': MAX_DISK,
                 'preparation_seconds': MAX_SETUP, 'whole_trial_seconds': MAX_TOTAL},
    'cycles': [], 'failures': [], 'signed_batches': [], 'preparation_complete': False,
}


def utc():
    return datetime.now(timezone.utc).isoformat()


def event(kind, **data):
    item = {'t': time.monotonic() - START, 'utc': utc(), 'kind': kind, **data}
    with LOCK:
        EVENTS.write(json.dumps(item, sort_keys=True) + '\n')
    return item


def fail(message):
    with LOCK:
        if message not in RESULT['failures']:
            RESULT['failures'].append(message)
    ABORT.set()


def remaining(cap=300):
    if ABORT.is_set():
        raise RuntimeError('diagnostic aborted; see retained failures')
    limit = DEADLINE
    bound = OPERATION_BOUND
    if bound is not None:
        limit = min(limit,bound[1])
    value = limit - time.monotonic()
    if value <= 0:
        raise TimeoutError(f'diagnostic deadline reached: {bound[0] if bound else "whole trial"}')
    return min(cap, value)


def begin_operation(name, seconds):
    global OPERATION_BOUND
    if OPERATION_BOUND is not None:
        raise RuntimeError('nested operation deadline')
    OPERATION_BOUND = (name,time.monotonic()+remaining(seconds))
    return OPERATION_BOUND[1]


def finish_operation(name):
    global OPERATION_BOUND
    bound = OPERATION_BOUND
    if bound is None or bound[0] != name:
        raise RuntimeError('operation deadline ownership differs')
    if time.monotonic() > bound[1]:
        raise TimeoutError(f'{name}: complete operation exceeded its frozen bound')
    OPERATION_BOUND = None


def pause(seconds):
    if seconds > 0 and ABORT.wait(min(seconds, remaining(seconds))):
        raise RuntimeError('diagnostic aborted during wait')


def register(process):
    with ACTIVE_LOCK:
        ACTIVE.append(process)


def unregister(process):
    with ACTIVE_LOCK:
        if process in ACTIVE:
            ACTIVE.remove(process)


def disk_bytes():
    total = 0
    for current, _, files in os.walk(ROOT):
        for name in files:
            try:
                entry = Path(current, name).stat()
                if stat.S_ISREG(entry.st_mode):
                    total += entry.st_size
            except FileNotFoundError:
                pass
    return total


def check_process_memory(process):
    if process.poll() is not None:
        return
    try:
        raw_status = Path(f'/proc/{process.pid}/status').read_text()
    except FileNotFoundError:
        raw_status = None
    memory = {line.split(':',1)[0]:int(line.split()[1])*1024
              for line in (raw_status or '').splitlines()
              if line.startswith(('VmRSS:','VmHWM:'))}
    # A partial observation can still establish a limit violation.
    if memory and max(memory.values()) > MAX_RSS:
        event('process_memory_limit',pid=process.pid,status=raw_status,memory=memory)
        raise RuntimeError(f'watchdog: process {process.pid} exceeds 512 MiB RSS/high-water')
    if {'VmRSS','VmHWM'}.issubset(memory):
        return
    began = time.monotonic()
    event('process_memory_missing',pid=process.pid,status=raw_status,
          memory=memory,returncode=process.returncode)
    # poll() may return None while another thread owns Python's waitpid lock,
    # including after the child released its address space. Confirm the exit
    # with a bounded public wait; never accept missing statistics for a child
    # that remains running.
    try:
        returncode = process.wait(timeout=0.1)
    except subprocess.TimeoutExpired:
        try:
            second_status = Path(f'/proc/{process.pid}/status').read_text()
        except FileNotFoundError:
            second_status = None
        event('process_memory_unresolved',pid=process.pid,status=second_status,
              seconds=time.monotonic()-began,returncode=process.returncode)
        raise RuntimeError(f'watchdog: process {process.pid} lacks memory statistics and did not exit within 0.1 seconds')
    event('process_memory_exit_resolved',pid=process.pid,returncode=returncode,
          seconds=time.monotonic()-began)


def watchdog():
    try:
        while not WATCHDOG_DONE.wait(1):
            elapsed = time.monotonic() - START
            if elapsed > MAX_TOTAL:
                raise TimeoutError('watchdog: whole diagnostic time bound')
            if not RESULT['preparation_complete'] and elapsed > MAX_SETUP:
                raise TimeoutError('watchdog: preparation time bound')
            bound = OPERATION_BOUND
            if bound is not None and time.monotonic() > bound[1]:
                raise TimeoutError(f'watchdog: {bound[0]} exceeded its complete-operation deadline')
            with ACTIVE_LOCK:
                observed_processes = list(ACTIVE)
            for process in observed_processes:
                check_process_memory(process)
            if int(elapsed) % 10 == 0:
                total = disk_bytes()
                event('disposable_bytes', bytes=total)
                if total > MAX_DISK:
                    raise RuntimeError('watchdog: disposable files exceed 4 GiB')
    except BaseException as error:
        fail(f'{type(error).__name__}: {error}')
        event('watchdog_failure', error=str(error))
        with ACTIVE_LOCK:
            processes = list(ACTIVE)
        for process in processes:
            if process.poll() is None:
                process.terminate()


def command(binary, *args, timeout=300, stdin=None):
    global COMMAND_COUNT
    remaining()
    COMMAND_COUNT += 1
    label = f'command-{COMMAND_COUNT:05d}'
    argv = [str(binary), *map(str, args)]
    began = time.monotonic()
    event('command_start', label=label, argv=argv)
    process = subprocess.Popen(argv, stdin=subprocess.PIPE if stdin is not None else subprocess.DEVNULL,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=ENV)
    register(process)
    event('command_spawn',label=label,pid=process.pid)
    try:
        try:
            output, errors = process.communicate(input=stdin, timeout=remaining(timeout))
        except subprocess.TimeoutExpired:
            process.kill()
            output, errors = process.communicate(timeout=5)
            (LOGS / f'{label}.stdout').write_text(output)
            (LOGS / f'{label}.stderr').write_text(errors)
            event('command_timeout', label=label, pid=process.pid, seconds=time.monotonic()-began)
            raise
        (LOGS / f'{label}.stdout').write_text(output)
        (LOGS / f'{label}.stderr').write_text(errors)
        event('command_end', label=label, seconds=time.monotonic()-began,
              returncode=process.returncode, pid=process.pid)
        if process.returncode:
            raise RuntimeError(f'{label} exit {process.returncode}: {errors.strip()}')
        return output.strip()
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                residual_out,residual_err = process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                residual_out,residual_err = process.communicate(timeout=5)
            for suffix,value in (('stdout',residual_out),('stderr',residual_err)):
                path = LOGS/f'{label}.{suffix}'
                if not path.exists():
                    path.write_text(value)
            event('command_cancelled',label=label,pid=process.pid,returncode=process.returncode)
        unregister(process)


def node(directory, *args, **kwargs):
    return command(CORE, '--network', 'regtest', '--datadir', directory, *args, **kwargs)


def njson(directory, *args, **kwargs):
    return json.loads(node(directory, *args, **kwargs))


def sql(directory, query, params=()):
    with closing(sqlite3.connect((directory / 'chainstate.sqlite').as_uri() + '?mode=ro',
                                 uri=True, timeout=5)) as db:
        return db.execute(query, params).fetchall()


def counts(directory):
    return {'blocks': sql(directory, 'SELECT count(*) FROM blocks')[0][0],
            'omitted_bodies': sql(directory, 'SELECT count(*) FROM block_bodies WHERE body IS NULL')[0][0],
            'omitted_trees': (sql(directory, 'SELECT count(*) FROM branch_omissions')[0][0]
                              if sql(directory, "SELECT 1 FROM sqlite_schema WHERE name='branch_omissions'") else 0),
            'branch_nodes': sql(directory, 'SELECT count(*) FROM branch_nodes')[0][0],
            'coins': sql(directory, 'SELECT count(*) FROM coins')[0][0],
            'transaction_ids': sql(directory, 'SELECT count(*) FROM transaction_ids')[0][0],
            'tip': sql(directory, "SELECT hex(value) FROM metadata WHERE key='tip'")[0][0].lower()}


def endpoint():
    with socket.socket() as reserved:
        reserved.bind(('127.0.0.1', 0))
        return f'127.0.0.1:{reserved.getsockname()[1]}'


@contextmanager
def service(directory, label, startup=(), peer=None, rpc=False, reward=None, listen=None):
    listen = listen or endpoint()
    argv = [str(CORE), '--network', 'regtest', '--datadir', str(directory), *startup,
            'run', '--listen', listen]
    if peer:
        argv += ['--connect', peer, '--max-outbound', '2', '--refresh-ms', '100',
                 '--retry-initial-ms', '100', '--retry-max-ms', '500']
    if rpc:
        argv += ['--local-rpc']
    if reward:
        argv += ['--mine-to', reward]
    out_path, err_path = LOGS / f'{label}.stdout', LOGS / f'{label}.stderr'
    with out_path.open('x') as output, err_path.open('x') as errors:
        process = subprocess.Popen(argv, stdout=output, stderr=errors, text=True, env=ENV)
        register(process)
        event('service_start', label=label, argv=argv, pid=process.pid, endpoint=listen)
        ready_until = time.monotonic() + remaining(180)
        try:
            while True:
                remaining()
                if process.poll() is not None:
                    raise RuntimeError(f'{label} exited before readiness: {err_path.read_text()}')
                if out_path.stat().st_size:
                    first = out_path.read_text().splitlines()[0]
                    if not first.startswith('Running regtest peer service'):
                        raise RuntimeError(f'{label}: unexpected readiness record {first}')
                    break
                if time.monotonic() >= ready_until:
                    raise TimeoutError(f'{label}: readiness timeout')
                pause(0.05)
            event('service_ready', label=label, pid=process.pid)
            yield listen, process
        finally:
            stopped = time.monotonic()
            if process.poll() is None:
                process.send_signal(signal.SIGTERM)
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
                    fail(f'{label}: exceeded ten-second clean stop')
            unregister(process)
            event('service_stop', label=label, seconds=time.monotonic()-stopped,
                  returncode=process.returncode)
            if process.returncode:
                raise RuntimeError(f'{label} service exit {process.returncode}: {err_path.read_text()}')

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


def header_probe(endpoint, genesis, expected):
    host, port = endpoint.split(':')
    deadline = time.monotonic() + 5
    with socket.create_connection((host, int(port)), timeout=5) as sock:
        handshake(sock, genesis, deadline)
        locator = struct.pack('<I', 1) + bytes.fromhex(genesis)
        send(sock, frame(2, locator), deadline)
        if response(sock, deadline) != (7, expected):
            raise AssertionError('immutable common sixteen-header page differs')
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



def check_reported_tip(reference, info, old_tip=None):
    tip, height = info['tip'], info['tip_height']
    if old_tip is not None and tip == old_tip and height == 3000:
        return
    with closing(sqlite3.connect((reference / 'chainstate.sqlite').as_uri() + '?mode=ro',
                                 uri=True, timeout=5)) as db:
        db.execute('BEGIN')
        cursor = db.execute("SELECT value FROM metadata WHERE key='tip'").fetchone()[0]
        while True:
            row = db.execute('SELECT header FROM block_metadata WHERE id=?', (cursor,)).fetchone()
            if row is None:
                raise AssertionError('reference selected ancestor is unavailable')
            header = row[0]
            selected_height = struct.unpack_from('<Q', header, 116)[0]
            if selected_height <= height:
                if selected_height != height or cursor.hex() != tip:
                    raise AssertionError('RPC tip/height differs from reference selected ancestry')
                return
            cursor = header[8:56]


class Probes:
    def __init__(self, process, directory, peer, reference, genesis, header_page, label, old_tip=None):
        self.process, self.directory, self.peer = process, directory, peer
        self.reference, self.genesis, self.header_page = reference, genesis, header_page
        self.label, self.old_tip = label, old_tip
        self.source_process = None
        self.phase = 'baseline'
        self.stop = threading.Event()
        self.records, self.samples, self.errors = [], [], []
        self.required_phases = {'baseline', 'final-idle'}
        self.threads = [threading.Thread(target=self.guard, args=(kind, self.probe, kind), daemon=True)
                        for kind in ('rpc', 'headers')]
        self.threads.append(threading.Thread(target=self.guard, args=('resource', self.sample), daemon=True))

    def guard(self, name, function, *args):
        try:
            function(*args)
        except BaseException as error:
            message = {'monitor': name, 'error': f'{type(error).__name__}: {error}'}
            self.errors.append(message)
            fail(f'{self.label}: {name} monitor failed: {error}')
            event('monitor_failure', cycle=self.label, **message)
            self.stop.set()

    def start(self):
        for thread in self.threads:
            thread.start()

    def mark(self, phase, required=False):
        self.phase = phase
        if required:
            self.required_phases.add(phase)
        event('phase', cycle=self.label, phase=phase)

    def probe(self, kind):
        while not self.stop.is_set():
            began, phase, observed = time.monotonic(), self.phase, None
            request_finished = None
            error = None
            try:
                if kind == 'headers':
                    header_probe(self.peer, self.genesis, self.header_page)
                    request_finished = time.monotonic()
                else:
                    result = subprocess.run([str(CORE), '--network', 'regtest', '--datadir',
                                             str(self.directory), 'rpc-info'],
                                            capture_output=True, text=True, timeout=5, env=ENV)
                    request_finished = time.monotonic()
                    if result.returncode:
                        raise RuntimeError(result.stderr.strip())
                    observed = json.loads(result.stdout)
                    old = self.old_tip if phase in ('baseline', 'initial-winning-recovery') else None
                    check_reported_tip(self.reference, observed, old)
            except Exception as failure:
                error = f'{type(failure).__name__}: {failure}'
            record = event('probe', cycle=self.label, phase=phase, probe=kind,
                           started=began-START, seconds=time.monotonic()-began,
                           request_seconds=(request_finished-began if request_finished is not None else None),
                           validation_seconds=(time.monotonic()-request_finished if request_finished is not None else None),
                           observed=observed, error=error)
            self.records.append(record)
            self.stop.wait(0.05 if kind == 'rpc' else 0.10)

    def sample(self):
        while not self.stop.is_set():
            if self.process.poll() is not None:
                raise RuntimeError('receiver exited during monitoring')
            observed = process_sample(self.process, self.directory)
            if max(observed['VmRSS'],observed['VmHWM']) > MAX_RSS:
                raise RuntimeError('receiver exceeds 512 MiB RSS/high-water')
            source = None
            if self.source_process is not None:
                if self.source_process.poll() is not None:
                    raise RuntimeError('reference exited during monitoring')
                source = process_sample(self.source_process, self.reference)
                if max(source['VmRSS'],source['VmHWM']) > MAX_RSS:
                    raise RuntimeError('reference exceeds 512 MiB RSS/high-water')
            record = event('resource', cycle=self.label, phase=self.phase, source=source, **observed)
            self.samples.append(record)
            self.stop.wait(0.10)

    def coverage(self, phase):
        if not any(s['phase'] == phase for s in self.samples):
            raise RuntimeError(f'{self.label}: no resource coverage in {phase}')
        for kind in ('rpc', 'headers'):
            if not any(r['phase'] == phase and r['probe'] == kind for r in self.records):
                raise RuntimeError(f'{self.label}: no {kind} coverage in {phase}')

    def stop_and_join(self):
        self.stop.set()
        for thread in self.threads:
            # Preserve every in-flight record before the event stream closes.
            # The independent supervisor bounds a stalled join on any exit path.
            if thread.ident is not None:
                thread.join()

    def finish(self):
        self.stop_and_join()
        if self.errors:
            raise RuntimeError(f'evidence monitor errors: {self.errors}')
        if self.process.poll() is not None:
            raise RuntimeError('receiver exited before monitoring finished')
        for phase in sorted(self.required_phases):
            self.coverage(phase)
        sources = [s['source'] for s in self.samples if s['source'] is not None]
        if not sources:
            raise RuntimeError('reference resource observations are missing')
        failures = [r for r in self.records if r['error'] or r['seconds'] > 2]
        if failures:
            RESULT['failures'].append(f'{self.label}: {len(failures)} probe diagnostic failures')
        steady = [s for s in self.samples if s['phase'].startswith('steady-')]
        if not steady:
            raise RuntimeError('steady resource observations are missing')
        quarter = max(1, len(steady)//4)
        def steady_group(group):
            return {'samples': len(group), 'first_t': group[0]['t'], 'last_t': group[-1]['t'],
                    'median_rss_bytes': statistics.median(s['VmRSS'] for s in group),
                    'max_rss_bytes': max(s['VmRSS'] for s in group),
                    'first_io': group[0]['io'], 'last_io': group[-1]['io']}
        return {
            'probe_counts': {k: sum(r['probe'] == k for r in self.records) for k in ('rpc', 'headers')},
            'max_probe_seconds': {k: max(r['seconds'] for r in self.records if r['probe'] == k)
                                  for k in ('rpc', 'headers')},
            'probe_failures': failures, 'monitor_errors': self.errors,
            'resource_samples': len(self.samples), 'source_resource_samples': len(sources),
            'peak_rss_bytes': max(s['VmHWM'] for s in self.samples),
            'source_peak_rss_bytes': max(s['VmHWM'] for s in sources),
            'peak_named_directory_bytes': max(s['named_directory_bytes'] for s in self.samples),
            'peak_open_unlinked_regular_bytes': max(s['open_unlinked_regular_bytes'] for s in self.samples),
            'max_sampling_gap_seconds': max(b['t']-a['t'] for a,b in zip(self.samples,self.samples[1:])),
            'required_phases': sorted(self.required_phases),
            'steady_first_quarter': steady_group(steady[:quarter]),
            'steady_last_quarter': steady_group(steady[-quarter:]),
        }


def signed_batch(directory, wallet, owner, recipient, count, label):
    global PAYMENT_COUNT
    PAYMENT_COUNT += 1
    request = ROOT / 'transactions' / f'{PAYMENT_COUNT:05d}.request'
    signed = request.with_suffix('.tx')
    before = njson(directory, 'rpc-info')
    txid = node(directory, 'rpc-prepare-payment', owner, recipient, '1', '0.00001', request)
    signed_id = node(wallet, '--passphrase-fd', '0', 'sign-payment', request, txid,
                     recipient, '1', '0.00001', signed, stdin=PASSWORD, timeout=90)
    if signed_id != txid or node(directory, 'rpc-submit', signed, txid) != txid:
        raise AssertionError('signed payment identity differs')
    rows = [json.loads(row) for row in node(directory, 'mine-worker', count, timeout=120).splitlines()]
    if (len(rows) != count or rows[-1]['height'] != before['tip_height'] + count or
        any(row['height'] != before['tip_height'] + i + 1 for i,row in enumerate(rows))):
        raise AssertionError('mining worker did not advance by the exact batch')
    confirmed = njson(directory, 'rpc-transaction-status', txid)
    info = njson(directory, 'rpc-info')
    if confirmed['status'] != 'confirmed' or info['tip'] != rows[-1]['block']:
        raise AssertionError('new signed payment did not confirm in the mined batch')
    result = {'label': label, 'txid': txid, 'signature_file_sha256': hashlib.sha256(signed.read_bytes()).hexdigest(),
              'signed_bytes': signed.stat().st_size, 'blocks': count,
              'before': before, 'after': info, 'confirmed': confirmed}
    RESULT['signed_batches'].append(result)
    event('signed_batch', **result)
    return info


def grow_setup(directory, target, wallet, owner, recipient, reward, label):
    current = njson(directory, 'info')['height']
    with service(directory, label, rpc=True, reward=reward):
        while current < target:
            result = signed_batch(directory, wallet, owner, recipient,
                                  min(16, target-current), f'{label}-{current}')
            current = result['tip_height']
    if current != target:
        raise AssertionError('setup height differs')


def migrate(directory):
    for operation in ('enable-branch-state', 'enable-block-metadata',
                      'separate-block-bodies', 'enable-undo-omissions'):
        njson(directory, operation)


def synchronize(directory, peer, expected_added, expected_height):
    result = njson(directory, 'sync', peer, '--stage-losing-forks', '--max-blocks', '10000',
                   '--max-bytes', '134217728', '--max-time-ms', '120000', timeout=300)
    if result['new_blocks'] != expected_added or result['height'] != expected_height or result['stop'] != 'complete':
        raise AssertionError(f'setup synchronization differs: {result}')
    return result


def prepare():
    reference, branch, receiver = ROOT / 'reference', ROOT / 'competing', ROOT / 'receiver'
    wallets = [ROOT / 'wallet-a', ROOT / 'wallet-b']
    owners = [node(wallet, '--passphrase-fd', '0', 'init', stdin=PASSWORD*2, timeout=90) for wallet in wallets]
    njson(reference, 'mine', 100, owners[0])
    prefixes = {}
    for height in (2175, 2303, 2431, 2490):
        grow_setup(reference, height, wallets[0], owners[0], owners[0], owners[0], f'setup-common-{height}')
        snapshot = ROOT / f'prefix-{height}'
        shutil.copytree(reference, snapshot)
        prefixes[height] = snapshot
    shutil.copytree(prefixes[2490], branch)
    grow_setup(reference, 3000, wallets[0], owners[0], owners[0], owners[0], 'setup-selected')
    old = njson(reference, 'info')
    prefixes[3000] = ROOT / 'prefix-old-selected-3000'
    shutil.copytree(reference, prefixes[3000])
    grow_setup(branch, 2690, wallets[0], owners[0], owners[1], owners[1], 'setup-losing')
    with service(branch, 'setup-losing-provider') as (peer, _):
        synchronize(reference, peer, 200, 3000)
    migrate(reference)
    initial = njson(reference, 'verify')
    if initial['stored_blocks'] != 3200 or initial['tip'] != old['tip']:
        raise AssertionError('initial signed fork fixture differs')
    shutil.copytree(reference, receiver)
    grow_setup(branch, 3001, wallets[0], owners[0], owners[1], owners[1], 'setup-winner')
    with service(branch, 'setup-winning-provider') as (peer, _):
        synchronize(reference, peer, 311, 3001)
    complete = njson(reference, 'verify')
    if complete['stored_blocks'] != 3511 or complete['height'] != 3001:
        raise AssertionError('complete reference does not contain the exact winning fork')
    header_rows = sql(reference, 'SELECT header FROM block_metadata WHERE arrival BETWEEN 1 AND 16 ORDER BY arrival')
    if len(header_rows) != 16:
        raise AssertionError('common header page missing')
    genesis = header_rows[0][0][8:56].hex()
    header_page = bytes.fromhex(genesis) + b'\x01' + struct.pack('<I',16) + b''.join(row[0] for row in header_rows)
    RESULT['fixture'] = {'initial': initial, 'winner': complete, 'genesis': genesis,
                         'common_height': 2490, 'disconnect': 510, 'connect': 511,
                         'setup_signed_batches': len(RESULT['signed_batches'])}
    return reference, receiver, prefixes, wallets, owners, initial, genesis, header_page


def row_digest(rows):
    canonical = [[value.hex() if isinstance(value, bytes) else value for value in row] for row in rows]
    return hashlib.sha256(json.dumps(canonical, separators=(',', ':')).encode()).hexdigest()


def compare_live(receiver, reference, label):
    checks = {}
    for name, query in (
            ('accepted_records', 'SELECT arrival,id,body_hash,work,state_hash FROM blocks ORDER BY arrival'),
            ('metadata', 'SELECT id,header,body_hash FROM block_metadata ORDER BY arrival'),
            ('branch_roots', 'SELECT block_id,root FROM branch_roots ORDER BY block_id'),
            ('selected_coins', 'SELECT * FROM coins ORDER BY outpoint'),
            ('selected_history', 'SELECT id FROM transaction_ids ORDER BY id'),
            ('selected_tip', "SELECT value FROM metadata WHERE key='tip'")):
        actual, expected = sql(receiver, query), sql(reference, query)
        if actual != expected:
            raise AssertionError(f'{label}: live {name} differs from full reference')
        checks[name] = {'rows': len(actual), 'sha256': row_digest(actual)}
    for name, query in (
            ('retained_bodies', 'SELECT arrival,body FROM block_bodies WHERE body IS NOT NULL ORDER BY arrival'),
            ('retained_undo', 'SELECT arrival,undo FROM blocks ORDER BY arrival')):
        actual = sql(receiver, query)
        if name == 'retained_undo':
            actual = [row for row in actual if not row[1].startswith(b'UND1')]
        expected = dict(sql(reference, query))
        if any(expected.get(arrival) != value for arrival,value in actual):
            raise AssertionError(f'{label}: live {name} differs')
        checks[name] = {'rows': len(actual), 'sha256': row_digest(actual)}
    event('live_state_verified', cycle=label, checks=checks)
    return checks


def compare_trees(receiver, reference, startup, label):
    report = njson(receiver, *startup, 'collect-branch-garbage')
    actual = sql(receiver, 'SELECT hash,node FROM branch_nodes ORDER BY hash')
    expected = dict(sql(reference, 'SELECT hash,node FROM branch_nodes'))
    if not actual or any(expected.get(key) != value for key,value in actual):
        raise AssertionError('authenticated tree rows differ from complete reference')
    result = {'authenticated_collection': report,
              'materialized_nodes': {'rows':len(actual), 'sha256':row_digest(actual)}}
    event('retained_trees_verified', cycle=label, **result)
    return result


def omitted_ids(directory):
    return {row[0].hex() for row in sql(directory,
        'SELECT b.id FROM blocks b JOIN block_bodies d ON d.arrival=b.arrival WHERE d.body IS NULL')}


def restored_bodies(receiver, reference, before, label, require_signed=False):
    restored = []
    source = dict(sql(reference, 'SELECT b.id,d.body FROM blocks b JOIN block_bodies d ON d.arrival=b.arrival'))
    for block_id, body in sql(receiver,
            'SELECT b.id,d.body FROM blocks b JOIN block_bodies d ON d.arrival=b.arrival WHERE d.body IS NOT NULL'):
        if block_id.hex() in before:
            if source.get(block_id) != body:
                raise AssertionError('restored body differs from the complete reference')
            restored.append({'id':block_id.hex(), 'bytes':len(body),
                             'sha256':hashlib.sha256(body).hexdigest(),
                             'transactions':struct.unpack_from('<I',body,132)[0]})
    if not restored or (require_signed and not any(row['transactions'] > 1 for row in restored)):
        raise AssertionError(f'{label}: missing required live body/signature recovery')
    event('known_body_retrieval_verified', phase=label, restored=restored,
          bytes=sum(row['bytes'] for row in restored))
    return {'count':len(restored), 'signed_blocks':sum(row['transactions']>1 for row in restored),
            'bytes':sum(row['bytes'] for row in restored), 'records':restored}


def wait_tip(receiver, tip, deadline, label):
    while True:
        left = deadline-time.monotonic()
        if left <= 0:
            raise TimeoutError(f'{label}: complete convergence deadline reached')
        current = njson(receiver, 'rpc-info', timeout=min(5,left))
        if time.monotonic() > deadline:
            raise TimeoutError(f'{label}: successful reply arrived after the convergence deadline')
        if current['tip'] == tip:
            event('converged', phase=label, info=current)
            return current
        pause(min(0.10,max(0,deadline-time.monotonic())))


def side_block(prefix, cycle, ordinal):
    scratch = ROOT / f'side-work-{cycle}-{ordinal}'
    shutil.copytree(prefix, scratch)
    commitment = hashlib.sha3_384(f'extended/{cycle}/{ordinal}'.encode()).hexdigest()
    reward = node(ROOT / 'unused', 'owner-address', commitment)
    info = njson(scratch, 'mine', 1, reward, timeout=180)
    destination = ROOT / 'side-blocks' / f'{cycle}-{ordinal}.block'
    node(scratch, 'export-block', info['tip'], destination)
    body = destination.read_bytes()
    header = body[:132]
    result = {'id':info['tip'], 'parent':header[8:56].hex(),
              'parent_height':info['height']-1, 'file':destination, 'body':body}
    shutil.rmtree(scratch)
    return result


def cold_repair(receiver, reference, receiver_peer, source_peer, genesis, branch, probes, label):
    parent = bytes.fromhex(branch['parent'])
    if not sql(receiver, 'SELECT 1 FROM branch_omissions WHERE block_id=?', (parent,)):
        raise AssertionError('cold repair parent was not explicitly omitted')
    before, before_ids = counts(receiver), omitted_ids(receiver)
    phase = f'cold-parent-{label}'
    probes.mark(phase, required=True)
    started = time.monotonic()
    repair_deadline = begin_operation(phase,180)
    if offer(source_peer, genesis, branch['id'], branch['body']) != 'accepted':
        raise AssertionError('complete reference refused valid side block')
    replies = []
    while True:
        remaining()
        if time.monotonic() > repair_deadline:
            raise TimeoutError(f'{phase}: cold repair bound')
        try:
            reply = offer(receiver_peer, genesis, branch['id'], branch['body'])
        except (TimeoutError, EOFError, OSError) as failure:
            event('offer_transport_failure',cycle=probes.label,phase=phase,block=branch['id'],
                  error=f'{type(failure).__name__}: {failure}')
            raise
        replies.append(reply)
        event('offer', cycle=probes.label, phase=phase, block=branch['id'], reply=reply)
        if time.monotonic() > repair_deadline:
            raise TimeoutError(f'{phase}: offer completed after the repair deadline')
        if reply == 'accepted':
            break
        pause(0.25)
    if replies[0] != 'rejected':
        raise AssertionError('first omitted-parent offer did not reject')
    after = counts(receiver)
    if after['tip'] != before['tip'] or after['blocks'] != before['blocks'] + 1:
        raise AssertionError('losing offer changed selected tip or accepted count')
    expected = branch['parent_height'] % 128
    if before['omitted_trees']-after['omitted_trees'] != expected:
        raise AssertionError('cold repair did not restore the exact omitted lineage')
    recovered = restored_bodies(receiver, reference, before_ids, phase)
    if recovered['count'] != expected:
        raise AssertionError('cold repair body count differs from lineage')
    result = {'parent':branch['parent'], 'parent_height':branch['parent_height'],
              'ancestor_height':branch['parent_height']-expected, 'accepted_id':branch['id'],
              'seconds':time.monotonic()-started, 'before':before, 'after':after,
              'replies':replies, 'body_retrieval':recovered}
    finish_operation(phase)
    event('cold_repair_complete', cycle=probes.label, **result)
    return result


def prepare_cutoff(receiver, archive, report, anchor, cutoff):
    # Inspect only. Supported restore-branch performs any required maintenance.
    mappings = {block_id:header for block_id,header in sql(receiver,'SELECT id,header FROM block_metadata')}
    omissions = {row[0] for row in sql(receiver,'SELECT block_id FROM branch_omissions')}
    targets = set()
    for block_id, undo in sql(receiver,'SELECT id,undo FROM blocks'):
        header = mappings[block_id]
        height = struct.unpack_from('<Q',header,116)[0]
        if height <= cutoff and not undo.startswith(b'UND1') and header[8:56] in omissions:
            targets.add(header[8:56])
    repairs = []
    for target in sorted(targets):
        if not sql(receiver,'SELECT 1 FROM branch_omissions WHERE block_id=?',(target,)):
            continue
        cursor, count = target, 0
        while sql(receiver,'SELECT 1 FROM branch_omissions WHERE block_id=?',(cursor,)):
            count += 1
            if count > 256:
                raise AssertionError('cutoff prerequisite exceeds supported lineage bound')
            cursor = mappings[cursor][8:56]
        repaired = json.loads(command(ARCHIVE,'restore-branch','regtest',archive,receiver,
                                      report['commitment'],anchor,cursor.hex(),target.hex(),timeout=300))
        repairs.append({'ancestor':cursor.hex(),'target':target.hex(),'report':repaired})
    event('cutoff_prerequisites', cutoff=cutoff, repairs=repairs)
    return repairs


def run_cycles(reference, receiver, prefixes, wallets, owners, initial, genesis, header_page):
    anchor = node(receiver, 'restart-anchor')
    startup = ()
    previous_cutoff = -1
    final_archive = final_report = None
    for cycle in range(3):
        remaining()
        label = f'cycle-{cycle+1}'
        if cycle:
            anchor = node(receiver, *startup, 'restart-anchor')
        selected = njson(reference, 'info')
        cutoff = (initial['height'] if cycle == 0 else selected['height']) - 300
        expected_cutoff = (2700, 3981, 5261)[cycle]
        if cutoff != expected_cutoff or cutoff <= previous_cutoff:
            raise AssertionError('retention cutoff did not advance by the frozen workload')
        previous_cutoff = cutoff
        archive = ROOT / f'before-{label}.archive'
        archive_report = json.loads(command(ARCHIVE,'export','regtest',reference,archive,timeout=300))
        prerequisites = prepare_cutoff(receiver, archive, archive_report, anchor, cutoff) if cycle else []
        history_prune = json.loads(command(ARCHIVE,'prune-history','regtest',archive,receiver,
                                           archive_report['commitment'],anchor,300,timeout=300))
        tree_prune = json.loads(command(ARCHIVE,'prune-branch-state','regtest',archive,receiver,
                                        archive_report['commitment'],anchor,300,128,timeout=300))
        if history_prune['through_height'] != cutoff or tree_prune['through_height'] != cutoff:
            raise AssertionError('published retention cutoff differs')
        before = counts(receiver)
        third_parent = (2431, 3000, 4281)[cycle]
        sides = [side_block(prefixes[height],cycle+1,ordinal)
                 for ordinal,height in enumerate((2175,2303,third_parent))]
        startup = ('--indexed-chain-metadata','--disk-selected-state','--restart-anchor',
                   anchor,'--allow-omitted-bodies')
        source_peer = endpoint()
        began = time.monotonic()
        initial_recovery = None
        repairs, growth = [], []
        with service(receiver,label,startup=startup,peer=source_peer,rpc=True) as (receiver_peer,process):
            probes = Probes(process,receiver,receiver_peer,reference,genesis,header_page,label,
                            initial['tip'] if cycle == 0 else None)
            probes.start()
            try:
                pause(3)
                probes.coverage('baseline')
                if cycle == 0:
                    before_ids = omitted_ids(receiver)
                    probes.mark('initial-winning-recovery',required=True)
                    recovery_started = time.monotonic()
                    recovery_deadline = begin_operation('initial-winning-recovery',300)
                else:
                    probes.mark('connecting-reference')
                with service(reference,f'{label}-reference',rpc=True,reward=owners[1],
                             listen=source_peer) as (_, source_process):
                    probes.source_process = source_process
                    if cycle == 0:
                        converged = wait_tip(receiver,selected['tip'],recovery_deadline,'initial-winning-recovery')
                        initial_recovery = {
                            'seconds':time.monotonic()-recovery_started,
                            'body_retrieval':restored_bodies(receiver,reference,before_ids,
                                                            'initial-winning-recovery',require_signed=True),
                            'live_state':compare_live(receiver,reference,'initial-winning-recovery'),
                            'after':counts(receiver),'tip':converged,
                        }
                        initial_recovery['seconds'] = time.monotonic()-recovery_started
                        finish_operation('initial-winning-recovery')
                        event('initial_recovery_complete', **initial_recovery)
                    else:
                        deadline = begin_operation('restarted-convergence',60)
                        wait_tip(receiver,selected['tip'],deadline,'restarted-convergence')
                        finish_operation('restarted-convergence')
                    window_start = time.monotonic()
                    event('active_window_start',cycle=label,counts=counts(receiver),cutoff=cutoff)
                    for batch in range(BATCHES):
                        due = window_start + batch*BATCH_INTERVAL
                        probes.mark(f'steady-{batch+1:02d}')
                        pause(max(0,due-time.monotonic()))
                        if time.monotonic()-window_start > 450:
                            raise TimeoutError('active window exceeded 450 seconds')
                        probes.mark(f'growth-{batch+1:02d}')
                        actual_start = time.monotonic()
                        batch_name = f'{label}-growth-{batch+1}'
                        batch_deadline = begin_operation(batch_name,60)
                        mined = signed_batch(reference,wallets[0],owners[0],owners[1],
                                             BLOCKS_PER_BATCH,f'{label}-growth-{batch+1}')
                        arrived = wait_tip(receiver,mined['tip'],batch_deadline,batch_name)
                        finish_operation(batch_name)
                        growth.append({'batch':batch+1,'due_t':due-START,
                                       'started_t':actual_start-START,
                                       'schedule_lateness_seconds':max(0,actual_start-due),
                                       'after':arrived,'counts':counts(receiver)})
                        if batch in (3,9,15):
                            ordinal = (3,9,15).index(batch)
                            repairs.append(cold_repair(receiver,reference,receiver_peer,source_peer,
                                                       genesis,sides[ordinal],probes,str(ordinal+1)))
                        probes.mark(f'steady-{batch+1:02d}')
                    probes.mark('final-idle',required=True)
                    pause(max(3,window_start+WINDOW_SECONDS-time.monotonic()))
                    window_seconds = time.monotonic()-window_start
                    if not 300 <= window_seconds <= 450:
                        raise AssertionError('active service window outside frozen bounds')
                    expected_height = 3001+(cycle+1)*BATCHES*BLOCKS_PER_BATCH
                    final = njson(receiver,'rpc-info')
                    if final['tip_height'] != expected_height:
                        raise AssertionError('selected growth differs from the fixed workload')
                    # Source is quiescent here. This check runs before either service stops.
                    live = compare_live(receiver,reference,label)
                    after = counts(receiver)
                    source_after = counts(reference)
                    observations = probes.finish()
                    event('active_window_complete',cycle=label,seconds=window_seconds,
                          counts=after,reference_counts=source_after)
            finally:
                probes.stop_and_join()
        reopened = njson(receiver,*startup,'info')
        if reopened['tip'] != final['tip'] or reopened['stored_blocks'] != after['blocks']:
            raise AssertionError('clean reopen differs from live final state')
        tree_proof = compare_trees(receiver,reference,startup,label)
        # Retain the full selected snapshot needed for the growing-ancestor case.
        if cycle == 0:
            prefixes[4281] = ROOT/'prefix-selected-4281'
            shutil.copytree(reference,prefixes[4281])
        record = {'cycle':cycle+1,'cutoff':cutoff,'anchor':anchor,'before':before,'after':after,
                  'reference_after':source_after,'history_prune':history_prune,'tree_prune':tree_prune,
                  'cutoff_prerequisites':prerequisites,'initial_recovery':initial_recovery,
                  'cold_repairs':repairs,'growth_batches':growth,'active_seconds':window_seconds,
                  'cycle_seconds':time.monotonic()-began,'live_state_before_stop':live,
                  'reopened':reopened,'trees_before_next_maintenance':tree_proof,**observations}
        RESULT['cycles'].append(record)
        event('cycle_complete',cycle=label,counts=after,active_seconds=window_seconds,
              max_probe_seconds=observations['max_probe_seconds'],
              peak_rss_bytes=observations['peak_rss_bytes'])
        (LOGS/'partial-result.json').write_text(json.dumps(RESULT,indent=2))
    final_archive = ROOT/'final-reference.archive'
    final_report = json.loads(command(ARCHIVE,'export','regtest',reference,final_archive,timeout=300))
    reference_anchor = node(reference,'restart-anchor')
    restored = json.loads(command(ARCHIVE,'restore-omissions','regtest',final_archive,receiver,
                                  final_report['commitment'],'--reindex',timeout=300))
    verified = njson(receiver,'verify',timeout=300)
    restored_anchor = node(receiver,'restart-anchor')
    restored_archive = ROOT/'final-recovered.archive'
    restored_report = json.loads(command(ARCHIVE,'export','regtest',receiver,restored_archive,timeout=300))
    expected_hash = hashlib.sha256(final_archive.read_bytes()).hexdigest()
    recovered_hash = hashlib.sha256(restored_archive.read_bytes()).hexdigest()
    if (restored_report != final_report or reference_anchor != restored_anchor or
        expected_hash != recovered_hash or verified['tip'] != final_report['tip']):
        raise AssertionError('final full replay/archive differs from complete reference')
    RESULT['final'] = {'reference':final_report,'restore':restored,'verified':verified,
                       'reference_anchor':reference_anchor,'restored_anchor':restored_anchor,
                       'reference_archive_sha256':expected_hash,'restored_archive_sha256':recovered_hash,
                       'receiver_counts':counts(receiver)}
    shutil.copy2(final_archive,LOGS/final_archive.name)
    shutil.copy2(restored_archive,LOGS/restored_archive.name)
    event('final_replay_verified', **RESULT['final'])


def main():
    global START, DEADLINE, ROOT, LOGS, EVENTS, ENV, WATCHDOG_THREAD
    if os.environ.get('CUPID_EXTENDED_SUPERVISED') != '1':
        raise RuntimeError('run through supervise_extended_recovery.py to retain the whole-run deadline')
    START = time.monotonic()
    DEADLINE = START+MAX_TOTAL
    ROOT = Path(tempfile.mkdtemp(prefix='cupid-extended-recovery-release-',dir=WORK_ROOT))
    LOGS = ROOT/'evidence'
    LOGS.mkdir()
    for name in ('temp','transactions','side-blocks'):
        (ROOT/name).mkdir(mode=0o700)
    ENV = {**os.environ,'TMPDIR':str(ROOT/'temp'),'SQLITE_TMPDIR':str(ROOT/'temp')}
    EVENTS = (LOGS/'events.jsonl').open('x',buffering=1)
    RESULT.update(started_utc=utc(),workdir=str(ROOT),platform={key:value for key,value in platform.uname()._asdict().items() if key != 'node'},
                  loadavg_start=os.getloadavg(),cpu_count=os.cpu_count(),
                  plan_sha256=hashlib.sha256((INPUTS/'PLAN.md').read_bytes()).hexdigest(),
                  harness_sha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest())
    RESULT['cpuinfo_model'] = next((line.split(':',1)[1].strip()
        for line in Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('model name')),'unknown')
    for name in ('PLAN.md','qualify_extended_recovery.py','supervise_extended_recovery.py','release-package-identity.json'):
        shutil.copy2(INPUTS/name,LOGS/name)
    if (INPUTS/'REVIEW_NOTES.md').exists():
        shutil.copy2(INPUTS/'REVIEW_NOTES.md',LOGS/'REVIEW_NOTES.md')
    RESULT['binaries'] = {}
    for binary in (CORE,ARCHIVE):
        digest = hashlib.sha256(binary.read_bytes()).hexdigest()
        if digest != EXPECTED_BINARIES[binary.name]:
            raise AssertionError(f'{binary.name}: qualified binary hash changed')
        RESULT['binaries'][binary.name] = {'sha256':digest,'bytes':binary.stat().st_size}
    RESULT['version'] = command(CORE,'--version')
    package_bytes = (INPUTS/'release-package-identity.json').read_bytes()
    if hashlib.sha256(package_bytes).hexdigest() != '0378a5b6f1c172727442632afb2bbcab075216034ce37a1d2299462d7f9a690a':
        raise AssertionError('frozen Release package provenance changed')
    RESULT['release_package_identity_sha256'] = hashlib.sha256(package_bytes).hexdigest()
    RESULT['release_package_identity'] = json.loads(package_bytes)
    RESULT['configuration_source'] = 'contrib/check-node-rebuild.py:88 sets CMAKE_BUILD_TYPE=Release for the attested packaging workflow'
    WATCHDOG_THREAD = threading.Thread(target=watchdog,daemon=True)
    WATCHDOG_THREAD.start()
    event('trial_start',workdir=str(ROOT),criteria=RESULT['criteria'])
    print(json.dumps({'workdir':str(ROOT),'plan_sha256':RESULT['plan_sha256'],
                      'harness_sha256':RESULT['harness_sha256']}),flush=True)
    fixture = prepare()
    RESULT['preparation_seconds'] = time.monotonic()-START
    if RESULT['preparation_seconds'] > MAX_SETUP:
        raise TimeoutError('preparation exceeded 900 seconds')
    RESULT['preparation_complete'] = True
    event('preparation_complete',seconds=RESULT['preparation_seconds'],fixture=RESULT['fixture'])
    print(json.dumps({'preparation_seconds':RESULT['preparation_seconds'],'fixture':RESULT['fixture']}),flush=True)
    run_cycles(*fixture)
    RESULT['active_seconds'] = sum(c['active_seconds'] for c in RESULT['cycles'])
    if len(RESULT['cycles']) != 3 or RESULT['active_seconds'] < 900:
        raise AssertionError('three sustained service windows did not complete')
    RESULT['completed'] = True


def configure_paths():
    global BUILD, CORE, ARCHIVE, OUT, WORK_ROOT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary-dir', type=Path, required=True,
                        help='directory containing the two exact attested Release binaries')
    parser.add_argument('--output-dir', type=Path, required=True,
                        help='fresh result directory created by the supervisor')
    parser.add_argument('--work-root', type=Path, default=Path(tempfile.gettempdir()),
                        help='short local Linux path for disposable node data')
    args = parser.parse_args()
    BUILD = args.binary_dir.resolve()
    CORE, ARCHIVE = BUILD / 'cupidcoin', BUILD / 'cupidcoin-history'
    OUT, WORK_ROOT = args.output_dir.resolve(), args.work_root.resolve()
    if not OUT.is_dir() or not WORK_ROOT.is_dir():
        parser.error('the supervisor output and local work-root directories must exist')

if __name__ == '__main__':
    configure_paths()
    try:
        main()
    except BaseException as failure:
        RESULT['completed'] = False
        RESULT['exception'] = f'{type(failure).__name__}: {failure}'
        RESULT['traceback'] = traceback.format_exc()
        RESULT['failures'].append(RESULT['exception'])
        if EVENTS is not None:
            event('trial_failure',error=RESULT['exception'])
    finally:
        with ACTIVE_LOCK:
            processes = list(ACTIVE)
        for process in processes:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait(timeout=5)
        WATCHDOG_DONE.set()
        if WATCHDOG_THREAD is not None:
            WATCHDOG_THREAD.join()
        if START is not None:
            RESULT['elapsed_seconds'] = time.monotonic()-START
        RESULT['finished_utc'] = utc()
        RESULT['loadavg_end'] = os.getloadavg()
        if RESULT.get('elapsed_seconds',0) > MAX_TOTAL:
            RESULT['failures'].append('whole diagnostic exceeded 2700 seconds')
        RESULT['passed'] = bool(RESULT.get('completed')) and not RESULT['failures']
        if EVENTS is not None:
            EVENTS.close()
        if LOGS is not None:
            (LOGS/'result.json').write_text(json.dumps(RESULT,indent=2))
            destination = OUT/ROOT.name
            shutil.copytree(LOGS,destination)
            RESULT['elapsed_seconds'] = time.monotonic()-START
            RESULT['finished_utc'] = utc()
            bound_failure = 'whole diagnostic exceeded 2700 seconds'
            if RESULT['elapsed_seconds'] > MAX_TOTAL and bound_failure not in RESULT['failures']:
                RESULT['failures'].append(bound_failure)
            RESULT['passed'] = bool(RESULT.get('completed')) and not RESULT['failures']
            (LOGS/'result.json').write_text(json.dumps(RESULT,indent=2))
            (destination/'result.json').write_text(json.dumps(RESULT,indent=2))
            print(json.dumps({'passed':RESULT['passed'],'completed':RESULT.get('completed'),
                              'elapsed_seconds':RESULT['elapsed_seconds'],'failures':RESULT['failures'],
                              'evidence':str(destination),'workdir':str(ROOT)}),flush=True)
    sys.exit(0 if RESULT['passed'] else 1)
