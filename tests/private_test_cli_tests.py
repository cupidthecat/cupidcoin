"""Exercise distinct, disposable network profiles through independent node processes."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time


binary, fixture = (str(Path(arg).resolve(strict=True)) for arg in sys.argv[1:])
checks = 0


def check(condition, reason):
    global checks
    if not condition:
        raise AssertionError(reason)
    checks += 1


def invoke(directory, *args, network="private-test", success=True, env=None):
    command = [binary]
    if network is not None:
        command += ["--network", network]
    if directory is not None:
        command += ["--datadir", str(directory)]
    result = subprocess.run(command + list(map(str, args)), text=True, capture_output=True,
                            timeout=60, env=env)
    check((result.returncode == 0) == success,
          f"{command} {args}: unexpected result {result.returncode}: {result.stderr}")
    return result.stdout.strip()


def info(directory, **kwargs):
    return json.loads(invoke(directory, "info", **kwargs))


def endpoint():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", 0))
        return f"127.0.0.1:{probe.getsockname()[1]}"


@contextmanager
def service(directory, address, network="private-test", *, connect=()):
    command = [binary, "--network", network, "--datadir", str(directory),
               "run", "--listen", address]
    for peer in connect:
        command += ["--connect", peer]
    if connect:
        command += ["--refresh-ms", "250", "--retry-initial-ms", "100", "--retry-max-ms", "500"]
    process = subprocess.Popen(command,
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 15)
        check(bool(ready), "peer service readiness deadline")
        check(process.stdout.readline().decode().strip() ==
              f"Running {network} peer service with 1 listener(s) and {len(connect)} configured peer(s)",
              "service announces the selected network")
        yield
    finally:
        if process.poll() is None:
            process.send_signal(signal.SIGTERM)
        try:
            out, err = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate()
            raise AssertionError("private peer ignored shutdown")
        check(process.returncode == 0, f"peer shutdown failed: {err.decode(errors='replace')}")
        check(f"Stopped {network} peer service" in out.decode(), "peer reports graceful stop")


def sync(directory, address, **kwargs):
    return json.loads(invoke(directory, "sync", address, **kwargs))


def pending_records(directory):
    """Read the atomically published pool without opening the running Node."""
    try:
        raw = (directory / "mempool.dat").read_bytes()
    except FileNotFoundError:
        return set()
    check(4 <= len(raw) <= 8_388_608, "bounded complete pending file")
    count, = struct.unpack_from("<I", raw)
    check(count <= 256, "bounded pending transaction count")
    position = 4
    result = set()
    for _ in range(count):
        size, = struct.unpack_from("<I", raw, position)
        position += 4
        check(41 <= size <= 1_048_576 and position + size <= len(raw), "complete pending record")
        result.add(raw[position:position + size])
        position += size
    check(position == len(raw) and len(result) == count, "exact distinct pending records")
    return result


def wait_pending(directory, expected):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if pending_records(directory) == expected:
            return
        time.sleep(0.05)
    raise AssertionError(f"automatic propagation did not reach {directory.name}")


def genesis_id(network, timestamp):
    """Independent fixed-width empty-genesis encoder and easy-target search."""
    def tagged(tag, data):
        return hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + data).digest()

    merkle = tagged(b"CupidCoin/merkle-root/v1", struct.pack("<I", 0))
    prefix = struct.pack("<II", 1, network) + bytes(48) + merkle
    prefix += struct.pack("<QIQ", timestamp, 0x300fffff, 0)
    target = 0x0fffff << (8 * (0x30 - 3))
    for nonce in range(10_000):
        digest = tagged(b"CupidCoin/block/v1", prefix + struct.pack("<Q", nonce))
        if int.from_bytes(digest, "big") <= target:
            return digest.hex()
    raise AssertionError("fixture genesis search exceeded its bound")


with tempfile.TemporaryDirectory(prefix="cupid-private-test-") as temporary:
    root = Path(temporary)
    env = dict(os.environ, XDG_DATA_HOME=str(root / "xdg"))
    reg_genesis = info(None, network=None, env=env)
    private_genesis = info(None, env=env)
    check(reg_genesis["network"] == "regtest" and private_genesis["network"] == "private-test",
          "explicit and default profiles have different names")
    check(reg_genesis["tip"] != private_genesis["tip"], "genesis IDs are distinct")
    check(reg_genesis["tip"] == genesis_id(0x43555052, 1796169600) ==
          "02a5441bc37454fc121e0a1c3a0a29410a6e1cacdd499f663be8dac4838869c41d21296d34cf4820f98b1b5dad8da02f",
          "regtest genesis identity remains fixed")
    check(private_genesis["tip"] == genesis_id(0x43555049, 1796169601) ==
          "0a4411e50b429d6adcf2a2f4408c82aacac20e91ddab04ec3844152daeb9c934adc6dcc960077745ece7657130483340",
          "private fixture genesis matches independent encoding")
    check(reg_genesis["height"] == private_genesis["height"] == 0, "both profiles start empty")
    check((root / "xdg/cupidcoin/regtest/chainstate.sqlite").is_file() and
          (root / "xdg/cupidcoin/private-test/chainstate.sqlite").is_file(),
          "default profile directories are distinct")
    rejected = root / "rejected"
    for args in [("init",), ("hd-migrate-payment", root / "legacy", root / "vault", 1, 0, root / "tx"),
                 ("balance",), ("mine", 1),
                 ("--plaintext-regtest", "info"), ("--passphrase-fd", 0, "info"),
                 ("--network", "regtest", "info"), ("rpc-info",), ("rpc-serve",),
                 ("run", "--listen", "127.0.0.1:18451", "--local-rpc")]:
        invoke(rejected, *args, success=False)
    invoke(rejected, "info", network="mainnet", success=False)
    check(not rejected.exists(), "unsupported profiles and wallet operations create no files")

    generated = subprocess.run([fixture, str(root)], text=True, capture_output=True, timeout=120)
    check(generated.returncode == 0, f"fixture failed: {generated.stderr}")
    payer, recipient, txid = generated.stdout.splitlines()[0].split()
    reg_payer, _, _ = generated.stdout.splitlines()[1].split()
    a, b, c, reg = (root / name for name in ("private", "peer-b", "peer-c", "regtest"))
    tx = root / "private.tx"
    reg_tx = root / "regtest.tx"
    original = info(a)
    check(original["height"] == 100 and info(reg, network="regtest")["height"] == 100,
          "both independently signed fixtures have mature test funds")
    check(payer.startswith("cpvt1") and reg_payer.startswith("cprt1"),
          "payment addresses encode their selected profile")
    encoded = invoke(None, "owner-address", "a5" * 48)
    check(encoded.startswith("cpvt1") and len(encoded) == 89, "public commitment conversion")
    invoke(rejected, "mine", 1, reg_payer, success=False)
    invoke(rejected, "balance", reg_payer, success=False)
    invoke(rejected, "submit", reg_tx, success=False)
    invoke(rejected, "relay", "127.0.0.1:1", reg_tx, success=False)
    check(not rejected.exists(), "cross-profile wallet and transaction input rejected before opening data")
    invoke(a, "info", network="regtest", success=False)
    invoke(reg, "reindex", success=False)
    check(info(a) == original, "incorrect profile did not change existing chainstate")
    invoke(a, "import-block", root / "regtest.block", success=False)
    invoke(reg, "import-block", root / "private.block", network="regtest", success=False)
    check(info(a) == original, "cross-profile block import did not change selected state")

    address = endpoint()
    with service(a, address):
        check(sync(b, address)["height"] == 100, "second private node synchronizes to fixture")
        invoke(reg, "sync", address, network="regtest", success=False)
        invoke(None, "relay", address, reg_tx, network="regtest", success=False)
        check(invoke(None, "relay", address, tx, txid) == txid, "private peer accepts signed relay")
    check(info(a)["mempool"] == 1, "private relay survives a service restart")
    check(info(reg, network="regtest")["mempool"] == 0, "regtest pool remains separate")
    first = json.loads(invoke(a, "mine", 1, payer))
    check(first["height"] == 101 and first["mempool"] == 0, "private miner confirms the payment")
    check(json.loads(invoke(a, "balance", recipient))["confirmed"] == "1.00000000",
          "confirmed recipient balance")

    # Partition the synchronized nodes, then let B's competing work win.
    alternate = json.loads(invoke(b, "mine", 2, payer))
    check(alternate["height"] == 102 and alternate["tip"] != first["tip"],
          "independent partition builds a competing branch")
    with service(b, address):
        check(sync(a, address)["height"] == 102, "more-work private partition replaces selected branch")
    check(info(a)["tip"] == alternate["tip"] and info(a)["mempool"] == 1,
          "disconnected eligible private payment returns to pending")
    check(json.loads(invoke(a, "balance", recipient))["confirmed"] == "0.00000000",
          "reorganization removes disconnected confirmed receipt")
    # Bring the independent third node to the common selected branch without
    # importing any payment into its pool. Preserve the bounded-sync restart
    # check before exercising automatic gossip across a directed cycle.
    with service(b, address):
        limited = json.loads(invoke(c, "sync", address, "--max-blocks", 2))
        check(limited["height"] == 2 and limited["stop"] != "complete",
              "third peer persists partial download")
        check(sync(c, address)["height"] == 102, "third peer resumes after process restart")
    check(info(b)["mempool"] == info(c)["mempool"] == 0, "receivers start without pending payments")
    addresses = set()
    while len(addresses) < 4:
        addresses.add(endpoint())
    a_address, b_address, c_address, reg_address = sorted(addresses)
    first_record = tx.read_bytes()
    second_tx = root / "private-second.tx"
    second_record = second_tx.read_bytes()
    second_id = (root / "private-second.id").read_bytes().hex()
    both = {first_record, second_record}
    # B and C must receive the recovered payment solely via automatic
    # propagation. Regtest is deliberately also a configured destination:
    # its incompatible greeting must not lead to cross-profile admission.
    with service(reg, reg_address, network="regtest"), \
            service(b, b_address, connect=(c_address,)), \
            service(a, a_address, connect=(b_address, reg_address)):
        with service(c, c_address, connect=(a_address,)):
            wait_pending(b, {first_record})
            wait_pending(c, {first_record})
            check(pending_records(a) == {first_record}, "cycle does not duplicate recovered payment")
        check(info(c)["mempool"] == 1, "receiver preserves automatic admission after shutdown")
        # While C is offline, admit a distinct signed transaction at B over
        # the existing private-network TCP protocol. After C reconnects,
        # automatic propagation must carry it through C back to A.
        check(invoke(None, "relay", b_address, second_tx, second_id) == second_id,
              "live private TCP admission acknowledges the second payment")
        wait_pending(b, both)
        check(pending_records(a) == {first_record}, "offline directed hop has not delivered second payment")
        with service(c, c_address, connect=(a_address,)):
            wait_pending(c, both)
            wait_pending(a, both)
            check(invoke(None, "relay", b_address, second_tx, second_id) == second_id,
                  "private duplicate admission remains idempotent")
            check(pending_records(b) == both, "duplicate does not add a second pending record")
    for peer in (a, b, c):
        check(info(peer)["mempool"] == 2 and pending_records(peer) == both,
              "independent private peers persisted exactly the two automatically propagated payments")
    check(info(reg, network="regtest")["mempool"] == 0,
          "automatic private gossip did not enter the regtest pool")
    final = json.loads(invoke(a, "mine", 1, payer))
    check(final["height"] == 103 and final["mempool"] == 0, "recovered and live payments confirmed")
    with service(a, address):
        check(sync(c, address)["height"] == 103, "third peer confirms both propagated payments")
        check(sync(b, address)["height"] == 103, "second peer converges")
    for peer in (a, b, c):
        check(json.loads(invoke(peer, "verify"))["tip"] == final["tip"],
              "full private-chain verification converges")
        check(info(peer)["mempool"] == 0, "confirmation clears both pending records")
        check(json.loads(invoke(peer, "balance", recipient))["confirmed"] == "3.00000000",
              "confirmed private payments agree on all three peers")
    invoke(reg, "verify", network="regtest")

print(f"{checks} private network profile checks passed")
