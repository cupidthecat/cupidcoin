"""Exercise authenticated multi-owner requests with an independent offline vault."""
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve())
password = "disposable multi-owner signing password\n"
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


with tempfile.TemporaryDirectory(prefix="cupid-hd-offline-") as temporary:
    root = Path(temporary)
    offline, node = root / "offline", root / "node"
    alice, bob = root / "alice" / "wallet.chd", root / "bob" / "wallet.chd"
    for wallet in (alice, bob):
        run(offline, "hd-init", wallet, secret=password * 2)
    owners = [data(offline, "hd-address", alice, "receive", secret=password)["address"] for _ in range(2)]
    change, second_change = [data(offline, "hd-address", alice, "change", secret=password)["address"]
                             for _ in range(2)]
    foreign, recipient, foreign_change = [data(offline, "hd-address", bob, "receive", secret=password)["address"]
                                          for _ in range(3)]
    original = alice.read_bytes()
    for owner in [*owners, foreign]:
        run(node, "mine", 1, owner)
    run(node, "mine", 100, foreign)
    request, signed = root / "request.cprq", root / "signed.bin"
    txid = run(node, "hd-prepare-payment", change, recipient, "60", "0.001", request, *owners, change)
    review = data(offline, "inspect-payment", request)
    check(review["request_version"] == 3 and review["chain_status"] == "unverified" and
          review["txid"] == txid and review["owner"] is None and
          review["amount"] == "60.00000000" and review["fee"] == "0.00100000" and
          review["input_total"] == "100.00000000" and review["change"] == "39.99900000" and
          len({item["owner"] for item in review["inputs"]}) == 2,
          "Multi-owner request did not authenticate both input values")

    def reject(req=request, expected=txid, destination=recipient, amount="60", fee="0.001",
               index=0, wallet=alice, secret=password):
        run(offline, "hd-sign-payment", wallet, index, req, expected, destination, amount, fee, signed,
            secret=secret, success=False)
        check(not signed.exists(), "Rejected request published a signed transaction")

    reject(expected="00" * 48)
    reject(destination=foreign)
    reject(amount="61")
    reject(fee="0.002")
    reject(index=1)
    reject(index=2)
    reject(wallet=bob)
    reject(secret="incorrect password\n")
    wrong_change = root / "wrong-change.cprq"
    wrong_id = run(node, "hd-prepare-payment", foreign_change, recipient, "60", "0.001", wrong_change,
                   *owners, foreign_change)
    reject(req=wrong_change, expected=wrong_id)
    other_change = root / "other-change.cprq"
    other_id = run(node, "hd-prepare-payment", second_change, recipient, "60", "0.001", other_change,
                   *owners, second_change)
    reject(req=other_change, expected=other_id)
    foreign_input = root / "foreign-input.cprq"
    foreign_id = run(node, "hd-prepare-payment", change, recipient, "60", "0.001", foreign_input,
                     owners[0], foreign, change)
    reject(req=foreign_input, expected=foreign_id)

    raw = request.read_bytes()
    unsigned_length = struct.unpack_from("<I", raw, 8)[0]
    first_parent = 12 + unsigned_length + 8
    first_length = struct.unpack_from("<I", raw, first_parent - 4)[0]
    second_parent = first_parent + first_length + 4
    altered = bytearray(raw)
    for offset, delta in [(first_parent + 41, 1), (second_parent + 41, -1)]:
        amount = struct.unpack_from("<Q", altered, offset)[0]
        struct.pack_into("<Q", altered, offset, amount + delta)
    for name, content in [("altered", altered), ("trailing", raw + b"\x00"), ("truncated", raw[:-1]),
                          ("v2", raw[:4] + struct.pack("<I", 2) + raw[8:]),
                          ("v4", raw[:4] + struct.pack("<I", 4) + raw[8:])]:
        invalid = root / (name + ".cprq")
        invalid.write_bytes(content)
        run(offline, "inspect-payment", invalid, success=False)
        reject(req=invalid)

    check(run(offline, "hd-sign-payment", alice, 0, request, txid, recipient, "60", "0.001", signed,
              secret=password) == txid, "Offline signing did not return the reviewed transaction ID")
    saved = signed.read_bytes()
    run(offline, "hd-sign-payment", alice, 0, request, txid, recipient, "60", "0.001", signed,
        secret=password, success=False)
    check(signed.read_bytes() == saved and alice.read_bytes() == original and not offline.exists(),
          "Signing altered the vault, destination or offline node state")
    check(not (node / "wallet.cpw").exists() and not (node / ".wallet.lock").exists(),
          "Public preparation opened a private wallet")
    check(run(node, "submit", signed, txid) == txid, "Valid multi-owner transaction was rejected")
    run(node, "mine", 1, foreign)
    check(data(node, "balance", recipient)["confirmed"] == "60.00000000" and
          data(node, "balance", change)["confirmed"] == "39.99900000", "Incorrect confirmed payment or change")
    stale = root / "stale.bin"
    run(offline, "hd-sign-payment", alice, 0, request, txid, recipient, "60", "0.001", stale,
        secret=password)
    run(node, "submit", stale, txid, success=False)
    run(node, "verify")

print(f"hd_offline: {checks} checks passed")
