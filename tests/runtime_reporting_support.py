"""Raw-peer and inherited-descriptor checks for bounded runtime reporting."""
import array
import fcntl
import hashlib
import json
import os
import pty
import signal
import socket
import stat
import struct
import subprocess
import termios
import threading
import time


def wire(kind, payload):
    tag = b"CupidCoin/wire/v1"
    transcript = struct.pack("<I", len(tag)) + tag + struct.pack("<I", 0x43555052) + bytes([kind]) + payload
    checksum = hashlib.sha3_384(transcript).digest()[:16]
    return b"CPRP2P01" + bytes([kind]) + struct.pack("<I", len(payload)) + checksum + payload


def receive(connection):
    def exact(size):
        result = bytearray()
        while len(result) < size:
            part = connection.recv(size - len(result))
            if not part:
                raise EOFError("reporting peer closed during a frame")
            result.extend(part)
        return bytes(result)
    header = exact(29)
    size = struct.unpack("<I", header[9:13])[0]
    if size > 4096:
        raise AssertionError("reporting fixture received an oversized control frame")
    payload = exact(size)
    if wire(header[8], payload)[:29] != header:
        raise AssertionError("reporting peer received invalid independent wire bytes")
    return header[8], payload


class ReportingPeer:
    def __init__(self, genesis, failing=False):
        self.genesis = bytes.fromhex(genesis)
        self.failing = failing
        self.finished = threading.Event()
        self.lock = threading.Lock()
        self.completed = 0
        self.error = None
        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.bind(("127.0.0.1", 0))
        self.listener.listen()
        self.listener.settimeout(0.05)
        self.endpoint = f"127.0.0.1:{self.listener.getsockname()[1]}"
        self.thread = threading.Thread(target=self.serve)
        self.thread.start()

    def count(self):
        with self.lock:
            if self.error is not None:
                raise self.error
            return self.completed

    def serve(self):
        try:
            while not self.finished.is_set():
                try:
                    connection, _ = self.listener.accept()
                except socket.timeout:
                    continue
                with connection:
                    connection.settimeout(2)
                    connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                    kind, greeting = receive(connection)
                    if kind != 1 or greeting != struct.pack("<II", 2, 0x43555052) + self.genesis:
                        raise AssertionError("reporting pass does not identify the expected network and genesis")
                    if self.failing:
                        connection.sendall(wire(255, b""))
                        if connection.recv(1):
                            raise AssertionError("rejected reporting pass sends another protocol unit")
                    else:
                        connection.sendall(wire(1, greeting))
                        kind, locator = receive(connection)
                        count = struct.unpack("<I", locator[:4])[0] if len(locator) >= 4 else 0
                        if kind != 2 or not 1 <= count <= 80 or len(locator) != 4 + count * 48 or \
                                self.genesis not in [locator[4 + i * 48:4 + (i + 1) * 48] for i in range(count)]:
                            raise AssertionError("reporting pass omits its genesis locator")
                        connection.sendall(wire(7, self.genesis + b"\0" + struct.pack("<I", 0)))
                        if receive(connection) != (4, b""):
                            raise AssertionError("successful reporting pass omits DONE")
                    with self.lock:
                        self.completed += 1
        except (EOFError, OSError) as error:
            if not self.finished.is_set():
                with self.lock:
                    self.error = error
        except BaseException as error:
            with self.lock:
                self.error = error

    def close(self):
        self.finished.set()
        self.thread.join(timeout=3)
        self.listener.close()
        if self.thread.is_alive():
            raise AssertionError("reporting peer did not release its bounded socket wait")
        self.count()


def queued(descriptor):
    value = array.array("i", [0])
    fcntl.ioctl(descriptor, termios.FIONREAD, value, True)
    return value[0]


