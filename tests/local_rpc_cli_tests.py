"""Exercise the standalone CLI and malformed replies over real local sockets."""
import contextlib
import json
from pathlib import Path
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import time


binary = str(Path(sys.argv[1]).resolve())
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def command(directory, *args, network="regtest"):
    return [binary, "--network", network, "--datadir", str(directory), *map(str, args)]


def run(directory, *args, network="regtest", success=True):
    result = subprocess.run(command(directory, *args, network=network), text=True, capture_output=True, timeout=30)
    check((result.returncode == 0) == success,
          f"{args[0]} returned {result.returncode}: {result.stderr}")
    return result.stdout.strip()


@contextlib.contextmanager
def service(directory, network="regtest"):
    process = subprocess.Popen(command(directory, "rpc-serve", network=network), stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True)
    try:
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline and process.poll() is None:
            result = subprocess.run(command(directory, "rpc-info", network=network), capture_output=True,
                                    text=True, timeout=7)
            if result.returncode == 0:
                break
            time.sleep(0.02)
        else:
            raise AssertionError("RPC service did not become ready")
        yield
    finally:
        process.terminate()
        try:
            _, error = process.communicate(timeout=7)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise AssertionError("RPC service failed to stop")
        check(process.returncode == 0, f"RPC shutdown failed: {error}")
        check(not (directory / "local-rpc.sock").exists(), "RPC shutdown left socket")


def frame(payload):
    return struct.pack("<I", len(payload)) + payload


def malformed_reply(directory, wire, args=("rpc-info",), payload=b"\x01\x01"):
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(str(path))
        path.chmod(0o600)
        listener.listen(1)
        listener.settimeout(5)
        process = subprocess.Popen(command(directory, *args), stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True)
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                request = bytearray()
                while part := peer.recv(4096):
                    request += part
                check(request == frame(payload), "client did not send exactly the expected query")
                peer.sendall(wire)
            output, _ = process.communicate(timeout=7)
            check(process.returncode != 0 and not output, "client accepted malformed reply")
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)
            path.unlink()


