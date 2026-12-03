"""Exercise distinct, disposable network profiles through independent node processes."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import select
import signal
import socket
import subprocess
import sys
import tempfile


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
def service(directory, address, network="private-test"):
    process = subprocess.Popen([binary, "--network", network, "--datadir", str(directory),
                                "run", "--listen", address],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 15)
        check(bool(ready), "peer service readiness deadline")
        check(process.stdout.readline().decode().strip() ==
              f"Running {network} peer service with 1 listener(s) and 0 configured peer(s)",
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


with tempfile.TemporaryDirectory(prefix="cupid-private-test-") as temporary:
    root = Path(temporary)
    env = dict(os.environ, XDG_DATA_HOME=str(root / "xdg"))
    reg_genesis = info(None, network=None, env=env)
    private_genesis = info(None, env=env)
    check(reg_genesis["network"] == "regtest" and private_genesis["network"] == "private-test",
          "explicit and default profiles have different names")
    check(reg_genesis["tip"] != private_genesis["tip"], "genesis IDs are distinct")
    check(reg_genesis["height"] == private_genesis["height"] == 0, "both profiles start empty")
    check((root / "xdg/cupidcoin/regtest/chainstate.sqlite").is_file() and
          (root / "xdg/cupidcoin/private-test/chainstate.sqlite").is_file(),
          "default profile directories are distinct")
    rejected = root / "rejected"
    for args in [("init",), ("hd-init", root / "vault"), ("balance",), ("mine", 1),
                 ("--plaintext-regtest", "info"), ("--passphrase-fd", 0, "info"),
                 ("--network", "regtest", "info")]:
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
    final = json.loads(invoke(a, "mine", 1, payer))
    check(final["height"] == 103, "re-mined payment after partition")
    with service(a, address):
        limited = json.loads(invoke(c, "sync", address, "--max-blocks", 2))
        check(limited["height"] == 2 and limited["stop"] != "complete",
              "third peer persists partial download")
        check(sync(c, address)["height"] == 103, "third peer resumes after process restart")
        check(sync(b, address)["height"] == 103, "second peer converges")
    for peer in (a, b, c):
        check(json.loads(invoke(peer, "verify"))["tip"] == final["tip"],
              "full private-chain verification converges")
        check(json.loads(invoke(peer, "balance", recipient))["confirmed"] == "1.00000000",
              "confirmed private payment agrees on all three peers")
    invoke(reg, "verify", network="regtest")

print(f"{checks} private network profile checks passed")
