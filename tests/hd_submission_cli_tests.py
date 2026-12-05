"""Interrupt real wallet payments and replacements at durable publication boundaries."""
from decimal import Decimal
import json
import os
from pathlib import Path
import signal
import stat
import struct
import subprocess
import sys
import tempfile


binary, interrupted = (str(Path(arg).resolve()) for arg in sys.argv[1:])
password = "disposable submission recovery password\n"
backup_password = "disposable older backup password\n"
checks = 0
network = "testnet-v1"


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def run(node, *args, secret=None, code=0, boundary=None, stdout=subprocess.PIPE):
    env = os.environ.copy()
    exe = binary
    if boundary is not None:
        exe = interrupted
        env.update(CUPID_TEST_SUBMISSION_BOUNDARY=boundary,
                   CUPID_TEST_SUBMISSION_NAME=journal.name,
                   CUPID_TEST_WALLET_DIR=str(vault.parent),
                   CUPID_TEST_NODE_DIR=str(node))
        if boundary == "after-replacement-pool":
            env["CUPID_TEST_ORIGINAL_POOL_INODE"] = str((node / "mempool.dat").stat().st_ino)
    options = [] if secret is None else ["--passphrase-fd", "0"]
    result = subprocess.run([exe, "--network", network, "--datadir", str(node),
                             *options, *map(str, args)], env=env,
                            input=secret or "", stdout=stdout, stderr=subprocess.PIPE,
                            text=True, timeout=45)
    check(result.returncode == code, f"{args[0]}: {result.returncode} != {code}: {result.stderr}")
    return result


def data(node, *args, secret=None):
    return json.loads(run(node, *args, secret=secret).stdout)


def commitment(address):
    alphabet = "qpzry9x8gf2tvdw0s3jn54khce6mua7l"
    words = address.rsplit("1", 1)[1][1:-6]
    return (int("".join(f"{alphabet.index(word):05b}" for word in words), 2) >> 1).to_bytes(48, "big").hex()


def pool_transactions(node):
    path = node / "mempool.dat"
    if not path.exists():
        return []
    content = path.read_bytes()
    count, = struct.unpack_from("<I", content)
    offset = 4
    transactions = []
    for _ in range(count):
        size, = struct.unpack_from("<I", content, offset)
        offset += 4
        transactions.append(content[offset:offset + size])
        offset += size
    check(offset == len(content), "mempool framing changed or is truncated")
    return transactions


def inspect_record(node, current, expected_status):
    record = journal.read_bytes()
    check(record[:8] == b"CUPSUB\x02\x00" and
          stat.S_IMODE(journal.stat().st_mode) == 0o600,
          "submission uses the shared private v2 record")
    saved = data(offline, "hd-submission", vault, secret=password)
    check(saved["status"] == "unresolved" and saved["current"] == current and
          saved["minimum"] == current, "record did not retain both issuance counts")
    txid = saved["txid"]
    check(data(node, "transaction-status", txid)["status"] == expected_status,
          "node outcome differs from the expected interruption boundary")
    exported = root / f"{txid}.tx"
    run(offline, "hd-export-submission", vault, txid, exported, secret=password)
    signed = exported.read_bytes()
    # V2: 8 magic, four 48-byte hashes, change index, fee, two counts, transaction, checksum.
    check(signed == record[220:-48] and journal.read_bytes() == record,
          "export did not preserve the exact signed bytes")
    check((signed in pool_transactions(node)) == (expected_status == "pending"),
          "the durable pool differs from the saved signed transaction")
    before = vault.read_bytes()
    run(node, "hd-send", vault, recipient, "1", "0.001", secret=password, code=1)
    run(offline, "hd-address", vault, "receive", secret=password, code=1)
    run(offline, "hd-abandon-submission", vault, "00" * 48, secret=password, code=1)
    check(vault.read_bytes() == before and journal.read_bytes() == record,
          "retry, issuance or wrong-ID abandonment altered custody state")
    return txid, record


def abandon(txid):
    run(offline, "hd-abandon-submission", vault, txid, secret=password)
    check(not journal.exists() and data(offline, "hd-submission", vault, secret=password) ==
          {"status": "none"}, "explicit abandonment did not clear local tracking")