with tempfile.TemporaryDirectory(prefix="cupid-rpc-cli-") as temporary:
    root = Path(temporary)
    absent = root / "absent"
    run(absent, "rpc-info", success=False)
    run(absent, "rpc-submit", "missing", success=False)
    run(absent, "--passphrase-fd", 0, "rpc-serve", success=False)
    check(not absent.exists(), "invalid client commands created node directory")

    directory = root / "node"
    alice = run(directory, "--plaintext-regtest", "init")
    bob = run(root / "bob", "--plaintext-regtest", "init")
    run(directory, "mine", 101, alice)
    payment = root / "payment.bin"
    txid = run(directory, "--plaintext-regtest", "create-payment", bob, "1", "0.00001", payment)
    balance = json.loads(run(directory, "watch-balance", alice, bob))
    history = json.loads(run(directory, "watch-history", 1, 1, alice, bob))
    with service(directory):
        path = directory / "local-rpc.sock"
        check(stat.S_ISSOCK(path.stat().st_mode) and stat.S_IMODE(path.stat().st_mode) == 0o600,
              "CLI socket permissions")
        check(json.loads(run(directory, "rpc-info"))["tip_height"] == 101, "RPC CLI info")
        missing = json.loads(run(directory, "rpc-transaction-status", txid))
        check(missing["txid"] == txid and missing["status"] == "unknown" and
              missing["tip_height"] == 101, "RPC reports exact ID absent before admission")
        check(json.loads(run(directory, "rpc-watch-balance", alice, bob)) == balance,
              "RPC CLI watch balance differs from direct query")
        check(json.loads(run(directory, "rpc-watch-history", 1, 1, alice, bob)) == history,
              "RPC CLI watch history differs from direct query")
        page = json.loads(run(directory, "rpc-watch-utxos", 1, alice, bob))
        check(page["cursor"] and len(page["entries"]) == 1, "RPC CLI UTXO page")
        tail = json.loads(run(directory, "rpc-watch-utxos", "--cursor", page["cursor"], 1, alice, bob))
        check(tail["entries"] != page["entries"], "RPC CLI UTXO continuation")
        prepared = root / "unsigned.bin"
        run(directory, "rpc-prepare-payment", alice, bob, "1", "0.00001", prepared)
        check(prepared.is_file(), "RPC CLI prepare did not publish request")
        run(directory, "rpc-submit", payment, success=False)
        run(directory, "rpc-submit", payment, "00" * 48, success=False)
        check(run(directory, "rpc-submit", payment, txid) == txid, "RPC CLI submit acknowledgement")
        check(json.loads(run(directory, "rpc-transaction-status", txid))["status"] == "pending",
              "RPC reports exact transaction pending")
        check(len(json.loads(run(directory, "rpc-watch-pending", alice, bob))["entries"]) == 1,
              "RPC CLI pending query after submit")
    with service(directory):
        check(json.loads(run(directory, "rpc-info"))["pending_count"] == 1,
              "RPC CLI restart did not recover pending state")

    run(directory, "mine", 18, alice)
    confirmed = json.loads(run(directory, "transaction-status", txid))
    check(confirmed["tip_height"] == 119 and confirmed["status"] == "confirmed",
          "exact status finds a confirmation older than the bounded history window")
    with service(directory):
        check(json.loads(run(directory, "rpc-transaction-status", txid)) == confirmed,
              "local and RPC transaction observations agree")

    original, bumped, bumped_again = (root / name for name in ("original.bin", "bumped.bin", "bumped-again.bin"))
    original_id = run(directory, "--plaintext-regtest", "create-payment", bob, "1", "0.00001", original)
    bumped_id = run(directory, "--plaintext-regtest", "create-payment", bob, "1", "0.0001", bumped)
    final_id = run(directory, "--plaintext-regtest", "create-payment", bob, "1", "0.0002", bumped_again)
    run(directory, "submit", original, original_id)
    direct_request, rpc_request = root / "direct-bump.cprq", root / "rpc-bump.cprq"
    direct_bump = json.loads(run(directory, "prepare-pending-fee-bump", original_id, alice, bob,
                                 "1", "0.0001", direct_request, "--single-owner"))
    check(direct_bump["txid"] == bumped_id and direct_bump["request_version"] == 2 and
          direct_bump["change_owner"] == alice and direct_bump["fee"] == "0.00010000",
          "Direct fee bump did not reconstruct the equivalent single-owner payment")
    with service(directory):
        rpc_bump = json.loads(run(directory, "rpc-prepare-pending-fee-bump", original_id, alice, bob,
                                  "1", "0.0001", rpc_request, "--single-owner"))
        check(rpc_bump == direct_bump and rpc_request.read_bytes() == direct_request.read_bytes(),
              "RPC and direct fee preparation did not return the same request")
    run(directory, "replace-pending", bumped, original_id, bumped_id, "0.00009", success=False)
    check(run(directory, "replace-pending", bumped, original_id, bumped_id, "0.0001") == bumped_id,
          "direct CLI acknowledges explicit reviewed replacement")
    with service(directory):
        run(directory, "rpc-submit", bumped_again, final_id, success=False)
        run(directory, "rpc-replace-pending", bumped_again, bumped_id, final_id, "0.00019", success=False)
        check(run(directory, "rpc-replace-pending", bumped_again, bumped_id, final_id, "0.0002") == final_id,
              "RPC CLI acknowledges second explicit reviewed replacement")
        check(json.loads(run(directory, "rpc-transaction-status", original_id))["status"] == "unknown" and
              json.loads(run(directory, "rpc-transaction-status", bumped_id))["status"] == "unknown" and
              json.loads(run(directory, "rpc-transaction-status", final_id))["status"] == "pending",
              "RPC CLI reports old IDs removed and the reviewed replacement pending")
    check((directory / "mempool.dat").read_bytes() == struct.pack("<II", 1, bumped_again.stat().st_size) +
          bumped_again.read_bytes(), "replacement persists exactly the signed input file")

    for network, other in (("private-test", "testnet-v1"), ("testnet-v1", "private-test")):
        scoped = root / network
        with service(scoped, network):
            selected = json.loads(run(scoped, "rpc-info", network=network))
            check(selected["tip_height"] == 0 and selected["pending_count"] == 0,
                  "standalone RPC opened a new profile")
            observation = json.loads(run(scoped, "rpc-transaction-status", txid, network=network))
            check(observation["tip"] == selected["tip"] and observation["status"] == "unknown",
                  "transaction lookup uses the selected profile")
            run(scoped, "rpc-info", network=other, success=False)
        verified = json.loads(run(scoped, "verify", network=network))
        check(verified["network"] == network and verified["tip"] == selected["tip"],
              "standalone RPC selected the expected profile genesis")

    fake = root / "fake"
    fake.mkdir(mode=0o700)
    valid = b"\x01\x01\x00" + b"\x11" * 48 + struct.pack("<QQ", 1, 0)
    for wire in (
        frame(b"\x02\x01\x00"),
        frame(b"\x01\x02\x00"),
        frame(b"\x01\x01\x02"),
        frame(b"\x01\x01\x01\x00"),
        frame(valid + b"\x00"),
        frame(valid) + b"\x00",
        frame(valid[:-1]),
        frame(valid[:-8] + struct.pack("<Q", 257)),
        struct.pack("<I", 0xffffffff),
        struct.pack("<I", len(valid)) + valid[:-1],
    ):
        malformed_reply(fake, wire)

    status_request = bytes((1, 13)) + bytes.fromhex(txid)
    status_header = bytes((1, 13, 0)) + bytes.fromhex(txid) + b"\x11" * 48
    for payload in (status_header[:3] + b"\x22" * 48 + status_header[51:] + struct.pack("<QB", 1, 1),
                    status_header + struct.pack("<QB", 1, 3),
                    status_header + struct.pack("<QB", 0, 2),
                    status_header + struct.pack("<QB", 1, 1) + b"\x00"):
        malformed_reply(fake, frame(payload), ("rpc-transaction-status", txid), status_request)

    substituted = direct_request.read_bytes()
    version_three = substituted[:4] + struct.pack("<I", 3) + substituted[8:]
    discarded = root / "substituted-bump.cprq"
    malformed_reply(fake, frame(bytes((1, 24, 0)) + version_three),
                    ("rpc-prepare-pending-fee-bump", original_id, alice, bob, "1", "0.001", discarded),
                    bytes((1, 24)) + bytes.fromhex(original_id))
    check(not discarded.exists(), "RPC client published a replacement for the wrong pending ID")

print(f"{checks} local RPC CLI checks passed")
