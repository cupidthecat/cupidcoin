"""Collect live private indexes through authenticated local sockets."""
from contextlib import contextmanager
import json
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time


binary = str(Path(sys.argv[1]).resolve(strict=True))
checks = 0
operation = 18
fields = ("roots_verified", "nodes_retained", "nodes_removed", "file_bytes_before",
          "file_bytes_after", "reusable_bytes_before", "reusable_bytes_after")


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def command(directory, *args, network="regtest"):
    return [binary, "--network", network, "--datadir", str(directory), *map(str, args)]


def invoke(directory, *args, network="regtest", success=True):
    result = subprocess.run(command(directory, *args, network=network), text=True,
                            capture_output=True, timeout=30)
    check((result.returncode == 0) == success,
          f"{args}: unexpected exit {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def data(directory, *args, **kwargs):
    return json.loads(invoke(directory, *args, **kwargs))


def endpoint():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return f"127.0.0.1:{probe.getsockname()[1]}"


@contextmanager
def service(directory, *args, network="regtest", runtime=True):
    process = subprocess.Popen(command(directory, *args, network=network), text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        prefix = "Running " if runtime else "Starting "
        check(ready and process.stdout.readline().startswith(prefix), "service became ready")
        yield
    finally:
        if process.poll() is None:
            process.terminate()
        try:
            _, error = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise AssertionError("collection fixture service did not stop")
        allowed = (0,) if runtime else (0, -signal.SIGTERM)
        check(process.returncode in allowed, f"service shutdown failed: {error}")
        if runtime:
            check(not (directory / "local-rpc.sock").exists(), "runtime removed its socket")


def wait_tip(directory, expected):
    until = time.monotonic() + 20
    while time.monotonic() < until:
        observed = data(directory, "rpc-info")
        if observed["tip"] == expected:
            return observed
        time.sleep(0.02)
    raise AssertionError("live node did not finish its fixture download")


def frame(payload):
    return struct.pack("<I", len(payload)) + payload


def receive(peer):
    result = bytearray()
    while part := peer.recv(4096):
        result += part
    return bytes(result)


def raw_request(directory, payload):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
        peer.settimeout(5)
        peer.connect(str(directory / "local-rpc.sock"))
        peer.sendall(frame(payload))
        peer.shutdown(socket.SHUT_WR)
        return receive(peer)


def fake_reply(directory, payload, *, network="regtest", wait=1, delay=0, success=False):
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(str(path))
        path.chmod(0o600)
        listener.listen(1)
        listener.settimeout(5)
        process = subprocess.Popen(command(directory, "rpc-collect-private-indexes", wait,
                                           network=network), text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                request = receive(peer)
                version = 1 if network == "regtest" else 2
                check(request[4:6] == bytes((version, operation)), "client selected collection protocol")
                check(len(request) == (6 if version == 1 else 58), "collection has no request fields")
                check(struct.unpack_from("<I", request)[0] == len(request) - 4,
                      "client sent exactly one frame")
                time.sleep(delay)
                try:
                    peer.sendall(payload(request) if callable(payload) else frame(payload))
                except (BrokenPipeError, ConnectionResetError):
                    check(delay > wait and not success, "only the deliberate timeout closed early")
            output, _ = process.communicate(timeout=5)
            check((process.returncode == 0) == success, "client enforced the typed collection result")
            if success:
                check(json.loads(output)["owner"]["roots_verified"] == 1, "client decoded collection fields")
            else:
                check(not output, "client printed no unvalidated collection result")
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)
            path.unlink()


with tempfile.TemporaryDirectory(prefix="cupid-private-collection-cli-") as temporary:
    root = Path(temporary)
    missing = root / "missing"
    for args in (("0",), ("301",), ("-1",), ("not-a-number",), ("1", "extra")):
        invoke(missing, "rpc-collect-private-indexes", *args, success=False)
        check(not missing.exists(), "invalid waits leave the data directory absent")
    invoke(missing, "rpc-collect-private-indexes", success=False)
    check(not missing.exists(), "collection cannot initialize a node directory")

    source = root / "source"
    owner = invoke(source, "owner-address", "5a" * 48)
    expected = data(source, "mine", 32, owner)
    source_endpoint = endpoint()
    with service(source, "serve", source_endpoint, runtime=False):
        for mode in ((), ("--disk-selected-state",), ("--indexed-chain-metadata",),
                     ("--disk-selected-state", "--indexed-chain-metadata")):
            directory = root / ("mode-" + str(len(mode)) + ("-metadata" if mode and "metadata" in mode[0] else ""))
            data(directory, "info")
            data(directory, "enable-branch-state")
            with service(directory, *mode, "run", "--connect", source_endpoint, "--local-rpc",
                         "--refresh-ms", 250, "--retry-initial-ms", 100, "--retry-max-ms", 500):
                before = wait_tip(directory, expected["tip"])
                # Trailing input is rejected before collection or any state change.
                check(raw_request(directory, bytes((1, operation, 0))) == frame(bytes((1, operation, 1))),
                      "server rejected extra collection request fields")
                if not mode:
                    invoke(directory, "rpc-collect-private-indexes", success=False)
                else:
                    report = data(directory, "rpc-collect-private-indexes")
                    check(set(report) == {"owner", "metadata"}, "report names each private index")
                    for name, flag in (("owner", "--disk-selected-state"),
                                       ("metadata", "--indexed-chain-metadata")):
                        value = report[name]
                        check((value is not None) == (flag in mode), "report matches enabled indexes")
                        if value is None:
                            continue
                        check(set(value) == set(fields), "collection reports all bounded counters")
                        check(value["roots_verified"] > 0 and value["nodes_retained"] > 0,
                              "collection authenticated the live state")
                        check(value["nodes_removed"] > 0, "live import created obsolete paths to reclaim")
                        check(value["file_bytes_after"] >= value["reusable_bytes_after"],
                              "reusable pages stay within the private file")
                        if name == "owner":
                            check(value["nodes_retained"] == 2 * expected["utxos"] - 1,
                                  "owner collection retains exactly one complete binary tree")
                    repeated = data(directory, "rpc-collect-private-indexes", 1)
                    for name in ("owner", "metadata"):
                        if repeated[name] is not None:
                            check(repeated[name]["nodes_removed"] == 0 and
                                  repeated[name]["nodes_retained"] == report[name]["nodes_retained"],
                                  "repeated maintenance preserves already collected state")
                check(data(directory, "rpc-info") == before, "collection preserves tip and pending state")
            verified = data(directory, "verify")
            check(verified["tip"] == expected["tip"] and verified["utxos"] == expected["utxos"],
                  "ordinary reopen independently verifies the maintained node")

    scoped = root / "scoped"
    data(scoped, "info", network="private-test")
    data(scoped, "enable-branch-state", network="private-test")
    with service(scoped, "--disk-selected-state", "--indexed-chain-metadata", "run",
                 "--listen", endpoint(), "--local-rpc", network="private-test"):
        report = data(scoped, "rpc-collect-private-indexes", network="private-test")
        check(report["owner"]["nodes_retained"] == 0 and report["metadata"]["roots_verified"] > 0,
              "scoped collection handles the empty selected ledger")
        invoke(scoped, "rpc-collect-private-indexes", network="testnet-v1", success=False)
        invoke(scoped, "rpc-collect-private-indexes", success=False)
        data(scoped, "rpc-info", network="private-test")

    fake = root / "fake"
    fake.mkdir(mode=0o700)
    counters = struct.pack("<7Q", 1, 3, 4, 8192, 8192, 0, 4096)
    valid = bytes((1, operation, 0, 1)) + counters + b"\x00"
    invalid = [
        bytes((2, operation, 0)), bytes((1, operation + 1, 0)), bytes((1, operation, 2)),
        bytes((1, operation, 1, 0)), bytes((1, operation, 0, 0, 0)),
        bytes((1, operation, 0, 2)), valid + b"\x00", valid[:-1],
    ]
    for values in ((0, 3, 4, 8192, 8192, 0, 4096),
                   (1, 2**64 - 1, 1, 8192, 8192, 0, 4096),
                   (1, 3, 4, 8192, 8192, 8193, 0),
                   (1, 3, 4, 8192, 8192, 0, 8193)):
        invalid.append(bytes((1, operation, 0, 1)) + struct.pack("<7Q", *values) + b"\x00")
    for payload in invalid:
        fake_reply(fake, payload)
    fake_reply(fake, lambda _: frame(valid) + b"\x00")
    fake_reply(fake, lambda _: struct.pack("<I", 118))
    fake_reply(fake, valid, delay=0.1, success=True)
    fake_reply(fake, valid, delay=1.2)
    for offset in (6, 10):
        def wrong_scope(request, offset=offset):
            scope = bytearray(request[6:58])
            scope[offset - 6] ^= 1
            return frame(bytes((2, operation, 0)) + scope + valid[3:])
        fake_reply(fake, wrong_scope, network="private-test")

print(f"private_index_collection_cli: {checks} checks passed")
