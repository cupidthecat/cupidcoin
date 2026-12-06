"""Exercise continuous manual-peer service through its public command and signals."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile
import time
from runtime_reporting_support import reporting_checks


if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] != "--capability-only"):
    raise RuntimeError("usage: runtime_cli_tests.py CUPIDCOIN [--capability-only]")
binary = str(Path(sys.argv[1]).resolve(strict=True))
capability_only = len(sys.argv) == 3
checks = 0


def check(condition, reason):
    global checks
    if not condition:
        raise AssertionError(reason)
    checks += 1


def invoke(directory, *arguments, success=True):
    result = subprocess.run([binary, "--datadir", str(directory), "--plaintext-regtest", *map(str, arguments)],
                            text=True, capture_output=True, timeout=30)
    if success and result.returncode:
        raise AssertionError(f"{arguments[0]} failed: {result.stderr.strip()}")
    if not success and result.returncode == 0:
        raise AssertionError(f"{arguments[0]} unexpectedly succeeded")
    return result


def run(directory, *arguments):
    return invoke(directory, *arguments).stdout.strip()


def free_endpoint(ipv6=False):
    family, host = (socket.AF_INET6, "::1") if ipv6 else (socket.AF_INET, "127.0.0.1")
    with socket.socket(family, socket.SOCK_STREAM) as probe:
        if ipv6:
            probe.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        probe.bind((host, 0))
        port = probe.getsockname()[1]
        return f"[{host}]:{port}" if ipv6 else f"{host}:{port}"


class Service:
    def __init__(self, directory, arguments):
        self.process = subprocess.Popen([binary, "--datadir", str(directory), "run", *map(str, arguments)],
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.buffer = b""
        self.lines = []
        self.stopped = False

    def line(self, deadline):
        while b"\n" not in self.buffer:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError("runtime output deadline expired")
            readable, _, _ = select.select([self.process.stdout], [], [], remaining)
            if not readable:
                raise AssertionError("runtime output deadline expired")
            chunk = os.read(self.process.stdout.fileno(), 8192)
            if not chunk:
                raise AssertionError("runtime exited before its expected output")
            self.buffer += chunk
        raw, self.buffer = self.buffer.split(b"\n", 1)
        value = raw.decode("utf-8")
        self.lines.append(value)
        check(len(self.lines) <= 256, "fixture output remains bounded")
        return value

    def ready(self, listeners, peers):
        check(self.line(time.monotonic() + 10) ==
              f"Running regtest peer service with {listeners} listener(s) and {peers} configured peer(s)",
              "run reports operational readiness after all requested listeners bind")

    def result(self, endpoint, stop=None):
        deadline = time.monotonic() + 15
        while True:
            line = self.line(deadline)
            value = json.loads(line)
            check(set(value) == {"peer", "new_blocks", "stop", "charged_bytes"},
                  "outbound result exposes only its owned endpoint and sync outcome")
            if value["peer"] == endpoint and (stop is None or value["stop"] == stop):
                return value

    def stop(self, signum=signal.SIGTERM):
        if self.stopped:
            return
        check(self.process.poll() is None, "runtime is still serving when shutdown is requested")
        self.process.send_signal(signum)
        try:
            output, error = self.process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            self.process.kill()
            output, error = self.process.communicate(timeout=5)
            raise AssertionError(f"runtime ignored graceful stop: {error.decode(errors='replace')}")
        self.stopped = True
        self.lines.extend((self.buffer + output).decode("utf-8").splitlines())
        self.buffer = b""
        check(self.process.returncode == 0, f"runtime returns normally after signal: {error.decode(errors='replace')}")
        check("Stopped regtest peer service" in self.lines, "signal shutdown follows the normal runtime return path")
        check(self.lines[-2] == "Stopped regtest peer service", "final state is printed after the stop notice")
        self.final = json.loads(self.lines[-1])
        check(not error, f"successful isolated runtime has no error output: {error.decode(errors='replace')}")


@contextmanager
def service(directory, arguments, listeners, peers):
    child = Service(directory, arguments)
    try:
        child.ready(listeners, peers)
        yield child
    finally:
        primary_failure = sys.exc_info()[0] is not None
        if not child.stopped:
            try:
                if child.process.poll() is None:
                    child.stop()
                else:
                    output, error = child.process.communicate(timeout=5)
                    raise AssertionError(f"runtime exited {child.process.returncode}: {error.decode(errors='replace').strip()}")
            except (AssertionError, subprocess.TimeoutExpired) as error:
                if primary_failure:
                    print(f"runtime cleanup: {error}", file=sys.stderr)
                else:
                    raise


def tree(directory):
    if not directory.exists():
        return None
    result = []
    for path in sorted(directory.rglob("*")):
        if path.is_file():
            result.append((str(path.relative_to(directory)), path.stat().st_mode,
                           hashlib.sha256(path.read_bytes()).hexdigest()))
        else:
            result.append((str(path.relative_to(directory)), "directory"))
    return tuple(result)


def capability(root):
    directory = root / "capability"
    ipv4, ipv6 = free_endpoint(), free_endpoint(True)
    with service(directory, ["--listen", ipv4, "--listen", ipv6], 2, 0) as active:
        for index, endpoint in enumerate((ipv4, ipv6)):
            value = json.loads(run(root / f"capability-client-{index}", "sync", endpoint))
            check(value["stop"] == "complete" and value["new_blocks"] == 0,
                  "one continuously running command serves real IPv4 and IPv6 clients")
        active.stop(signal.SIGINT)
    check(json.loads(run(directory, "info"))["height"] == 0,
          "normal runtime destruction releases the data-directory lock")


def invalid_arguments(root):
    existing = root / "existing"
    run(existing, "info")
    (existing / "sentinel").write_bytes(b"runtime validation must precede file access\n")
    before = tree(existing)
    base = ["--listen", "127.0.0.1:29001"]
    cases = [[], ["--listen"], ["--connect"], ["--unknown", "1"],
             [*base, "--remember-peers", "--remember-peers"],
             [*base, "--remember-discovered-peers"],
             [*base, "--discover-port", "29001", "--remember-discovered-peers", "--remember-discovered-peers"],
             [*base, "--discover-port", "443"], [*base, "--discover-port", "65536"],
             [*base, "--discover-port", "29001", "--discover-port", "29001"],
             [*base, "--advertise", "11.0.17.2:29001"],
             [*base, "--discover-port", "29001", "--advertise", "11.0.17.2:29001"],
             ["--listen", "localhost:29001"], ["--connect", "0.0.0.0:29001"],
             ["--listen", "127.0.0.1:29001", "--listen", "127.0.0.2:29002"],
             ["--listen", "[::1]:29001", "--listen", "[::]:29002"],
             ["--connect", "127.0.0.1:29001", "--connect", "[::ffff:127.0.0.1]:29001"],
             ["--sync-only"], ["--sync-only", "[::]:29001"],
             ["--connect", "127.0.0.1:29001", "--sync-only", "[::ffff:127.0.0.1]:29001"],
             ["--sync-only", "127.0.0.1:29001", "--sync-only", "127.0.0.1:29001"],
             [*base, "--listen", "[::1]:29002", "--listen", "127.0.0.2:29003"],
             [*base, "--max-outbound", "65"], [*base, "--max-buffer-bytes", "57"],
             [*base, "--max-accepts-per-second", "1025"],
             [*base, "--retry-initial-ms", "61", "--retry-max-ms", "60"],
             [*base, "--connect", "127.0.0.1:29002", "--max-buffer-bytes", "58"]]
    singleton = ["--max-outbound", "--max-peers", "--max-buffer-bytes", "--max-accepts-per-second", "--max-blocks", "--max-bytes",
                 "--max-time-ms", "--refresh-ms", "--limit-interval-ms", "--retry-initial-ms", "--retry-max-ms",
                 "--discover-port"]
    for flag in singleton:
        cases += [[*base, flag], [*base, flag, "0"], [*base, flag, "-1"],
                  [*base, flag, "1", flag, "2"], [*base, flag, "18446744073709551616"]]
    for flag in ("--max-time-ms", "--refresh-ms", "--limit-interval-ms", "--retry-initial-ms", "--retry-max-ms"):
        cases.append([*base, flag, "9223372036854775807"])
    roster = []
    for port in range(30000, 30065):
        roster += ["--connect", f"127.0.0.1:{port}"]
    cases.append(roster)
    for index, arguments in enumerate(cases):
        fresh = root / f"invalid-{index}"
        invoke(fresh, "run", *arguments, success=False)
        check(not fresh.exists(), "invalid runtime syntax and resource policy create no data directory")
        invoke(existing, "run", *arguments, success=False)
        check(tree(existing) == before, "invalid runtime configuration leaves existing files byte-for-byte unchanged")


def catchup(root):
    source, target = root / "source", root / "target"
    run(source, "init")
    run(source, "mine", 3)
    expected = json.loads(run(source, "info"))
    remote = free_endpoint(True)
    ipv4, ipv6 = free_endpoint(), free_endpoint(True)
    with service(source, ["--listen", remote], 1, 0):
        with service(target, ["--listen", ipv4, "--listen", ipv6, "--connect", remote,
                              "--max-blocks", "1", "--limit-interval-ms", "10"], 2, 1) as active:
            first = active.result(remote)
            check(first["stop"] == "block_limit" and first["new_blocks"] == 1 and first["charged_bytes"] > 0,
                  "CLI runtime reports bounded partial progress without exiting")
            complete = active.result(remote, "complete")
            check(complete["new_blocks"] == 1, "later configured pass reaches the remote tip under the unchanged one-block allowance")
            for index, endpoint in enumerate((ipv4, ipv6)):
                value = json.loads(run(root / f"catchup-client-{index}", "sync", endpoint))
                check(value["stop"] == "complete" and value["height"] == 3,
                      "runtime serves its synchronized chain on both listeners")
            active.stop()
            check(active.final["tip"] == expected["tip"] and active.final["height"] == 3,
                  "final stopped state reports the completely published chain")
    check(json.loads(run(target, "info"))["tip"] == expected["tip"], "outbound runtime state survives a fresh CLI process")
    run(target, "verify")


def bind_rollback(root):
    first = free_endpoint()
    with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as occupied, \
            socket.socket(socket.AF_INET, socket.SOCK_STREAM) as outbound:
        occupied.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        occupied.bind(("::1", 0))
        occupied.listen()
        outbound.bind(("127.0.0.1", 0))
        outbound.listen()
        result = invoke(root / "failed-bind", "run", "--listen", first,
                        "--listen", f"[::1]:{occupied.getsockname()[1]}",
                        "--connect", f"127.0.0.1:{outbound.getsockname()[1]}", success=False)
        check("Running regtest peer service" not in result.stdout,
              "second-listener failure cannot print operational readiness")
        readable, _, _ = select.select([outbound], [], [], 0)
        check(not readable, "all requested binds complete before the first outbound attempt")
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as rebound:
            rebound.bind(("127.0.0.1", int(first.rsplit(":", 1)[1])))
            check(True, "failed coordinated startup releases its successful first listener")
    run(root / "failed-bind", "info")


def remember_peers(root):
    source, target = root / "remember-source", root / "remember-target"
    remote = free_endpoint(True)
    run(source, "init")
    run(source, "mine", 2)
    cache = target / "peers.dat"
    with service(source, ["--listen", remote], 1, 0):
        pull_only = root / "remember-pull-only"
        with service(pull_only, ["--sync-only", remote, "--remember-peers", "--discover-port", "39454"], 0, 1) as active:
            result = active.result(remote, "complete")
            check(result["new_blocks"] == 2 and not (pull_only / "peers.dat").exists(),
                  "a pull-only route imports blocks without persisting a full-relay destination")
        check(json.loads(run(pull_only, "verify"))["height"] == 2,
              "pull-only synchronization persists the validated chain")
        partial = root / "remember-partial"
        with service(partial, ["--connect", remote, "--remember-peers", "--max-blocks", "1",
                               "--limit-interval-ms", "60000"], 0, 1) as active:
            result = active.result(remote, "block_limit")
            check(result["new_blocks"] == 1 and not (partial / "peers.dat").exists(),
                  "partial synchronization is durable but does not admit the endpoint")
        with service(partial, ["--connect", remote, "--remember-peers"], 0, 1) as active:
            result = active.result(remote, "complete")
            check(result["new_blocks"] == 1 and (partial / "peers.dat").exists(),
                  "restart completes synchronization before persisting the endpoint")
        with service(target, ["--connect", remote], 0, 1) as active:
            active.result(remote, "complete")
            check(not cache.exists(), "peer persistence is opt-in")
        with service(target, ["--connect", remote, "--remember-peers"], 0, 1) as active:
            active.result(remote, "complete")
            check(cache.is_file(), "completed synchronization persists the selected endpoint")
        initial = cache.read_bytes()
        with service(target, ["--remember-peers"], 0, 1) as active:
            result = active.result(remote, "complete")
            check(result["new_blocks"] == 0, "restart reconnects using only the persisted endpoint")
            check(cache.read_bytes() == initial, "repeat completion leaves the cache unchanged")
            invoke(target, "run", "--remember-peers", success=False)
            check(cache.read_bytes() == initial, "a competing node cannot alter the locked cache")
        with service(target, ["--connect", remote, "--remember-peers"], 0, 1) as active:
            active.result(remote, "complete")
        cache.write_bytes(initial[:-1])
        failed = invoke(target, "run", "--remember-peers", success=False)
        check("peer cache" in failed.stderr and cache.read_bytes() == initial[:-1],
              "corruption prevents connection and preserves the file")
        cache.write_bytes(initial)
        failed = invoke(target, "run", "--remember-peers", "--max-buffer-bytes", "58", success=False)
        check("buffer allowance" in failed.stderr and "Running regtest" not in failed.stdout,
              "cached destinations are subject to outbound frame-credit validation")
        with service(target, ["--listen", free_endpoint()], 1, 0):
            check(cache.read_bytes() == initial, "without opt-in the existing cache is ignored")
    inbound_only = root / "remember-inbound"
    listener = free_endpoint()
    with service(inbound_only, ["--listen", listener, "--remember-peers"], 1, 0):
        check(json.loads(run(root / "inbound-client", "sync", listener))["stop"] == "complete",
              "inbound synchronization completes")
        check(not (inbound_only / "peers.dat").exists(), "inbound addresses never enter the cache")
    rejected = root / "remember-failure"
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as occupied:
        occupied.bind(("127.0.0.1", 0))
        refused = f"127.0.0.1:{occupied.getsockname()[1]}"
        with service(rejected, ["--connect", refused, "--remember-peers",
                                "--retry-initial-ms", "60000"], 0, 1) as active:
            readable, _, _ = select.select([active.process.stderr], [], [], 10)
            check(bool(readable) and b"peer " in active.process.stderr.readline(), "outbound failure is reported")
            check(not (rejected / "peers.dat").exists(), "failed outbound pass never admits the endpoint")


with tempfile.TemporaryDirectory(prefix="cupid-runtime-cli-") as directory:
    root = Path(directory)
    capability(root)
    if not capability_only:
        invalid_arguments(root)
        catchup(root)
        bind_rollback(root)
        remember_peers(root)
        reporting_checks(binary, root, run, check)
    print(f"runtime_cli: {checks} checks passed")
