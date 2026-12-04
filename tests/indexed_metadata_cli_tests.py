"""Open activated stores with indexed metadata through the production CLI."""
from contextlib import closing
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import sqlite3
import stat
import subprocess
import sys
import tempfile
import time


binary = str(Path(sys.argv[1]).resolve(strict=True))
indexed = "--indexed-chain-metadata"
disk = "--disk-selected-state"
checks = 0


def check(condition, reason):
    global checks
    if not condition:
        raise AssertionError(reason)
    checks += 1


def command(directory, arguments, network="private-test"):
    return [binary, "--network", network, "--datadir", str(directory), *map(str, arguments)]


def invoke(directory, *arguments, success=True, network="private-test"):
    result = subprocess.run(command(directory, arguments, network),
                            capture_output=True, text=True, timeout=60)
    check((result.returncode == 0) == success,
          f"{arguments}: unexpected exit {result.returncode}: {result.stderr}")
    return result.stdout.strip()


def state(directory, *arguments):
    return json.loads(invoke(directory, *arguments))


def schema(directory):
    with closing(sqlite3.connect((directory / "chainstate.sqlite").as_uri() + "?mode=ro", uri=True)) as db:
        return db.execute("PRAGMA user_version").fetchone()[0]


def snapshot(directory):
    return (stat.S_IMODE(directory.stat().st_mode),
            {str(path.relative_to(directory)): path.read_bytes()
             for path in directory.rglob("*") if path.is_file()})


def same_chain(actual, expected, using_index):
    check(actual["indexed_chain_metadata"] is using_index, "info reports the actual metadata representation")
    check({key: value for key, value in actual.items() if key != "indexed_chain_metadata"} ==
          {key: value for key, value in expected.items() if key != "indexed_chain_metadata"},
          "startup mode preserves the selected chain, counts and pending pool")


def flags(anchor=None):
    return [indexed, disk, *(["--restart-anchor", anchor] if anchor is not None else [])]


def endpoint():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return f"127.0.0.1:{probe.getsockname()[1]}"


