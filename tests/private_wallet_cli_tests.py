"""Exercise network-bound HD wallets, suspended recovery and reviewed test payments."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve(strict=True))
profile = sys.argv[2] if len(sys.argv) == 3 else "private-test"
prefix, envelope, maturity = {
    "private-test": ("cpvt1", b"CUPHDI\x01\x00", 100),
    "testnet-v1": ("cpt1", b"CUPHDT\x01\x00", 12),
}[profile]
other_profile = "private-test" if profile == "testnet-v1" else "testnet-v1"
funded_height = maturity + 2
password = "private disposable vault password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def run(directory, *args, secret=None, network=profile, success=True, env=None):
    command = [binary, "--network", network]
    if directory is not None:
        command += ["--datadir", str(directory)]
    if secret is not None:
        command += ["--passphrase-fd", "0"]
    result = subprocess.run(command + list(map(str, args)), input=secret or "",
                            text=True, capture_output=True, timeout=60, env=env)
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
    process = subprocess.Popen([binary, "--network", profile, "--datadir", str(directory),
                                "serve", str(port)],
                               text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        check(bool(ready) and process.stdout.readline().strip() ==
              f"Starting {profile} peer listener at 127.0.0.1:{port}",
              "Wallet peer failed to bind")
        yield port
    finally:
        process.terminate()
        try:
            process.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)


def check_testnet_genesis(root):
    def tagged(tag, data):
        return hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + data).digest()

    network, limit, timestamp = 0x43555054, 0x2F100000, 1796292000
    rules = struct.pack("<IIQQQIQQQQQQH9Q", network, limit, timestamp, 60, 3600, 0x2F010000,
                        21000, 12, 120, 50 * 10**8, 10**8, 21_000_000 * 10**8, 1,
                        1952, 3309, 1048576, 4194304, 128, 128, 4096, 512, 11)
    commitment = tagged(b"CupidCoin/testnet-v1/rules/v1", rules)
    header = struct.pack("<II", 1, network) + bytes(48) + commitment
    header += struct.pack("<QIQQ", timestamp, limit, 0, 341)
    expected = tagged(b"CupidCoin/block/v1", header)
    env = dict(os.environ, XDG_DATA_HOME=str(root / "data"))
    state = data(None, "info", env=env)
    check(state["network"] == profile and state["height"] == 0 and state["utxos"] == 0 and
          state["tip"] == expected.hex() and int.from_bytes(expected, "big") <= (0x100000 << 352),
          "testnet-v1 genesis differed from the independent commitment or created spendable outputs")
    datadir = root / "data" / "cupidcoin" / profile
    check(datadir.is_dir(), "testnet-v1 used the wrong default datadir")
    exported = root / "genesis.block"
    run(datadir, "export-block", expected.hex(), exported)
    check(exported.read_bytes() == header + bytes(4), "genesis bytes differed from the independent encoding")
    for network_name in ("regtest", "private-test"):
        check(data(None, "info", network=network_name, env=env)["tip"] != state["tip"],
              "testnet-v1 shared a genesis with an existing profile")
        run(datadir, "info", network=network_name, success=False)
    run(None, "info", network="mainnet", success=False, env=env)


with tempfile.TemporaryDirectory(prefix=f"cupid-{profile}-wallet-") as temporary:
    root = Path(temporary)
    node, remote, offline = root / "node", root / "remote", root / "offline"
    primary, recipient_wallet, stale, restored = (root / n for n in
        ("primary.vault", "recipient.vault", "stale.vault", "restored.vault"))
    if profile == "testnet-v1":
        check_testnet_genesis(root)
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
    check(all(item["address"].startswith(prefix) for item in (r0, r1, r2, r3, c0)) and
          recipient.startswith(prefix), "Wrong address profile")
    check(primary.read_bytes()[:8] == envelope and len(primary.read_bytes()) == 113,
          "Wrong network-bound HD envelope")
    run(offline, "hd-state", primary, secret=password, network="regtest", success=False)
    run(offline, "hd-state", primary, secret=password, network=other_profile, success=False)
    run(offline, "hd-state", primary, secret="incorrect password\n", success=False)
    regtest = root / "regtest.chd"
    run(offline, "hd-init", regtest, secret=password * 2, network="regtest")
    run(offline, "hd-state", regtest, secret=password, success=False)
    check(not offline.exists(), "Wallet-only work opened node storage")

    miner = run(offline, "owner-address", "a5" * 48)
    first = data(node, "mine", 1, r0["address"])
    if profile == "testnet-v1":
        exported = root / "testnet.block"
        run(node, "export-block", first["tip"], exported)
        raw = exported.read_bytes()
        check(struct.unpack_from("<I", raw, 4)[0] == 0x43555054 and
              struct.unpack_from("<I", raw, 112)[0] == 0x2F010000,
              "first testnet block omitted its network identifier or initial ASERT target")
        run(root / "other-node", "import-block", exported, network=other_profile, success=False)
        foreign_address = run(offline, "owner-address", "a5" * 48, network=other_profile)
        run(node, "balance", foreign_address, success=False)
        run(root / "other-node", "balance", miner, network=other_profile, success=False)
    run(node, "mine", 1, r2["address"])
    run(node, "mine", maturity, miner)
    with listener(node) as port:
        run(root / "other-node", "sync", port, network=other_profile, success=False)
        check(data(remote, "sync", port)["height"] == funded_height, "Independent node did not synchronize")
    request, signed = root / "request.cprq", root / "signed.tx"
    manifest = root / "owners.txt"
    manifest.write_text("\n".join(item["address"] for item in (r0, r1, r2, r3, c0)) + "\n",
                        encoding="ascii")
    txid = run(node, "hd-prepare-payment", c0["address"], recipient, "60", "0.001", request,
               "--owners-file", manifest)
    reviewed = data(offline, "inspect-payment", request)
    check(reviewed["network"] == profile and reviewed["txid"] == txid and
          reviewed["request_version"] == 3 and reviewed["chain_status"] == "unverified" and
          reviewed["change_owner"] == c0["address"] and reviewed["input_total"] == "100.00000000" and
          reviewed["fee"] == "0.00100000" and len(reviewed["inputs"]) == 2,
          "Private request did not authenticate exact intent and both parents")
    run(offline, "inspect-payment", request, network="regtest", success=False)
    run(offline, "inspect-payment", request, network=other_profile, success=False)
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
    check(confirmed["height"] == funded_height + 1 and confirmed["mempool"] == 0 and
          data(remote, "balance", recipient)["confirmed"] == "60.00000000",
          "Independent private node did not confirm the reviewed payment")
    with listener(remote) as port:
        check(data(node, "sync", port)["height"] == funded_height + 1,
              "Original node failed to synchronize confirmation")
    run(offline, "hd-restore", stale, restored, secret=password * 3)
    suspended = restored.read_bytes()
    run(offline, "hd-address", restored, "receive", secret=password, success=False)
    run(node, "hd-send", restored, recipient, 1, "0.001", secret=password, success=False)
    rate_request = root / "vault-rate.cprq"
    run(node, "hd-prepare-vault-rate", restored, recipient, 1, 1000, rate_request,
        secret=password, success=False)
    check(not rate_request.exists(), "Suspended restore published rate payment")
    check(restored.read_bytes() == suspended, "Suspended restore mutated after rejection")
    records = [json.loads(line) for line in run(node, "hd-recovery-scan", restored, 300, 2,
                                                 secret=password).splitlines()]
    summary = records[-1]
    matched = {match["owner"]["address"]: match for record in records[:-1] for match in record["matches"]}
    check(summary["network"] == profile and summary["issuance_suspended"] and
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
    check(follow["change"]["index"] == 1 and follow["change"]["address"].startswith(prefix),
          "Direct private payment failed to reserve distinct change")
    run(node, "mine", 1, miner)
    check(data(node, "balance", recipient)["confirmed"] == "61.00000000" and
          data(node, "verify")["height"] == funded_height + 2, "Recovered wallet could not spend")
    watch = data(node, "watch-balance", recipient)
    check(watch["confirmed"] == "61.00000000", "Private watch query did not use selected chain")
    rate_review = data(node, "hd-prepare-vault-rate", restored, recipient, 1, 1000, rate_request,
                       secret=password)
    change_index = rate_review.pop("change_index")
    check(change_index == 2 and rate_review == data(offline, "inspect-payment", rate_request, 1000) and
          rate_review["network"] == profile and rate_review["fee"] == "0.00005486" and
          rate_review["framed_bytes"] == 5486 and data(node, "info")["mempool"] == 0,
          "Direct vault rate preparation did not preserve selected profile and exact fee")
    run(offline, "inspect-payment", rate_request, 1000, network=other_profile, success=False)
    run(offline, "inspect-payment", rate_request, 1000, network="regtest", success=False)
    rate_signed = root / "rate.tx"
    check(run(offline, "hd-sign-payment", restored, change_index, rate_request, rate_review["txid"],
              recipient, 1, rate_review["fee"], rate_signed, secret=password) == rate_review["txid"] and
          len(rate_signed.read_bytes()) + 4 == rate_review["framed_bytes"],
          "Named profile signed rate request differs from reviewed shape")
    policy_request = root / "policy.cprq"
    policy = (1000, 2000, "0.001", "0", 2, "spend")
    economical = data(node, "hd-prepare-vault-policy", restored, recipient, 1, *policy, policy_request,
                      secret=password)
    change_index = economical.pop("change_index")
    check(change_index == 3 and economical == data(offline, "inspect-payment-policy", policy_request, *policy) and
          economical["network"] == profile and economical["excess_fee"] == "0.00000000" and
          not data(node, "info")["mempool"], "Named profile economical request preserves independent review")
    run(offline, "inspect-payment-policy", policy_request, *policy, network=other_profile, success=False)
    policy_signed = root / "policy.tx"
    check(run(offline, "hd-sign-payment", restored, change_index, policy_request, economical["txid"],
              recipient, 1, economical["fee"], policy_signed, secret=password) == economical["txid"] and
          len(policy_signed.read_bytes()) + 4 == economical["framed_bytes"],
          "Named profile economical offline signature matches reviewed fee and shape")

print(f"{checks} {profile} wallet CLI checks passed")
