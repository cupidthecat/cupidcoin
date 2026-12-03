"""Exercise network-bound HD wallets, suspended recovery and reviewed private payments."""
from contextlib import contextmanager
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve(strict=True))
password = "private disposable vault password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def run(directory, *args, secret=None, network="private-test", success=True):
    command = [binary, "--network", network, "--datadir", str(directory)]
    if secret is not None:
        command += ["--passphrase-fd", "0"]
    result = subprocess.run(command + list(map(str, args)), input=secret or "",
                            text=True, capture_output=True, timeout=60)
    check((result.returncode == 0) == success,
          f"{args[0]} returned {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def data(directory, *args, **kwargs):
    return json.loads(run(directory, *args, **kwargs))


@contextmanager
def listener(directory):
    with socket.socket() as available:
        available.bind(("127.0.0.1", 0))
        port = available.getsockname()[1]
    process = subprocess.Popen([binary, "--network", "private-test", "--datadir", str(directory),
                                "serve", str(port)],
                               text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        check(bool(ready) and process.stdout.readline().strip() ==
              f"Starting private-test peer listener at 127.0.0.1:{port}",
              "Private wallet peer failed to bind")
        yield port
    finally:
        process.terminate()
        try:
            process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)


with tempfile.TemporaryDirectory(prefix="cupid-private-wallet-") as temporary:
    root = Path(temporary)
    node, remote, offline = root / "node", root / "remote", root / "offline"
    primary, recipient_wallet, stale, restored = (root / n for n in
        ("primary.chdi", "recipient.chdi", "stale.chdi", "restored.chdi"))
    run(offline, "hd-init", primary, secret=password * 2)
    run(offline, "hd-init", recipient_wallet, secret=password * 2)
    r0 = data(offline, "hd-address", primary, "receive", secret=password)
    c0 = data(offline, "hd-address", primary, "change", secret=password)
    source = primary.read_bytes()
    backed = data(offline, "hd-backup", primary, stale, secret=password * 3)
    check(backed["issuance_suspended"] and primary.read_bytes() == source,
          "Backup must suspend only destination")
    r1 = data(offline, "hd-address", primary, "receive", secret=password)
    r2 = data(offline, "hd-address", primary, "receive", secret=password)
    r3 = data(offline, "hd-address", primary, "receive", secret=password)
    recipient = data(offline, "hd-address", recipient_wallet, "receive", secret=password)["address"]
    check(all(item["address"].startswith("cpvt1") for item in (r0, r1, r2, r3, c0)) and
          recipient.startswith("cpvt1"), "Wrong address profile")
    check(primary.read_bytes()[:8] == b"CUPHDI\x01\x00" and len(primary.read_bytes()) == 113,
          "Private HD envelope identity")
    run(offline, "hd-state", primary, secret=password, network="regtest", success=False)
    run(offline, "hd-state", primary, secret="incorrect password\n", success=False)
    regtest = root / "regtest.chd"
    run(offline, "hd-init", regtest, secret=password * 2, network="regtest")
    run(offline, "hd-state", regtest, secret=password, success=False)
    check(not offline.exists(), "Wallet-only work opened node storage")

    miner = run(offline, "owner-address", "a5" * 48)
    run(node, "mine", 1, r0["address"])
    run(node, "mine", 1, r2["address"])
    run(node, "mine", 100, miner)
    with listener(node) as port:
        check(data(remote, "sync", port)["height"] == 102, "Independent private node did not synchronize")
    request, signed = root / "request.cprq", root / "signed.tx"
    manifest = root / "owners.txt"
    manifest.write_text("\n".join(item["address"] for item in (r0, r1, r2, r3, c0)) + "\n",
                        encoding="ascii")
    txid = run(node, "hd-prepare-payment", c0["address"], recipient, "60", "0.001", request,
               "--owners-file", manifest)
    reviewed = data(offline, "inspect-payment", request)
    check(reviewed["network"] == "private-test" and reviewed["txid"] == txid and
          reviewed["request_version"] == 3 and reviewed["chain_status"] == "unverified" and
          reviewed["change_owner"] == c0["address"] and reviewed["input_total"] == "100.00000000" and
          reviewed["fee"] == "0.00100000" and len(reviewed["inputs"]) == 2,
          "Private request did not authenticate exact intent and both parents")
    run(offline, "inspect-payment", request, network="regtest", success=False)
    tampered = root / "tampered.cprq"
    altered = bytearray(request.read_bytes())
    # A parent transaction starts after the unsigned tx blob, parent count
    # and first parent length. Alter a committed parent byte without changing the outpoint.
    unsigned_size = struct.unpack_from("<I", altered, 8)[0]
    parent = 12 + unsigned_size + 4 + 4
    parent_length = struct.unpack_from("<I", altered, parent - 4)[0]
    check(parent_length > 8, "Malformed fixture parent length")
    altered[parent + parent_length - 1] ^= 1
    tampered.write_bytes(altered)
    run(offline, "inspect-payment", tampered, success=False)
    run(offline, "hd-sign-payment", primary, 0, tampered, txid, recipient, 60, "0.001", signed,
        secret=password, success=False)
    run(offline, "hd-sign-payment", primary, 0, request, "aa" * 48, recipient, 60, "0.001", signed,
        secret=password, success=False)
    run(offline, "hd-sign-payment", primary, 1, request, txid, recipient, 60, "0.001", signed,
        secret=password, success=False)
    run(offline, "hd-sign-payment", stale, 0, request, txid, recipient, 60, "0.001", signed,
        secret=password, success=False)
    check(not signed.exists(), "Rejected signer published transaction")
    before = primary.read_bytes()
    check(run(offline, "hd-sign-payment", primary, 0, request, txid, recipient, 60, "0.001", signed,
              secret=password) == txid and primary.read_bytes() == before and not offline.exists(),
          "Private offline signer changed wallet or opened chainstate")
    run(remote, "submit", signed, txid, network="regtest", success=False)
    with listener(remote) as port:
        check(run(offline, "relay", port, signed, txid) == txid, "Private signed relay failed")
    check(data(remote, "info")["mempool"] == 1, "Restart lost private wallet payment")
    confirmed = data(remote, "mine", 1, miner)
    check(confirmed["height"] == 103 and confirmed["mempool"] == 0 and
          data(remote, "balance", recipient)["confirmed"] == "60.00000000",
          "Independent private node did not confirm the reviewed payment")
    with listener(remote) as port:
        check(data(node, "sync", port)["height"] == 103, "Original node failed to synchronize confirmation")
    run(offline, "hd-restore", stale, restored, secret=password * 3)
    suspended = restored.read_bytes()
    run(offline, "hd-address", restored, "receive", secret=password, success=False)
    run(node, "hd-send", restored, recipient, 1, "0.001", secret=password, success=False)
    check(restored.read_bytes() == suspended, "Suspended restore mutated after rejection")
    records = [json.loads(line) for line in run(node, "hd-recovery-scan", restored, 300, 2,
                                                 secret=password).splitlines()]
    summary = records[-1]
    matched = {match["owner"]["address"]: match for record in records[:-1] for match in record["matches"]}
    check(summary["network"] == "private-test" and summary["issuance_suspended"] and
          not summary["issuance_complete"] and not summary["counters_advanced"] and
          summary["observed"] == {"receive_count": 3, "change_count": 1} and
          r0["address"] in matched and r2["address"] in matched and
          matched[r2["address"]]["confirmed"] == "0.00000000" and
          r1["address"] not in matched and r3["address"] not in matched,
          "Recovery confused historical use with the full issuance range")
    check(restored.read_bytes() == suspended, "Recovery scan mutated restored wallet")
    cache = node / "wallet-history.sqlite"
    check(not cache.exists(), "Direct private recovery unexpectedly created a history index")
    direct_history = data(node, "history", r2["address"], 1, 16, summary["tip"])
    check(not cache.exists(), "Direct private history unexpectedly created a history index")
    check(data(node, "history-indexed", r2["address"], 1, 16, summary["tip"]) == direct_history and
          cache.is_file(), "Private indexed history did not match direct query")
    watched = data(node, "watch-history", 1, 1, r0["address"], r2["address"])
    check(data(node, "watch-history-indexed", 1, 1, r2["address"], r0["address"]) == watched,
          "Private indexed watch history did not match direct page")
    check(data(node, "watch-history-indexed", "--cursor", watched["cursor"], 16,
               r0["address"], r2["address"]) ==
          data(node, "watch-history", "--cursor", watched["cursor"], 16, r2["address"], r0["address"]),
          "Private watch cursor differs across backends")
    indexed = [json.loads(line) for line in run(node, "hd-recovery-scan-indexed", restored, 300, 2,
                                               summary["tip"], secret=password).splitlines()]
    check(indexed == records and indexed[-1]["issuance_suspended"] and restored.read_bytes() == suspended,
          "Private indexed recovery altered coverage or suspended issuance")
    check(not run(node, "hd-recovery-scan-indexed", regtest, 300, 2, secret=password, success=False),
          "Regtest vault produced private recovery progress")
    run(offline, "hd-address", restored, "receive", secret=password, success=False)
    run(node, "hd-send", restored, recipient, 1, "0.001", secret=password, success=False)
    check(restored.read_bytes() == suspended, "Indexed scan resumed private wallet issuance")
    check(data(offline, "hd-advance-recovery", restored, 3, 1, secret=password)["issuance_suspended"],
          "Historical observations alone resumed issuing")
    # r3 was independently recorded when it was issued but never funded. Retire
    # the original issuing copy before explicitly confirming the full bound.
    check(data(offline, "hd-state", primary, secret=password)["receive_count"] == 4,
          "Original issuance fixture differs")
    expected_next = data(offline, "hd-recovery-owners", restored, "receive", 4, 1, secret=password)[0]
    resumed = data(offline, "hd-resume-issuance", restored, 4, 1, secret=password)
    check(not resumed["issuance_suspended"] and
          data(offline, "hd-address", restored, "receive", secret=password) == expected_next,
          "Explicit recovery reused a previously issued address")
    follow = data(node, "hd-send", restored, recipient, 1, "0.001", secret=password)
    check(follow["change"]["index"] == 1 and follow["change"]["address"].startswith("cpvt1"),
          "Direct private payment failed to reserve distinct change")
    run(node, "mine", 1, miner)
    check(data(node, "balance", recipient)["confirmed"] == "61.00000000" and
          data(node, "verify")["height"] == 104, "Recovered private wallet could not spend")
    watch = data(node, "watch-balance", recipient)
    check(watch["confirmed"] == "61.00000000", "Private watch query did not use selected chain")

print(f"{checks} private wallet CLI checks passed")