def reporting_checks(binary, root, run, check):
    genesis = json.loads(run(root / "reporting-genesis", "info"))["tip"]

    def arguments(directory, peer):
        return [binary, "--datadir", str(directory), "run", "--connect", peer.endpoint,
                "--refresh-ms", "1", "--retry-initial-ms", "1", "--retry-max-ms", "1"]

    def progress(process, peer, predicate, reason, diagnostic=lambda: ""):
        deadline = time.monotonic() + 15
        while not predicate():
            peer.count()
            if process.poll() is not None:
                raise AssertionError(f"{reason}: runtime exited {process.returncode}; {diagnostic()}")
            if time.monotonic() >= deadline:
                raise AssertionError(f"{reason}; {diagnostic()}")
            time.sleep(0.002)

    def stop_without_drain(process, peer):
        # No read or communicate call may unblock output before this wait returns.
        peer.finished.set()
        process.send_signal(signal.SIGTERM)
        process.wait(timeout=5)
        check(process.returncode == 0, "backpressured or closed reporting exits normally without reader assistance")

    for stream, kind, close_reader in (("stdout", "pipe", False), ("stderr", "pipe", False),
                                      ("stdout", "socket", False), ("stdout", "pty", False),
                                      ("stdout", "pipe", True), ("stderr", "pipe", True)):
        name = f"reporting-{stream}-{kind}-{'closed' if close_reader else 'full'}"
        peer = ReportingPeer(genesis, failing=stream == "stderr")
        process = None
        reader = writer = duplicate = pressure_probe = -1
        probe_writes = probe_bytes = 0
        probe_again = False
        pair = None
        try:
            if kind == "socket":
                pair = socket.socketpair()
                pair[1].setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
                reader, writer = pair[0].fileno(), pair[1].fileno()
                capacity = pair[1].getsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF)
            elif kind == "pty":
                reader, writer = pty.openpty()
                capacity = 0
                pressure_probe = os.open(os.ttyname(writer), os.O_WRONLY | os.O_NONBLOCK | os.O_NOCTTY | os.O_CLOEXEC)
                original, probed = os.fstat(writer), os.fstat(pressure_probe)
                identity = lambda value: (value.st_dev, value.st_ino, value.st_rdev, stat.S_IFMT(value.st_mode))
                check(identity(original) == identity(probed), "pressure probe refers to this fixture's exact PTY slave")
            else:
                reader, writer = os.pipe()
                capacity = fcntl.fcntl(writer, fcntl.F_SETPIPE_SZ, 4096)
            duplicate = os.dup(writer)
            inherited_flags = fcntl.fcntl(duplicate, fcntl.F_GETFL)
            outputs = {"stdout": subprocess.DEVNULL, "stderr": subprocess.DEVNULL}
            outputs[stream] = writer
            process = subprocess.Popen(arguments(root / name, peer), stdin=subprocess.DEVNULL, **outputs)
            diagnostic = lambda: (f"case={name} reader={reader} writer={writer} duplicate={duplicate} "
                                  f"passes={peer.count()} queued={queued(reader) if reader >= 0 else 'closed'} "
                                  f"capacity={capacity} returncode={process.poll()} "
                                  f"flags={fcntl.fcntl(duplicate, fcntl.F_GETFL)} initial_flags={inherited_flags} "
                                  f"probe_writes={probe_writes} probe_bytes={probe_bytes} probe_again={probe_again}")
            progress(process, peer, lambda: peer.count() >= 10, "reporting fixture never reaches actual repeated peer work", diagnostic)
            check(fcntl.fcntl(duplicate, fcntl.F_GETFL) == inherited_flags,
                  "active runtime reporting preserves its parent's shared open-file-description flags")
            if close_reader:
                os.close(reader)
                reader = -1
                target = peer.count() + 30
                progress(process, peer, lambda: peer.count() >= target,
                         "closed output reader terminates or blocks the owner instead of disabling reporting", diagnostic)
                check(True, "EPIPE on an active output stream leaves peer scheduling operational")
            else:
                # Socket packet overhead and terminal buffering make their
                # readable byte counts different from a pipe's capacity. The
                # receiver remains unread throughout all completed passes.
                minimum = capacity - 256 if kind == "pipe" else 1
                if kind == "pty":
                    check(queued(reader) > 0, "real readiness and pass records enter the PTY before the pressure probe writes")

                    def pressure_reached():
                        nonlocal probe_writes, probe_bytes, probe_again
                        if probe_again:
                            return True
                        if probe_writes == 128:
                            raise AssertionError(f"PTY did not reach EAGAIN within 128 bounded writes; {diagnostic()}")
                        probe_writes += 1
                        try:
                            probe_bytes += os.write(pressure_probe, b"." * 512)
                        except BlockingIOError:
                            probe_again = True
                        return probe_again

                    progress(process, peer, pressure_reached, "PTY did not reach observed nonblocking write pressure", diagnostic)
                    check(probe_again and probe_writes <= 128 and probe_bytes <= 65_536,
                          "bounded independent PTY probe reaches actual EAGAIN and stops writing")
                else:
                    target = max(150, capacity // 50 + 30)
                    progress(process, peer, lambda: peer.count() >= target and queued(reader) >= minimum,
                             f"output queue did not fill while completed passes continued without a reader (target={target}, minimum={minimum})", diagnostic)
                check(queued(reader) > 0, "real kernel output queue contains undrained runtime records")
                target = peer.count() + 30
                progress(process, peer, lambda: peer.count() >= target,
                         "full output queue prevents further completed peer passes", diagnostic)
                check(True, "peer work continues while the pipe, socket or direct PTY slave retains unread output")
            check(fcntl.fcntl(duplicate, fcntl.F_GETFL) == inherited_flags,
                  "backpressure and reporting retries never change parent descriptor flags")
            stop_without_drain(process, peer)
            check(fcntl.fcntl(duplicate, fcntl.F_GETFL) == inherited_flags,
                  "normal reporting destruction also preserves parent descriptor flags")
            check(json.loads(run(root / name, "info"))["height"] == 0,
                  "backpressured shutdown releases the real Node data-directory lock")
        finally:
            peer.finished.set()
            if process is not None and process.poll() is None:
                process.kill()
                process.wait(timeout=5)
            if duplicate >= 0:
                os.close(duplicate)
            if pressure_probe >= 0:
                os.close(pressure_probe)
            if pair is not None:
                for descriptor in pair:
                    descriptor.close()
            else:
                for descriptor in (reader, writer):
                    if descriptor >= 0:
                        os.close(descriptor)
            peer.close()

    peer = ReportingPeer(genesis)
    process = None
    try:
        # Close both inherited outputs before exec, without a Python preexec_fn
        # in this multithreaded fixture. Reused wake descriptors must stay silent.
        command = ["/bin/sh", "-c", 'exec 1>&- 2>&-; exec "$@"', "closed-runtime-output",
                   *arguments(root / "reporting-closed-descriptors", peer)]
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        progress(process, peer, lambda: peer.count() >= 30,
                 "initially closed standard descriptors interfere with the runtime wake pipe")
        stop_without_drain(process, peer)
        check(True, "initially closed stdout and stderr cannot be mistaken for reused stop-pipe descriptors")
    finally:
        peer.finished.set()
        if process is not None and process.poll() is None:
            process.kill()
            process.wait(timeout=5)
        peer.close()
