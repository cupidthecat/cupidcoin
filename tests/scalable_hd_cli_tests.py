"""Exercise large HD wallets through the public, direct and offline CLI paths."""
from contextlib import contextmanager
import json
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve())
password = "disposable scalable wallet password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def run(directory, *args, secret=None, success=True):
    options = [] if secret is None else ["--passphrase-fd", "0"]
    result = subprocess.run([binary, "--datadir", str(directory), *options, *map(str, args)],
                            input=secret or "", text=True, capture_output=True, timeout=60)
    check((result.returncode == 0) == success,
          f"{args[0]} returned {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def data(directory, *args, secret=None):
    return json.loads(run(directory, *args, secret=secret))


@contextmanager
def listener(directory):
    with socket.socket() as available:
        available.bind(("127.0.0.1", 0))
        port = available.getsockname()[1]
    process = subprocess.Popen([binary, "--datadir", str(directory), "serve", str(port)],
                               text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        check(bool(ready) and process.stdout.readline().strip() ==
              f"Starting regtest peer listener at 127.0.0.1:{port}", "Peer failed to bind")
        yield port
    finally:
        process.terminate()
        try:
            process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)


def scan(node, wallet, receive, change, tip=None, indexed=False):
    args = [] if tip is None else [tip]
    records = [json.loads(line) for line in run(
        node, "hd-recovery-scan-indexed" if indexed else "hd-recovery-scan",
        wallet, receive, change, *args, secret=password).splitlines()]
    summary = records[-1]
    check(summary["type"] == "summary" and summary["coverage"] == "confirmed_selected_chain_within_ranges" and
          summary["scanned"] == {"receive_count": receive, "change_count": change} and
          not summary["issuance_complete"] and not summary["counters_advanced"],
          "Recovery summary confused selected-chain coverage with issuance completeness")
    scanned = 0
    matches = {}
    next_index = {"receive": 0, "change": 0}
    for page in records[:-1]:
        check(page["type"] == "page" and page["tip"] == summary["tip"] and
              page["tip_height"] == summary["tip_height"] and 0 < page["count"] <= 128 and
              page["start"] == next_index[page["purpose"]], "Invalid recovery page")
        next_index[page["purpose"]] += page["count"]
        scanned += page["count"]
        check(page["scanned_so_far"] == scanned and page["total_requested"] == receive + change,
              "Incorrect recovery progress")
        for match in page["matches"]:
            owner = match["owner"]
            check(owner["purpose"] == page["purpose"] and
                  page["start"] <= owner["index"] < page["start"] + page["count"] and
                  owner["address"] not in matches, "Duplicate or out-of-range recovery match")
            matches[owner["address"]] = match
    check(scanned == receive + change and next_index == {"receive": receive, "change": change},
          "Scan omitted a requested range")
    return summary, matches


with tempfile.TemporaryDirectory(prefix="cupid-scalable-cli-") as temporary:
    root = Path(temporary)
    node, fork, offline = root / "node", root / "fork", root / "offline"
    wallet, stale, foreign = root / "wallet.chd", root / "stale.chd", root / "foreign.chd"
    run(offline, "hd-init", wallet, secret=password * 2)
    run(offline, "hd-init", foreign, secret=password * 2)
    first = data(offline, "hd-address", wallet, "receive", secret=password)
    change = data(offline, "hd-address", wallet, "change", secret=password)
    run(offline, "hd-backup", wallet, stale, secret=password * 3)
    # Explicit issuance records supply a conservative bound without hundreds
    # of redundant encrypted-file writes in the test setup.
    run(offline, "hd-advance-recovery", wallet, 300, 1, secret=password)
    owners = []
    for start in (0, 128, 256):
        owners.extend(data(offline, "hd-owners", wallet, "receive", start, min(128, 300 - start),
                           secret=password))
    check(owners[0] == first and len({item["address"] for item in owners}) == 300,
          "Large vault did not export all issued owners")
    high, fork_owner, unused = (owners[i]["address"] for i in (260, 270, 299))
    recipient = data(offline, "hd-address", foreign, "receive", secret=password)["address"]
    miner = data(offline, "hd-address", foreign, "receive", secret=password)["address"]
    change_owner = change["address"]
    addresses = [item["address"] for item in owners] + [change_owner]
    manifest = root / "owners.txt"
    # Accept CRLF and a final non-newline-terminated record.
    manifest.write_bytes("\r\n".join(addresses).encode("ascii"))
    run(node, "mine", 1, first["address"])
    run(node, "mine", 1, high)
    run(node, "mine", 100, miner)
    with listener(node) as port:
        check(data(fork, "sync", port)["height"] == 102, "Fork fixture failed to synchronize")
    request, positional = root / "request.cprq", root / "positional.cprq"
    txid = run(node, "hd-prepare-payment", change_owner, recipient, "60", "0.001", request,
               "--owners-file", manifest)
    check(run(node, "hd-prepare-payment", change_owner, recipient, "60", "0.001", positional,
              *addresses) == txid and positional.read_bytes() == request.read_bytes(),
          "File and positional public selection disagree across pages")
    reviewed = data(offline, "inspect-payment", request)
    check(reviewed["txid"] == txid and reviewed["input_total"] == "100.00000000" and
          reviewed["change"] == "39.99900000" and
          len(reviewed["inputs"]) == 2, "Large public owner stream omitted an input")
    rate_request = root / "rate.cprq"
    rate_review = data(node, "hd-prepare-payment-rate", change_owner, recipient, "60", 1000, rate_request,
                       "--owners-file", manifest)
    check(rate_review == data(offline, "inspect-payment", rate_request, 1000) and
          rate_review["fee"] == "0.00010811" and rate_review["framed_bytes"] == 10811 and
          rate_review["rate_per_kb"] == 1000 and len(rate_review["inputs"]) == 2,
          "Direct rate preparation did not account for both funded input pages")
    run(offline, "inspect-payment", rate_request, 1001, success=False)
    rate_signed = root / "rate.bin"
    check(run(offline, "hd-sign-payment", wallet, 0, rate_request, rate_review["txid"], recipient, "60",
              rate_review["fee"], rate_signed, secret=password) == rate_review["txid"] and
          len(rate_signed.read_bytes()) + 4 == rate_review["framed_bytes"],
          "Offline signature did not match the reviewed rate quote")
    policy = (1000, 2000, "0.001", "0", 2, "spend")
    economic_request = root / "economic.cprq"
    economic = data(node, "hd-prepare-payment-policy", change_owner, recipient, "60", *policy,
                    economic_request, "--owners-file", manifest)
    check(economic == data(offline, "inspect-payment-policy", economic_request, *policy) and
          economic["fee"] == "0.00010811" and economic["quoted_fee"] == economic["fee"] and
          economic["excess_fee"] == "0.00000000" and economic["dust_threshold"] == "0.00010766" and
          len(economic["inputs"]) == 2, "Large-wallet policy review has exact fee and dust bounds")
    economic_signed = root / "economic.bin"
    check(run(offline, "hd-sign-payment", wallet, 0, economic_request, economic["txid"], recipient, "60",
              economic["fee"], economic_signed, secret=password) == economic["txid"] and
          len(economic_signed.read_bytes()) + 4 == economic["framed_bytes"],
          "Policy request remains compatible with independent offline signer")
    run(offline, "inspect-payment-policy", economic_request, *policy[:4], 1, "spend", success=False)
    invalid_manifest = root / "invalid.txt"
    invalid_request = root / "invalid.cprq"
    invalid_manifest.write_bytes(manifest.read_bytes() + b"\n" + b"x" * 200)
    run(node, "hd-prepare-payment", change_owner, recipient, "60", "0.001", invalid_request,
        "--owners-file", invalid_manifest, success=False)
    check(not invalid_request.exists(), "Malformed trailing owner published a request")
    invalid_manifest.write_text("\n".join(addresses[:-1]))
    run(node, "hd-prepare-payment", change_owner, recipient, "60", "0.001", invalid_request,
        "--owners-file", invalid_manifest, success=False)
    check(not invalid_request.exists(), "Missing designated change published a request")

    signed = root / "offline.bin"
    original, stale_original = wallet.read_bytes(), stale.read_bytes()
    run(offline, "hd-sign-payment", stale, 0, request, txid, recipient, "60", "0.001", signed,
        secret=password, success=False)
    check(not signed.exists() and stale.read_bytes() == stale_original,
          "Stale vault signed an unissued input or changed its counters")
    raw = bytearray(request.read_bytes())
    unsigned_length = struct.unpack_from("<I", raw, 8)[0]
    parent = 12 + unsigned_length + 8
    struct.pack_into("<Q", raw, parent + 41, struct.unpack_from("<Q", raw, parent + 41)[0] + 1)
    invalid_request.write_bytes(raw)
    run(offline, "hd-sign-payment", wallet, 0, invalid_request, txid, recipient, "60", "0.001", signed,
        secret=password, success=False)
    check(not signed.exists(), "Tampered parent was signed")
    foreign_request = root / "foreign.cprq"
    foreign_id = run(node, "hd-prepare-payment", miner, recipient, "60", "0.001", foreign_request,
                     first["address"], high, miner)
    run(offline, "hd-sign-payment", wallet, 0, foreign_request, foreign_id, recipient, "60", "0.001", signed,
        secret=password, success=False)
    check(not signed.exists(), "Foreign change was signed")
    check(run(offline, "hd-sign-payment", wallet, 0, request, txid, recipient, "60", "0.001", signed,
              secret=password) == txid and wallet.read_bytes() == original and not offline.exists(),
          "Offline signing changed vault or opened node storage")

    direct = root / "direct.bin"
    payment = data(node, "hd-create-payment", wallet, recipient, "60", "0.001", direct, secret=password)
    check(payment["change"]["index"] == 1 and payment["input_count"] == 2 and
          payment["change_amount"] == "39.99900000", "Direct preparation failed across pages")
    run(node, "submit", signed, txid)
    run(node, "submit", direct, payment["txid"], success=False)
    run(node, "mine", 1, miner)
    report, matches = scan(node, stale, 300, 2)
    check(report["issued_at_start"] == {"receive_count": 1, "change_count": 1} and
          report["observed"] == {"receive_count": 261, "change_count": 1} and
          matches[first["address"]]["confirmed"] == "0.00000000" and
          matches[high]["first_received_height"] == 2 and matches[high]["confirmed"] == "0.00000000" and
          matches[change_owner]["confirmed"] == "39.99900000" and unused not in matches and
          stale.read_bytes() == stale_original, "Recovery lost spent history or invented issuance")
    cache = node / "wallet-history.sqlite"
    check(not cache.exists(), "Direct recovery unexpectedly created persistent history")
    direct_page = data(node, "history", high, 1, 16, report["tip"])
    check(not cache.exists(), "Direct public history unexpectedly created persistent history")
    check(data(node, "history-indexed", high, 1, 16, report["tip"]) == direct_page and cache.is_file(),
          "Indexed single-owner history differs from direct history")
    watched = data(node, "watch-history", 1, 1, first["address"], high)
    check(data(node, "watch-history-indexed", 1, 1, high, first["address"]) == watched,
          "Indexed multi-owner history changed the canonical page")
    check(data(node, "watch-history-indexed", "--cursor", watched["cursor"], 16, high, first["address"]) ==
          data(node, "watch-history", "--cursor", watched["cursor"], 16, first["address"], high),
          "Direct cursor could not continue through indexed history")
    check(scan(node, stale, 300, 2, report["tip"], indexed=True) == (report, matches) and
          stale.read_bytes() == stale_original, "Indexed recovery differs across 302 addresses")
    empty, empty_matches = scan(node, stale, 0, 0, report["tip"])
    check(not empty_matches and empty["observed"] == {"receive_count": 0, "change_count": 0},
          "Empty recovery range did not produce an explicit summary")
    check(not run(node, "hd-recovery-scan", stale, 1000001, 2, secret=password, success=False),
          "Out-of-range scan emitted progress")

    run(fork, "mine", 2, fork_owner)
    with listener(fork) as port:
        check(data(node, "sync", port)["height"] == 104, "Competing branch did not win")
    check(not run(node, "hd-recovery-scan", stale, 300, 2, report["tip"], secret=password, success=False),
          "Old tip emitted recovery progress")
    check(not run(node, "hd-recovery-scan-indexed", stale, 300, 2, report["tip"], secret=password, success=False),
          "Indexed recovery emitted progress at stale tip")
    run(node, "history-indexed", high, 1, 16, report["tip"], success=False)
    run(node, "watch-history-indexed", "--cursor", watched["cursor"], 16, high, first["address"], success=False)
    fresh, matches = scan(node, stale, 300, 2)
    check(fresh["tip"] != report["tip"] and fresh["observed"] == {"receive_count": 271, "change_count": 0} and
          change_owner not in matches and matches[high]["confirmed"] == "50.00000000" and
          matches[fork_owner]["confirmed"] == "100.00000000",
          "Reorganization did not replace the selected recovery history")
    check(scan(node, stale, 300, 2, fresh["tip"], indexed=True) == (fresh, matches),
          "Indexed recovery retained disconnected history after reorganization")
    check(data(node, "pending-history", recipient)["entries"][0]["txid"] == txid,
          "Disconnected offline payment did not return to the pool")
    run(node, "mine", 1, miner)
    next_payment = data(node, "hd-send", wallet, recipient, "1", "0.001", secret=password)
    check(next_payment["change"]["index"] == 2, "Large-wallet online send did not reserve fresh change")
    run(node, "mine", 1, miner)
    check(data(node, "balance", recipient)["confirmed"] == "61.00000000", "Large-wallet online send failed")
    # Explicit authorization uses independently established issuance bounds,
    # not the smaller highest observed indices.
    check(stale.read_bytes() == stale_original, "Recovery scan silently advanced stale backup")
    run(offline, "hd-advance-recovery", stale, 300, 3, secret=password)
    run(offline, "hd-advance-recovery", stale, 271, 2, secret=password, success=False)
    check(data(offline, "hd-address", stale, "receive", secret=password)["index"] == 300,
          "Counter advance reused a never-funded issued index")
    vault_request = root / "vault-rate.cprq"
    vault_review = data(node, "hd-prepare-vault-rate", wallet, recipient, 1, 1000, vault_request,
                        secret=password)
    change_index = vault_review.pop("change_index")
    check(change_index == 3 and vault_review == data(offline, "inspect-payment", vault_request, 1000) and
          data(offline, "hd-state", wallet, secret=password)["change_count"] == 4 and
          not data(node, "info")["mempool"], "Vault rate preparation did not reserve change without signing")
    vault_signed = root / "vault-rate.tx"
    check(run(offline, "hd-sign-payment", wallet, change_index, vault_request, vault_review["txid"],
              recipient, 1, vault_review["fee"], vault_signed, secret=password) == vault_review["txid"] and
          len(vault_signed.read_bytes()) + 4 == vault_review["framed_bytes"],
          "Vault rate request could not be signed with the exact reviewed fee")
    failed_vault_request = root / "failed-vault-rate.cprq"
    run(node, "hd-prepare-vault-rate", wallet, recipient, 1000000, 1000, failed_vault_request,
        secret=password, success=False)
    check(not failed_vault_request.exists() and
          data(offline, "hd-state", wallet, secret=password)["change_count"] == 5,
          "Failed selection reused a durably reserved change index")
    economic_vault_request = root / "vault-economical.cprq"
    economic_vault = data(node, "hd-prepare-vault-policy", wallet, recipient, 1,
                          1000, 2000, "0.001", "0", 2, "consolidate", economic_vault_request, secret=password)
    economic_index = economic_vault.pop("change_index")
    check(economic_index == 5 and economic_vault == data(offline, "inspect-payment-policy",
          economic_vault_request, 1000, 2000, "0.001", "0", 2, "consolidate") and
          data(offline, "hd-state", wallet, secret=password)["change_count"] == 6 and
          not data(node, "info")["mempool"], "Direct economical vault reserves fresh change without signing")
    run(node, "verify")
    check(not offline.exists(), "Offline operations opened node storage")

print(f"scalable_hd_cli: {checks} checks passed")