class Service:
    def __init__(self, directory, options, operation, arguments, ready):
        self.process = subprocess.Popen(command(directory, [*options, operation, *arguments]),
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.operation = operation
        self.ready = ready
        self.buffer = b""
        self.final = None

    def line(self):
        deadline = time.monotonic() + 15
        while b"\n" not in self.buffer:
            remaining = deadline - time.monotonic()
            check(remaining > 0, "service output remains within its readiness deadline")
            readable, _, _ = select.select([self.process.stdout], [], [], remaining)
            check(bool(readable), "service produced its expected output")
            chunk = os.read(self.process.stdout.fileno(), 8192)
            check(bool(chunk), "service did not exit before its expected output")
            self.buffer += chunk
            check(len(self.buffer) <= 65536, "service fixture keeps a bounded output buffer")
        line, self.buffer = self.buffer.split(b"\n", 1)
        return line.decode()

    def __enter__(self):
        try:
            check(self.line() == self.ready, "requested indexed service opened its existing store")
            return self
        except BaseException:
            self.stop()
            raise

    def stop(self):
        terminated = self.process.poll() is None
        if terminated:
            self.process.send_signal(signal.SIGTERM)
        try:
            output, error = self.process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.communicate(timeout=5)
            raise AssertionError("indexed service ignored shutdown")
        if self.operation == "run":
            check(self.process.returncode == 0, f"run shutdown failed: {error.decode(errors='replace')}")
            lines = (self.buffer + output).decode().splitlines()
            check(len(lines) >= 2 and lines[-2] == "Stopped private-test peer service",
                  "indexed runtime reached its normal shutdown report")
            self.final = json.loads(lines[-1])
        else:
            check(self.process.returncode == 0 or (terminated and self.process.returncode == -signal.SIGTERM),
                  f"serve exited unexpectedly: {error.decode(errors='replace')}")
        check(not error, f"indexed service emitted an unexpected error: {error.decode(errors='replace')}")

    def __exit__(self, *exception):
        self.stop()


with tempfile.TemporaryDirectory(prefix="cupid-indexed-metadata-cli-") as temporary:
    root = Path(temporary)
    missing = root / "missing"
    owner = invoke(missing, "owner-address", "a5" * 48)
    zero_anchor = "0:" + "00" * 48
    invalid = [
        (indexed, indexed, "info"),
        (indexed + "=true", "info"),
        (indexed, "true", "info"),
        (indexed, "reindex"),
        (indexed, "enable-branch-state"),
        (indexed, "rpc-info"),
        (indexed, "rpc-serve"),
        (indexed, "hd-init", root / "uncreated.hd"),
        (indexed, "owner-address", "a5" * 48),
        (indexed, "info", "unexpected"),
        (indexed, "verify", "unexpected"),
        (indexed, "mine", 0, owner),
        (indexed, "balance", "bad-address"),
        (indexed, "export-block", "bad-hash", root / "uncreated.block"),
        (indexed, "import-block"),
        (indexed, "run", "--local-rpc", "--listen", "bad-endpoint"),
        (indexed, "serve", "bad-endpoint"),
        (indexed, "sync", "127.0.0.1:1", "--unknown"),
        (indexed, "--restart-anchor", "bad-anchor", "info"),
    ]
    for arguments in invalid:
        invoke(missing, *arguments, success=False)
        check(not missing.exists(), "malformed indexed options do not initialize node storage")
    invoke(missing, indexed + "=true", "info", success=False, network="regtest")
    check(not missing.exists() and not (root / "uncreated.hd").exists(),
          "unknown global options and unsupported wallet commands leave no data")

    supported = [
        ("info",), ("verify",), ("restart-anchor",), ("collect-branch-garbage",),
        ("mine", 1, owner), ("balance", owner),
        ("export-block", "00" * 48, root / "uncreated.block"),
        ("import-block", root / "absent.block"),
        ("run", "--local-rpc", "--listen", "127.0.0.1:1"),
        ("serve", "127.0.0.1:1"), ("sync", "127.0.0.1:1"),
    ]
    for arguments in supported:
        invoke(missing, indexed, *arguments, success=False)
        check(not missing.exists(), "indexed opens require existing chainstate files")
    invoke(missing, *flags(zero_anchor), "info", success=False)
    check(not missing.exists(), "combined startup options cannot initialize storage")

    source = root / "source"
    initial = state(source, "mine", 3, owner)
    check(initial["indexed_chain_metadata"] is False and schema(source) == 2,
          "ordinary startup keeps its existing representation and schema")
    # The read-only SQLite probe can leave empty WAL/SHM files. Establish the
    # baseline after a normal locked CLI open has closed those handles.
    same_chain(state(source, "info"), initial, False)
    os.chmod(source, 0o750)
    before = snapshot(source)
    for arguments in supported:
        invoke(source, indexed, *arguments, success=False)
        check(snapshot(source) == before, "rejected unactivated opens preserve files and directory permissions")
    check(schema(source) == 2, "indexed startup never activates or migrates the database")
    same_chain(state(source, "enable-branch-state"), initial, False)
    check(schema(source) == 3, "activation remains an explicit ordinary command")
    same_chain(state(source, indexed, "info"), initial, True)
    same_chain(state(source, "info"), initial, False)
    anchor = invoke(source, "restart-anchor")
    same_chain(state(source, *flags(anchor), "info"), initial, True)
    restored = root / "restored"
    shutil.copytree(source, restored)

    extended = state(source, *flags(anchor), "mine", 2, owner)
    check(extended["height"] == 5 and extended["indexed_chain_metadata"],
          "combined mode publishes newly mined metadata and selected state")
    same_chain(state(source, *flags(anchor), "verify"), extended, True)
    same_chain(state(source, "verify"), extended, False)
    check(state(source, *flags(anchor), "balance", owner) == state(source, "balance", owner),
          "disk-selected balance agrees with an ordinary reopen")
    latest = invoke(source, *flags(anchor), "restart-anchor")
    check(latest.startswith("5:") and latest == invoke(source, "restart-anchor"),
          "indexed prefix and suffix publication reproduce the independent local commitment")

    anchors = state(source, "chain-anchors", extended["tip"], 4, 5)["anchors"]
    for record in anchors:
        block = root / f"{record['height']}.block"
        invoke(source, *flags(anchor), "export-block", record["hash"], block)
        imported = state(restored, *flags(anchor), "import-block", block)
        check(imported["height"] == record["height"] and imported["indexed_chain_metadata"],
              "indexed block import publishes each independently checked suffix record")
    same_chain(state(restored, *flags(anchor), "verify"), extended, True)
    collected = state(restored, *flags(), "collect-branch-garbage")
    check(collected["roots_verified"] == 5 and collected["nodes_removed"] == 0,
          "indexed administration preserves all accepted roots")
    anchored_collection = state(restored, *flags(anchor), "collect-branch-garbage")
    check(anchored_collection == {**collected, "roots_anchored": 3},
          "anchored indexed administration checks the prefix and its two suffix blocks")
    same_chain(state(restored, "info"), extended, False)

    sink = root / "sink"
    state(sink, "info")
    state(sink, "enable-branch-state")
    empty_anchor = invoke(sink, "restart-anchor")
    address = endpoint()
    with Service(source, flags(anchor), "serve", [address],
                 f"Starting private-test peer listener at {address}"):
        downloaded = state(sink, *flags(empty_anchor), "sync", address)
        check(downloaded["new_blocks"] == 5 and downloaded["height"] == 5 and
              downloaded["stop"] == "complete", "indexed serve and sync exchange and publish the full suffix")
    same_chain(state(sink, *flags(empty_anchor), "verify"), extended, True)

    final = state(source, *flags(latest), "mine", 1, owner)
    address = endpoint()
    with Service(source, flags(latest), "serve", [address],
                 f"Starting private-test peer listener at {address}"):
        runtime = Service(sink, flags(empty_anchor), "run",
                          ["--connect", address, "--local-rpc", "--refresh-ms", 250,
                           "--retry-initial-ms", 100, "--retry-max-ms", 500],
                          "Running private-test peer service with 0 listener(s) and 1 configured peer(s)")
        with runtime:
            result = json.loads(runtime.line())
            check(result["new_blocks"] == 1 and result["stop"] == "complete",
                  "indexed runtime synchronizes and publishes while it owns the store")
            observed = state(sink, "rpc-info")
            check(observed["tip"] == final["tip"] and observed["tip_height"] == 6,
                  "unchanged local RPC observes the indexed runtime's selected chain")
        same_chain(runtime.final, final, True)
    same_chain(state(sink, "verify"), final, False)
    check(schema(source) == schema(restored) == schema(sink) == 3,
          "indexed operation does not change the durable format or persist a new default")

print(f"indexed_metadata_cli: {checks} checks passed")
