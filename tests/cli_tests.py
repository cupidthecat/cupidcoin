"""Exercise the installed command shape, integer amounts and a real payment."""
import json
import os
from pathlib import Path
import select
import socket
import sqlite3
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


PASSWORD = "regtest-only passphrase"


def run(directory, *arguments, success=True, environment=None, legacy=False,
        passphrase=PASSWORD + "\n"):
    options = ["--plaintext-regtest"] if legacy else ["--passphrase-fd", "0"]
    result = subprocess.run(
        [binary, "--datadir", str(directory), *options, *map(str, arguments)],
        text=True, capture_output=True, timeout=30, env=environment, input=passphrase,
    )
    if success and result.returncode:
        raise AssertionError(f"{arguments[0]} failed: {result.stderr.strip()}")
    if not success and result.returncode == 0:
        raise AssertionError(f"{arguments[0]} unexpectedly succeeded")
    return result.stdout.strip()


def chain_snapshot(directory):
    # Logical rows ignore harmless WAL checkpoints and page-layout changes.
    with sqlite3.connect(f"file:{directory / 'chainstate.sqlite'}?mode=ro", uri=True) as database:
        return tuple(database.iterdump())


with tempfile.TemporaryDirectory(prefix="cupid-cli-") as root:
    alice = Path(root) / "nested" / "alice"
    bob = Path(root) / "bob"
    clean_environment = os.environ.copy()
    clean_environment.pop("HOME", None)
    clean_environment.pop("XDG_DATA_HOME", None)
    alice_address = run(alice, "init", environment=clean_environment,
                        passphrase=(PASSWORD + "\n") * 2)
    bob_address = run(bob, "init", legacy=True)
    check(len(alice_address) == 112 and alice_address.startswith("cpr1"), "address form")
    check(run(alice, "init") == alice_address, "init preserves the existing key")
    check(run(alice, "address") == alice_address, "wallet reload")
    alice_bech32m = run(alice, "address", "bech32m")
    check(len(alice_bech32m) == 89 and alice_bech32m.startswith("cprt1"), "regtest Bech32m address")
    check(run(alice, "address", "legacy") == alice_address, "explicit legacy address")
    run(alice, "address", "unknown", success=False)
    run(alice, "address", "bech32m", "extra", success=False)
    check((alice / "wallet.cpw").stat().st_mode & 0o077 == 0, "wallet permissions")
    check(not (alice / "wallet.pem").exists(), "default init created plaintext wallet")
    check((bob / "wallet.pem").stat().st_mode & 0o077 == 0, "legacy wallet permissions")
    check(run(bob, "address", legacy=True) == bob_address, "explicit legacy wallet reload")
    bob_bech32m = run(bob, "address", "bech32m", legacy=True)
    run(bob, "init", success=False)
    run(alice, "address", passphrase="wrong passphrase\n", success=False)
    run(alice, "init", legacy=True, success=False)
    bad = Path(root) / "bad-confirm"
    run(bad, "init", passphrase=PASSWORD + "\nwrong passphrase\n", success=False)
    run(bad, "init", passphrase="short\nshort\n", success=False)
    run(bad, "init", passphrase="x" * 1025 + "\n", success=False)
    run(bad, "init", passphrase="invalid\x00passphrase\n", success=False)
    check(not (bad / "wallet.cpw").exists(), "invalid passphrase created a wallet")
    original_pem = (bob / "wallet.pem").read_bytes()
    check(run(bob, "wallet-migrate", passphrase=(PASSWORD + "\n") * 2) == bob_address,
          "migration preserves wallet address")
    check((bob / "wallet.pem").read_bytes() == original_pem, "migration changed plaintext source")
    run(bob, "wallet-migrate", success=False)
    run(bob, "address", legacy=True, success=False)
    check(run(bob, "address") == bob_address, "migrated wallet reload")
    check(run(bob, "address", "bech32m") == bob_bech32m, "migration preserves both encodings")
    backup = Path(root) / "backup.cpw"
    check(run(alice, "wallet-backup", backup) == alice_address, "encrypted backup address")
    original_backup = backup.read_bytes()
    run(alice, "wallet-backup", backup, success=False)
    check(backup.read_bytes() == original_backup, "backup overwrite refused")
    restored = Path(root) / "restored"
    run(restored, "wallet-restore", backup, passphrase="wrong passphrase\n", success=False)
    check(not (restored / "wallet.cpw").exists(), "wrong passphrase created restored wallet")
    check(run(restored, "wallet-restore", backup) == alice_address, "restore preserves address")
    run(restored, "wallet-restore", backup, success=False)
    check(run(restored, "address") == alice_address, "restored wallet reload")
    check(run(restored, "address", "bech32m") == alice_bech32m, "restore preserves both encodings")
    check(json.loads(run(alice, "info"))["height"] == 0, "initial genesis")
    mined = json.loads(run(alice, "mine", "101", alice_bech32m))
    check(mined["height"] == 101, "mine command count")
    legacy_file = Path(root) / "legacy-payment.bin"
    typed_file = Path(root) / "typed-payment.bin"
    expected_id = run(alice, "create-payment", bob_address, "1.25", "0.00001", legacy_file)
    mixed = bob_bech32m[0].upper() + bob_bech32m[1:]
    run(alice, "create-payment", mixed, "1.25", "0.00001", typed_file, success=False)
    check(not typed_file.exists(), "invalid address cannot publish a payment file")
    check(run(alice, "create-payment", bob_bech32m, "1.25", "0.00001", typed_file) == expected_id,
          "both addresses produce the same base transaction")
    txid = run(alice, "send", bob_bech32m.upper(), "1.25", "0.00001")
    check(len(txid) == 96 and txid == expected_id, "signed payment identifier")
    check(json.loads(run(alice, "info"))["mempool"] == 1, "pending payment persists")
    before = json.loads(run(alice, "history", bob_address, "100", "16"))
    check(before["entries"] == [] and before["next_height"] is None,
          "confirmed history excludes pending payments")
    pending = json.loads(run(alice, "pending-history", bob_bech32m))
    check(pending == {"tip": before["tip"], "tip_height": 101, "entries": [{
        "txid": txid, "received": "1.25000000", "spent": "0.00000000"}]},
        "pending history reports exact incoming payment before confirmation")
    check(json.loads(run(alice, "pending-history", alice_address))["entries"] == [{
        "txid": txid, "received": "48.74999000", "spent": "50.00000000"}],
        "pending history includes gross change and input debit")
    run(alice, "mine", "1")
    balance = json.loads(run(alice, "balance", bob_address))
    check(balance == json.loads(run(alice, "balance", bob_bech32m)), "both encodings see the same payment")
    check(balance["confirmed"] == "1.25000000", "exact decimal recipient balance")
    info = json.loads(run(alice, "info"))
    check(json.loads(run(alice, "pending-history", bob_address)) ==
          {"tip": info["tip"], "tip_height": 102, "entries": []},
          "confirmation removes payment from pending history")
    initial = json.loads(run(alice, "history", alice_address, "1", "16"))
    check(initial["next_height"] == 17 and len(initial["entries"]) == 16 and
          initial["entries"][0]["confirmations"] == 102 and
          initial["entries"][-1]["height"] == 16,
          "history limits its scan to sixteen blocks and reports confirmations from the selected tip")
    first = json.loads(run(alice, "history", bob_bech32m, "100", "2"))
    check(first == {"tip": info["tip"], "tip_height": 102, "first_height": 100,
                    "next_height": 102, "entries": []}, "empty page advances over unrelated blocks")
    last = json.loads(run(alice, "history", bob_address, "102", "2", first["tip"]))
    check(last["next_height"] is None and last["entries"] == [{
        "txid": txid, "block": info["tip"], "height": 102, "confirmations": 1,
        "coinbase": False, "received": "1.25000000", "spent": "0.00000000"}],
        "recipient history identifies exact confirmed credit")
    sender = json.loads(run(alice, "history", alice_address, "102", "1"))
    check(len(sender["entries"]) == 2 and sender["entries"][0]["coinbase"] and
          sender["entries"][0]["received"] == "50.00001000" and
          sender["entries"][1]["txid"] == txid and
          sender["entries"][1]["received"] == "48.74999000" and
          sender["entries"][1]["spent"] == "50.00000000",
          "sender history reports change and gross input debit separately from reward")
    run(alice, "history", bob_address, "102", "1", before["tip"], success=False)
    for first_height, count in (("0", "1"), ("1", "0"), ("1", "17"), ("104", "1")):
        run(alice, "history", bob_address, first_height, count, success=False)
    invalid_history = Path(root) / "invalid-history"
    run(invalid_history, "history", bob_address, "1", "17", success=False)
    check(not invalid_history.exists(), "invalid history request cannot initialize storage")
    run(invalid_history, "pending-history", mixed, success=False)
    check(not invalid_history.exists(), "invalid pending history address cannot initialize storage")
    verified = json.loads(run(alice, "verify"))
    check(info == verified and info["height"] == 102 and info["mempool"] == 0, "cached restart and full verification agree")
    wallet_before_reindex = (alice / "wallet.cpw").read_bytes()
    snapshot = chain_snapshot(alice)
    run(alice, "reindex", "unexpected", success=False)
    check(chain_snapshot(alice) == snapshot, "invalid reindex arguments preserve database")
    check(json.loads(run(alice, "reindex")) == info, "reindex preserves selected chain state")
    check(chain_snapshot(alice) == snapshot, "reindex rebuilds identical authoritative rows")
    check((alice / "wallet.cpw").read_bytes() == wallet_before_reindex, "reindex preserves encrypted wallet")
    check(json.loads(run(alice, "verify")) == info, "rebuilt state passes full verification")
    check(json.loads(run(alice, "balance", bob_address)) == balance, "reindex preserves recipient balance")
    for value in ("-1", "+1", "0", "1.000000001", "21000001", "21000000.00000001", "nan", "1e3", "1."):
        run(alice, "send", bob_address, value, "0", success=False)
        check(chain_snapshot(alice) == snapshot, f"invalid amount {value} preserves chain")
    run(alice, "send", bob_address, "1", "21000000", success=False)
    check(json.loads(run(alice, "info"))["mempool"] == 0, "excessive fee rejected")
    run(alice, "--network", "mainnet", success=False)
    check(json.loads(run(alice, "info"))["tip"] == info["tip"], "unsupported network cannot alter state")
    export = Path(root) / "tip.bin"
    run(alice, "export-block", info["tip"], export)
    check(export.exists(), "block export")
    run(alice, "export-block", info["tip"], export, success=False)
    check(json.loads(run(alice, "import-block", export))["tip"] == info["tip"], "duplicate import")

    # Synchronization reports deliberate limits as resumable progress. Each call
    # starts a new process, exercising durable resume through the command line.
    run(bob, "mine", "3")
    with socket.socket() as available:
        available.bind(("127.0.0.1", 0))
        port = available.getsockname()[1]
    server = subprocess.Popen([binary, "--datadir", str(bob), "serve", str(port)],
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        readable, _, _ = select.select([server.stdout], [], [], 10)
        check(bool(readable) and server.stdout.readline().startswith("Starting regtest peer listener at 127.0.0.1:"),
              "local sync server starts")
        synced = Path(root) / "synced"
        partial = json.loads(run(synced, "sync", port, "--max-blocks", "1", "--stage-losing-forks"))
        check(partial["new_blocks"] == 1 and partial["height"] == 1 and
              partial["stop"] == "block_limit" and partial["charged_bytes"] > 0,
              "sync exposes block-limited progress")
        complete = json.loads(run(synced, "sync", port, "--stage-losing-forks", "--max-blocks", "10", "--max-bytes", "1000000", "--max-time-ms", "10000"))
        check(complete["new_blocks"] == 2 and complete["height"] == 3 and complete["stop"] == "complete",
              "sync resumes saved progress in a new process")
        duplicate = json.loads(run(synced, "sync", port))
        check(duplicate["new_blocks"] == 0 and duplicate["stop"] == "complete", "sync skips known bodies")
        for option, reason in (("--max-blocks", "block_limit"), ("--max-bytes", "byte_limit"),
                               ("--max-time-ms", "time_limit")):
            stopped = json.loads(run(synced, "sync", port, option, "0"))
            check(stopped["stop"] == reason and stopped["new_blocks"] == 0 and stopped["charged_bytes"] == 0,
                  f"zero {option} yields a normal limit result")
        synced_snapshot = chain_snapshot(synced)
        for arguments in (("--stage-losing-forks", "--stage-losing-forks"), ("--unknown", "1"), ("--max-blocks",), ("--max-bytes", "-1"),
                          ("--max-time-ms", "9223372036854775807"),
                          ("--max-blocks", "1", "--max-blocks", "2")):
            run(synced, "sync", port, *arguments, success=False)
            check(chain_snapshot(synced) == synced_snapshot, "invalid sync options preserve accepted state")
        run(synced, "sync", "0", "--max-blocks", "0", success=False)
    finally:
        server.terminate()
        try:
            server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.communicate(timeout=5)

print(f"cli: {checks} checks passed; mined 102 blocks and confirmed a 1.25000000-coin payment")
