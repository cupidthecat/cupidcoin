"""Exercise the installed command shape, integer amounts and a real payment."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve())
checks = 0


def check(condition, reason):
    global checks
    if not condition:
        raise AssertionError(reason)
    checks += 1


def run(directory, *arguments, success=True, environment=None):
    result = subprocess.run(
        [binary, "--datadir", str(directory), *map(str, arguments)],
        text=True, capture_output=True, timeout=30, env=environment,
    )
    if success and result.returncode:
        raise AssertionError(f"{arguments[0]} failed: {result.stderr.strip()}")
    if not success and result.returncode == 0:
        raise AssertionError(f"{arguments[0]} unexpectedly succeeded")
    return result.stdout.strip()


with tempfile.TemporaryDirectory(prefix="cupid-cli-") as root:
    alice = Path(root) / "nested" / "alice"
    bob = Path(root) / "bob"
    clean_environment = os.environ.copy()
    clean_environment.pop("HOME", None)
    clean_environment.pop("XDG_DATA_HOME", None)
    alice_address = run(alice, "init", environment=clean_environment)
    bob_address = run(bob, "init")
    check(len(alice_address) == 112 and alice_address.startswith("cpr1"), "address form")
    check(run(alice, "init") == alice_address, "init preserves the existing key")
    check(run(alice, "address") == alice_address, "wallet reload")
    check((alice / "wallet.pem").stat().st_mode & 0o077 == 0, "wallet permissions")
    check(json.loads(run(alice, "info"))["height"] == 0, "initial genesis")
    mined = json.loads(run(alice, "mine", "101"))
    check(mined["height"] == 101, "mine command count")
    txid = run(alice, "send", bob_address, "1.25", "0.00001")
    check(len(txid) == 96, "signed payment identifier")
    check(json.loads(run(alice, "info"))["mempool"] == 1, "pending payment persists")
    run(alice, "mine", "1")
    balance = json.loads(run(alice, "balance", bob_address))
    check(balance["confirmed"] == "1.25000000", "exact decimal recipient balance")
    info = json.loads(run(alice, "info"))
    verified = json.loads(run(alice, "verify"))
    check(info == verified and info["height"] == 102 and info["mempool"] == 0, "restart replay")
    snapshot = (alice / "blocks.log").read_bytes()
    for value in ("-1", "+1", "0", "1.000000001", "21000001", "21000000.00000001", "nan", "1e3", "1."):
        run(alice, "send", bob_address, value, "0", success=False)
        check((alice / "blocks.log").read_bytes() == snapshot, f"invalid amount {value} preserves chain")
    run(alice, "send", bob_address, "1", "21000000", success=False)
    check(json.loads(run(alice, "info"))["mempool"] == 0, "excessive fee rejected")
    run(alice, "--network", "mainnet", success=False)
    check(json.loads(run(alice, "info"))["tip"] == info["tip"], "unsupported network cannot alter state")
    export = Path(root) / "tip.bin"
    run(alice, "export-block", info["tip"], export)
    check(export.exists(), "block export")
    run(alice, "export-block", info["tip"], export, success=False)
    check(json.loads(run(alice, "import-block", export))["tip"] == info["tip"], "duplicate import")

print(f"cli: {checks} checks passed; mined 102 blocks and confirmed a 1.25000000-coin payment")
