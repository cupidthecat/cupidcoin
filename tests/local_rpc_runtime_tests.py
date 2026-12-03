"""Exercise RPC and TCP sessions on one regtest Node owner."""
from contextlib import contextmanager
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time


binary = str(Path(sys.argv[1]).resolve())
password = "disposable local RPC signing password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def command(directory, *args, secret=None):
    options = [] if secret is None else ["--passphrase-fd", "0"]
    return [binary, "--datadir", str(directory), *options, *map(str, args)]


def run(directory, *args, secret=None, success=True, timeout=30):
    result = subprocess.run(command(directory, *args, secret=secret),
                            input=secret or "", text=True, capture_output=True, timeout=timeout)
    check((result.returncode == 0) == success,
          f"{args[0]} returned {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def data(directory, *args, **kwargs):
    return json.loads(run(directory, *args, **kwargs))


def endpoint():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return f"127.0.0.1:{probe.getsockname()[1]}"


@contextmanager
def runtime(directory, *arguments):
    process = subprocess.Popen(command(directory, "run", *arguments), text=True,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        check(ready and process.stdout.readline().startswith("Running regtest peer service"),
              "runtime failed to bind its listeners")
        yield
    finally:
        if process.poll() is None:
            process.terminate()
        try:
            _, error = process.communicate(timeout=7)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise AssertionError("runtime did not stop")
        check(process.returncode == 0, f"runtime shutdown failed: {error}")
        check(not (directory / "local-rpc.sock").exists(), "runtime left an RPC socket")


def wait_height(directory, height):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        info = data(directory, "rpc-info")
        if info["tip_height"] == height:
            return info
        time.sleep(0.02)
    raise AssertionError("outbound peer sync did not reach expected height")


def frame(payload):
    return struct.pack("<I", len(payload)) + payload


def receive_all(peer):
    reply = bytearray()
    while part := peer.recv(4096):
        reply += part
    return bytes(reply)


def raw_request(directory, wire):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
        peer.settimeout(3)
        peer.connect(str(directory / "local-rpc.sock"))
        peer.sendall(wire)
        peer.shutdown(socket.SHUT_WR)
        return receive_all(peer)


def fake_reply(directory, args, wire, operation):
    """The fake process has the correct UID but returns an invalid typed reply."""
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(str(path))
        path.chmod(0o600)
        listener.listen(1)
        listener.settimeout(5)
        process = subprocess.Popen(command(directory, *args), text=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                request = receive_all(peer)
                check(len(request) >= 6 and request[4:6] == bytes([1, operation]),
                      "client used wrong protocol operation")
                peer.sendall(wire)
            output, _ = process.communicate(timeout=7)
            check(process.returncode != 0 and not output, "client accepted invalid typed reply")
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)
            path.unlink()


with tempfile.TemporaryDirectory(prefix="cupid-rpc-runtime-") as temporary:
    root = Path(temporary)
    source, target, offline = root / "source", root / "target", root / "offline"
    wallet = root / "vault" / "alice.chd"
    run(offline, "hd-init", wallet, secret=password * 2)
    owners = [data(offline, "hd-address", wallet, "receive", secret=password)["address"] for _ in range(2)]
    change, other_change = [data(offline, "hd-address", wallet, "change", secret=password)["address"]
                            for _ in range(2)]
    foreign = run(source, "--plaintext-regtest", "init")
    for owner in owners:
        run(source, "mine", 1, owner)
    run(source, "mine", 101, foreign)
    relay_file = root / "relay.bin"
    relay_id = run(source, "--plaintext-regtest", "create-payment", foreign, "1", "0.00001", relay_file)
    source_endpoint, target_endpoint = endpoint(), endpoint()
    while target_endpoint == source_endpoint:
        target_endpoint = endpoint()
    request, signed = root / "request.cprq", root / "signed.bin"
    wrong_change = root / "wrong-change.cprq"
    options = ("--listen", target_endpoint, "--connect", source_endpoint, "--local-rpc")

    with runtime(source, "--listen", source_endpoint):
        # Stage the third node one block behind. A full 103-block download can
        # exceed the deliberately short local socket deadline even without RPC.
        sync_client = root / "sync-client"
        initial = data(sync_client, "sync", source_endpoint, "--max-blocks", 102)
        check(initial["new_blocks"] == 102 and initial["height"] == 102,
              "could not stage one-block synchronization fixture")
        with runtime(target, *options):
            info = wait_height(target, 103)
            check(data(target, "rpc-fee-observe", 16, info["tip"])["status"] == "no_data",
                  "empty selected blocks returned a fee rate")
            run(target, "rpc-fee-observe", 17, success=False)
            run(target, "rpc-fee-observe", 1, "00" * 48, success=False)
            check(raw_request(target, frame(b"\x01\x08")) == frame(b"\x01\x08\x01"),
                  "truncated multi-owner request was not rejected")
            check(raw_request(target, frame(b"\x01\x09" + struct.pack("<Q", 1) + b"\x02")) ==
                  frame(b"\x01\x09\x01"), "invalid fee tip flag was not rejected")
            # A slow RPC peer holds a partial frame without EOF. TCP peers must
            # still sync and relay while it remains open, before the 5s deadline.
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as slow:
                slow.connect(str(target / "local-rpc.sock"))
                slow.sendall(b"\x02\x00")
                sync_process = subprocess.Popen(command(sync_client, "sync", target_endpoint),
                                                text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
                try:
                    check(run(root / "relay-client", "relay", target_endpoint, relay_file, relay_id,
                              timeout=4) == relay_id, "TCP relay blocked behind partial RPC request")
                    output, error = sync_process.communicate(timeout=4)
                    check(sync_process.returncode == 0 and json.loads(output)["new_blocks"] == 1,
                          f"TCP sync blocked behind partial RPC request: {error}")
                    slow.setblocking(False)
                    try:
                        slow.recv(1)
                    except BlockingIOError:
                        pass
                    else:
                        raise AssertionError("slow RPC peer closed before TCP work completed")
                finally:
                    if sync_process.poll() is None:
                        sync_process.kill()
                        sync_process.communicate(timeout=5)
            check(data(target, "rpc-info")["pending_count"] == 1, "relay admission not visible through RPC")
            txid = run(target, "rpc-hd-prepare-payment", change, foreign, "60", "0.001",
                       request, *owners, change)
            run(target, "rpc-hd-prepare-payment", other_change, foreign, "60", "0.001",
                wrong_change, *owners, other_change)
            review = data(offline, "inspect-payment", request)
            check(review["txid"] == txid and review["request_version"] == 3 and
                  len({item["owner"] for item in review["inputs"]}) == 2,
                  "RPC did not return authenticated multi-owner input set")
            run(offline, "hd-sign-payment", wallet, 0, request, txid, foreign, "60", "0.001",
                signed, secret=password)
            check(run(target, "rpc-submit", signed, txid) == txid, "multi-owner RPC submission failed")
            check(data(target, "rpc-info")["pending_count"] == 2, "RPC submission not admitted")
            check(len(data(target, "rpc-watch-pending", *owners, change)["entries"]) == 1,
                  "multi-owner pending query failed")
            # Stop with an unfinished connection. The owner should wake on its
            # normal stop pipe rather than waiting for this peer's deadline.
            stalled = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            stalled.connect(str(target / "local-rpc.sock"))
            stalled.sendall(b"\x02")
        stalled.close()
        with runtime(target, *options):
            check(data(target, "rpc-info")["pending_count"] == 2, "restart lost durable pending payments")

    run(target, "mine", 1, foreign)
    direct = data(target, "fee-observe", 1)
    check(direct["status"] == "low_sample" and direct["transactions"] == 2 and
          direct["total_fee_units"] == 101000, "confirmed fee fixture is wrong")
    with runtime(target, "--listen", target_endpoint, "--local-rpc"):
        check(data(target, "rpc-fee-observe", 1) == direct, "RPC fee observation differs from direct query")

    fake = root / "fake"
    fake.mkdir(mode=0o700)
    destination = root / "rejected.cprq"
    args = ("rpc-hd-prepare-payment", change, foreign, "60", "0.001", destination, *owners, change)
    # The request is structurally valid, with valid parent hashes, but change
    # belongs to another path. The client must reject before publishing it.
    fake_reply(fake, args, frame(b"\x01\x08\x00" + wrong_change.read_bytes()), 8)
    check(not destination.exists(), "wrong-change response was published")
    altered = bytearray(request.read_bytes())
    unsigned_length = struct.unpack_from("<I", altered, 8)[0]
    first_parent = 12 + unsigned_length + 8
    altered[first_parent + 41] ^= 1
    fake_reply(fake, args, frame(b"\x01\x08\x00" + altered), 8)
    check(not destination.exists(), "falsified parent amount was published")
    fee_reply = (b"\x01\x09\x00" + bytes.fromhex(direct["tip"]) +
                 struct.pack("<6Q", direct["tip_height"], 1, 1, direct["transactions"],
                             direct["total_fee_units"], direct["total_bytes"]) +
                 b"\x01" + struct.pack("<Q", direct["rate_per_kb"] + 1) + b"\x01")
    fake_reply(fake, ("rpc-fee-observe", 1), frame(fee_reply), 9)

print(f"{checks} concurrent local RPC runtime checks passed")
