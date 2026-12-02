"""Exercise explicit IPv6 CLI capability and argument validation before file access."""
from contextlib import contextmanager
import hashlib
import json
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve(strict=True))
capability_only = len(sys.argv) == 3 and sys.argv[2] == "--capability-only"
if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and not capability_only):
    raise RuntimeError("usage: endpoint_cli_tests.py CUPIDCOIN [--capability-only]")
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


def free_port():
    with socket.socket(socket.AF_INET6, socket.SOCK_STREAM) as available:
        available.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        available.bind(("::1", 0))
        return available.getsockname()[1]


@contextmanager
def server(directory, port):
    supplied = f"[0:0:0:0:0:0:0:1]:000{port}"
    expected = f"[::1]:{port}"
    process = subprocess.Popen([binary, "--datadir", str(directory), "serve", supplied],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        readable, _, _ = select.select([process.stdout], [], [], 10)
        line = process.stdout.readline().strip() if readable else ""
        check(line == f"Starting regtest peer listener at {expected}",
              "explicit IPv6 server starts and reports its canonical requested endpoint")
        yield expected
    finally:
        primary_failure = sys.exc_info()[0] is not None
        terminated = process.poll() is None
        killed = False
        if terminated:
            process.terminate()
        try:
            _, error = process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            killed = True
            process.kill()
            _, error = process.communicate(timeout=5)
        expected = process.returncode == 0 or (terminated and process.returncode == -15) or (killed and process.returncode == -9)
        if not expected:
            message = f"endpoint server exited {process.returncode}: {error.strip()}"
            if primary_failure:
                print(message, file=sys.stderr)
            else:
                raise AssertionError(message)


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
    source = root / "source"
    destination = root / "destination"
    address = run(source, "init")
    run(source, "mine", 3)
    original = json.loads(run(source, "info"))
    with server(source, free_port()) as endpoint:
        partial = json.loads(run(destination, "sync", endpoint, "--max-blocks", 1))
        check(partial["stop"] == "block_limit" and partial["new_blocks"] == 1 and partial["height"] == 1,
              "IPv6 CLI synchronization returns resumable limited progress")
        complete = json.loads(run(destination, "sync", endpoint))
        check(complete["stop"] == "complete" and complete["new_blocks"] == 2 and complete["height"] == 3,
              "IPv6 CLI resumes a saved partial chain in a fresh process")
        duplicate = json.loads(run(destination, "sync", endpoint))
        check(duplicate["stop"] == "complete" and duplicate["new_blocks"] == 0,
              "IPv6 CLI preserves known-body idempotence")
    check(json.loads(run(destination, "info"))["tip"] == original["tip"],
          "IPv6 command acceptance persists the source's selected chain")
    return source, address


def invalid_arguments(root):
    existing = root / "existing"
    run(existing, "info")
    (existing / "sentinel").write_bytes(b"preserve endpoint fixture\n")
    before = tree(existing)
    missing_file = root / "no-transaction.bin"
    malformed_file = root / "malformed-transaction.bin"
    malformed_file.write_bytes(b"not a transaction")
    malformed = ["", "localhost:123", "http://127.0.0.1:123", "127.1:123", "127.0.0.01:123",
                 "[::1]", "::1:123", "[::1]:0", "[::1]:+123", "[::1]:65536", "[::1]:123x",
                 "[fe80::1]:123", "[::1%1]:123", "[ff02::1]:123", "255.255.255.255:123",
                 "[::ffff:239.1.2.3]:123", " 127.0.0.1:123", "127.0.0.1:123 "]
    cases = [(command, endpoint) for endpoint in malformed for command in ("serve", "sync")]
    cases += [("sync", endpoint) for endpoint in ("0.0.0.0:123", "[::]:123")]
    cases += [("serve", "[::1]:123", "extra"), ("relay", "[::1]:123"),
              ("sync", "[::1]:123", "--unknown", "1"),
              ("sync", "[::1]:123", "--max-time-ms", "9223372036854775807"),
              ("sync", "[::1]:123", "--max-blocks", "-1"),
              ("sync", "[::1]:123", "--max-bytes", "1", "--max-bytes", "2")]
    for index, arguments in enumerate(cases):
        fresh = root / f"invalid-{index}"
        invoke(fresh, *arguments, success=False)
        check(not fresh.exists(), "invalid network arguments cannot create a data directory")
        invoke(existing, *arguments, success=False)
        check(tree(existing) == before, "invalid network arguments cannot modify an existing directory")
    for index, endpoint in enumerate([*malformed, "0.0.0.0:123", "[::]:123"]):
        fresh = root / f"invalid-relay-{index}"
        missing = invoke(fresh, "relay", endpoint, missing_file, success=False)
        damaged = invoke(fresh, "relay", endpoint, malformed_file, success=False)
        check(missing.stderr == damaged.stderr,
              "invalid relay endpoint is rejected before opening or decoding either transaction file")
        check(not fresh.exists(), "invalid relay cannot create Node or wallet state")


with tempfile.TemporaryDirectory(prefix="cupid-endpoint-cli-") as directory:
    root = Path(directory)
    source, address = capability(root)
    if not capability_only:
        invalid_arguments(root)
        run(source, "mine", 98)
        transaction_file = root / "payment.bin"
        run(source, "create-payment", address, "1.25", "0.00001", transaction_file)
        relay_directory = root / "relay-needs-no-node"
        with server(source, free_port()) as endpoint:
            identifier = run(relay_directory, "relay", endpoint, transaction_file)
            check(len(identifier) == 96 and all(character in "0123456789abcdef" for character in identifier),
                  "IPv6 CLI relay prints the verified transaction identifier")
        check(not relay_directory.exists(), "successful relay does not create Node or wallet state")
        check(json.loads(run(source, "info"))["mempool"] == 1,
              "the real signed IPv6 relay persists at the serving node")
    print(f"endpoint_cli: {checks} checks passed")