with tempfile.TemporaryDirectory(prefix="cupid-hd-submission-") as temporary:
    root = Path(temporary)
    node, offline = root / "node", root / "offline-node"
    vault, backup, restored = (root / "wallets" / name for name in ("live.hd", "older.hd", "restored.hd"))
    run(offline, "hd-init", vault, secret=password * 2)
    first = data(offline, "hd-address", vault, "receive", secret=password)
    journal = vault.parent / (".cupid-submission-" + commitment(first["address"]))
    run(offline, "hd-backup", vault, backup, secret=password + backup_password * 2)
    data(offline, "hd-address", vault, "receive", secret=password)  # never funded
    data(offline, "hd-address", vault, "change", secret=password)   # never used
    recipient = run(offline, "owner-address", "ab" * 48).stdout.strip()
    run(node, "mine", 4, first["address"])
    run(node, "mine", 12, recipient)
    check(not pool_transactions(node), "fixture must start without pending transactions")

    # A process dies after the private record's directory has actually been flushed.
    run(node, "hd-send", vault, recipient, "1", "0.001", secret=password,
        boundary="after-journal", code=-signal.SIGKILL)
    txid, record = inspect_record(node, {"receive_count": 2, "change_count": 2}, "unknown")
    run(offline, "hd-restore", backup, restored, secret=backup_password + password * 2)
    saved = data(offline, "hd-submission", restored, secret=password)
    check(saved["current"] == {"receive_count": 1, "change_count": 0} and
          saved["minimum"] == {"receive_count": 2, "change_count": 2} and
          saved["issuance_suspended"], "CLI-originated record did not protect a stale backup")
    run(offline, "hd-abandon-submission", restored, txid, secret=password, code=1)
    run(offline, "hd-advance-recovery", restored, 1, 2, secret=password, code=1)
    run(offline, "hd-advance-recovery", restored, 2, 1, secret=password, code=1)
    state = data(offline, "hd-advance-recovery", restored, 2, 2, secret=password)
    check(state["issuance_suspended"] and journal.read_bytes() == record,
          "counter recovery resumed issuance or changed the submission")
    run(offline, "hd-resume-issuance", restored, 2, 2, secret=password, code=1)
    abandon(txid)

    # A failed journal directory flush must stop before touching the node pool.
    failed = run(node, "hd-send", vault, recipient, "1", "0.001", secret=password,
                 boundary="journal-sync-failure", code=1)
    check("Submission stopped before sending" in failed.stderr, "journal publication error lost its boundary")
    txid, _ = inspect_record(node, {"receive_count": 2, "change_count": 3}, "unknown")
    abandon(txid)

    # Kill after the real node has flushed its nonempty pool, before returning to hd-send.
    failed = run(node, "hd-send", vault, recipient, "1", "0.001", secret=password,
                 boundary="after-pool", code=-signal.SIGKILL)
    check(not failed.stdout, "interrupted payment unexpectedly acknowledged")
    txid, _ = inspect_record(node, {"receive_count": 2, "change_count": 4}, "pending")
    abandon(txid)
    check(data(node, "transaction-status", txid)["status"] == "pending",
          "abandonment must not cancel admitted transactions")

    # An actual production CLI with a failed stdout must keep the accepted payment.
    with open("/dev/full", "w") as full:
        failed = run(node, "hd-send", vault, recipient, "1", "0.001", secret=password,
                     stdout=full, code=1)
    check("receipt or record cleanup failed" in failed.stderr, "receipt failure did not report local acceptance")
    txid, _ = inspect_record(node, {"receive_count": 2, "change_count": 5}, "pending")
    check(txid in failed.stderr, "receipt failure omitted the accepted transaction ID")
    abandon(txid)

    # A removal failure after the flushed receipt also leaves the exact record.
    failed = run(node, "hd-send", vault, recipient, "1", "0.001", secret=password,
                 boundary="cleanup-failure", code=1)
    txid, _ = inspect_record(node, {"receive_count": 2, "change_count": 6}, "pending")
    check(json.loads(failed.stdout)["txid"] == txid and txid in failed.stderr,
          "cleanup failure did not preserve the accepted receipt and ID")
    abandon(txid)

    # The ordinary success path clears only its own journal and consumes fresh change.
    receipt = data(node, "hd-send", vault, recipient, "1", "0.001", secret=password)
    check(receipt["change"]["index"] == 6 and
          data(node, "transaction-status", receipt["txid"])["status"] == "pending" and
          not journal.exists(), "normal hd-send did not admit, acknowledge and clear its journal")
    check(data(offline, "hd-state", vault, secret=password)["change_count"] == 7 and
          not offline.exists(), "offline recovery touched chainstate or reused a change index")

    replacement_request = root / "replacement.request"
    bump = data(node, "prepare-pending-fee-bump", receipt["txid"], receipt["change"]["address"],
                recipient, "1", "0.002", replacement_request)
    bump_args = ("hd-replace-pending", vault, receipt["change"]["index"], receipt["txid"], bump["txid"],
                 recipient, "1", "0.002")
    prior_vault = vault.read_bytes()
    prior_pool = pool_transactions(node)
    run(node, *bump_args[:4], "00" * 47 + "01", *bump_args[5:], secret=password, code=1)
    run(node, *bump_args[:2], 0, *bump_args[3:], secret=password, code=1)
    check(not journal.exists() and vault.read_bytes() == prior_vault and pool_transactions(node) == prior_pool,
          "a different reviewed ID or change index must leave the vault and pool intact")

    for boundary, expected_original, expected_bump in (
            ("after-journal", "pending", "unknown"), ("after-replacement-pool", "unknown", "pending")):
        failed = run(node, *bump_args, secret=password, boundary=boundary, code=-signal.SIGKILL)
        check(not failed.stdout, "interrupted replacement unexpectedly acknowledged")
        record = journal.read_bytes()
        saved = data(offline, "hd-submission", vault, secret=password)
        check(record[:8] == b"CUPSUB\x03\x00" and stat.S_IMODE(journal.stat().st_mode) == 0o600 and
              saved["txid"] == bump["txid"] and saved["original_txid"] == receipt["txid"] and
              saved["original_fee"] == "0.00100000" and
              saved["current"] == saved["minimum"] == {"receive_count": 2, "change_count": 7},
              "interrupted replacement must preserve both IDs, the old fee and issuance bounds")
        original_status = data(node, "transaction-status", receipt["txid"])["status"]
        bump_status = data(node, "transaction-status", bump["txid"])["status"]
        check(original_status == expected_original and bump_status == expected_bump,
              f"{boundary}: original {original_status}, replacement {bump_status}")
        if expected_bump == "pending":
            exported = root / "exact-replacement.tx"
            run(offline, "hd-export-submission", vault, bump["txid"], exported, secret=password)
            check(exported.read_bytes() == record[276:-48] and exported.read_bytes() in pool_transactions(node),
                  "replacement record, exact export and admitted bytes must match")
        else:
            run(node, *bump_args, secret=password, code=1)
            check(journal.read_bytes() == record and pool_transactions(node) == prior_pool,
                  "a saved unacknowledged replacement must block a retry before touching the pool")
        abandon(bump["txid"])

    final_bump = data(node, "prepare-pending-fee-bump", bump["txid"], receipt["change"]["address"],
                      recipient, "1", "0.003", root / "final-replacement.request")
    final_receipt = data(node, "hd-replace-pending", vault, receipt["change"]["index"], bump["txid"],
                         final_bump["txid"], recipient, "1", "0.003", secret=password)
    check(final_receipt["txid"] == final_bump["txid"] and final_receipt["original_txid"] == bump["txid"] and
          final_receipt["original_fee"] == "0.00200000" and final_receipt["fee"] == "0.00300000" and
          final_receipt["change"] == receipt["change"] and vault.read_bytes() == prior_vault and
          data(node, "transaction-status", final_bump["txid"])["status"] == "pending" and not journal.exists(),
          "successful replacement must acknowledge exact fees and retain change without issuing a new address")

    exact_fee = f'{Decimal(final_receipt["change_amount"]) + Decimal(final_receipt["fee"]):.8f}'
    no_change = data(node, "prepare-pending-fee-bump", final_bump["txid"], receipt["change"]["address"],
                     recipient, "1", exact_fee, root / "no-change-replacement.request")
    check(no_change["change"] == "0.00000000", "fixture must remove the entire change output")
    no_change_args = ("hd-replace-pending", vault, receipt["change"]["index"], final_bump["txid"], no_change["txid"],
                      recipient, "1", exact_fee)
    run(node, *no_change_args[:2], 0, *no_change_args[3:], secret=password, code=1)
    check(not journal.exists(), "a replacement with zero change must still authenticate the old change index")
    run(node, *no_change_args, secret=password, boundary="after-replacement-pool", code=-signal.SIGKILL)
    saved = data(offline, "hd-submission", vault, secret=password)
    check(saved["txid"] == no_change["txid"] and saved["original_txid"] == final_bump["txid"] and
          data(node, "transaction-status", no_change["txid"])["status"] == "pending" and
          vault.read_bytes() == prior_vault, "recover a replacement that used all of its original change")
    submitted_bytes = journal.read_bytes()
    state = data(offline, "hd-rotate-passphrase", vault, secret=password + backup_password * 2)
    updated = data(offline, "hd-submission", vault, secret=backup_password)
    check(state["change_count"] == 7 and updated == saved and journal.read_bytes() == submitted_bytes,
          "Rotating a vault with saved tracking must preserve both IDs and the exact signed bytes")
    run(offline, "hd-submission", vault, secret=password, code=1)
    run(offline, "hd-abandon-submission", vault, saved["txid"], secret=backup_password)
    check(not journal.exists(), "Rotated vault could not reconcile the original saved record")
    data(offline, "hd-rotate-passphrase", vault, secret=backup_password + password * 2)
    check(not offline.exists(), "Rotation and recovery should remain offline")

print(f"hd_submission_cli: {checks} checks passed")
