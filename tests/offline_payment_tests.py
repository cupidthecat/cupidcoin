"""Exercise a payment with independent wallet and regtest node directories."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve())
password = "disposable offline payment password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def run(directory, *args, secret=None, success=True):
    options = [] if secret is None else ["--passphrase-fd", "0"]
    result = subprocess.run([binary, "--datadir", str(directory), *options, *map(str, args)],
                            input=secret or "", text=True, capture_output=True, timeout=30)
    check((result.returncode == 0) == success,
          f"{args[0]} returned {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def snapshot(directory):
    return {p.name: hashlib.sha256(p.read_bytes()).digest()
            for p in directory.iterdir() if p.is_file()}


with tempfile.TemporaryDirectory(prefix="cupid-offline-payment-") as temporary:
    root = Path(temporary)
    wallet, node, other = root / "wallet", root / "node", root / "other"
    owner = run(wallet, "init", secret=password * 2)
    recipient = run(other, "init", secret=password * 2)
    # A real signer may have no chain files, or may have a stale/damaged copy.
    (wallet / "chainstate.sqlite").write_bytes(b"damaged local chainstate")
    wallet_before = snapshot(wallet)
    run(node, "mine", 102, owner)
    check(not (node / "wallet.cpw").exists(), "Funding required a wallet on the node")
    request = root / "unsigned.cprq"
    signed = root / "signed.bin"
    txid = run(node, "prepare-payment", owner, recipient, "60", "0.001", request)
    original = request.read_bytes()
    check(len(original) < 16384 and original[:4] == b"CPRQ", "Unexpected package format")
    check(not (node / "wallet.cpw").exists(), "Preparation created a wallet")
    check(not (node / ".wallet.lock").exists(), "Preparation acquired a wallet lock")
    run(node, "prepare-payment", owner, recipient, "60", "0.001", request, success=False)
    check(request.read_bytes() == original, "Preparation replaced an existing file")

    def reject(source, address=recipient, amount="60", fee="0.001", signer=wallet, secret=password):
        run(signer, "sign-payment", source, address, amount, fee, signed, secret=secret, success=False)
        check(not signed.exists(), "Rejected signing request published a transaction")

    reject(request, address=owner)
    reject(request, amount="61")
    reject(request, fee="0.002")
    reject(request, signer=other)
    reject(request, secret="wrong password\n")
    unsigned_size = struct.unpack_from("<I", original, 8)[0]
    count = struct.unpack_from("<I", original, 12 + 33)[0]
    check(count == 2, "Fixture did not select multiple inputs")
    output_start = 12 + 37 + count * 56 + 4
    prevout_count = 12 + unsigned_size
    prevout_start = prevout_count + 4
    check(struct.unpack_from("<I", original, prevout_count)[0] == count,
          "Package does not contain one previous output per input")

    malformed = [original[:-1], original + b"\x00", b"\x00" * 16385]
    for offset, replacement in (
        (0, b"BAD!"), (4, struct.pack("<I", 2)), (8, struct.pack("<I", 16385)),
        (12 + 4, struct.pack("<I", 0)),  # wrong network
        (12 + 37 + 56, original[12 + 37:12 + 37 + 56]),  # duplicate input
        (output_start + 58 + 10, b"\x01" * 48),  # foreign change owner
        (prevout_count, struct.pack("<I", 1)),
        (prevout_start, struct.pack("<Q", 0)),
        (prevout_start, struct.pack("<Q", (1 << 64) - 1)),
        (prevout_start + 10, b"\x00" * 48),
    ):
        changed = bytearray(original)
        changed[offset:offset + len(replacement)] = replacement
        malformed.append(changed)
    for i, data in enumerate(malformed):
        invalid = root / f"invalid-{i}.cprq"
        invalid.write_bytes(data)
        reject(invalid)

    # A dishonest node can lie about the individual previous outputs while
    # preserving the displayed total. All signatures bind all claimed values,
    # so those signatures cannot authorize a spend of the real outputs.
    forged = bytearray(original)
    first = struct.unpack_from("<Q", forged, prevout_start)[0]
    second = struct.unpack_from("<Q", forged, prevout_start + 58)[0]
    struct.pack_into("<Q", forged, prevout_start, first + 1)
    struct.pack_into("<Q", forged, prevout_start + 58, second - 1)
    forged_request = root / "forged.cprq"
    forged_request.write_bytes(forged)
    forged_signed = root / "forged.bin"
    check(run(wallet, "sign-payment", forged_request, recipient, "60", "0.001", forged_signed,
              secret=password) == txid, "Witness unexpectedly changed transaction ID")
    run(node, "submit", forged_signed, success=False)

    check(run(wallet, "sign-payment", request, recipient, "60", "0.001", signed,
              secret=password) == txid, "Signing changed the transaction identifier")
    signed_bytes = signed.read_bytes()
    run(wallet, "sign-payment", request, recipient, "60", "0.001", signed,
        secret=password, success=False)
    check(signed.read_bytes() == signed_bytes, "Signer overwrote a transaction file")
    check(snapshot(wallet) == wallet_before, "Signer changed wallet or chain files")
    check(request.read_bytes() == original, "Signer changed its source request")
    check(run(node, "submit", signed) == txid, "Independent node rejected the genuine payment")
    run(node, "mine", 1, owner)
    balance = json.loads(run(node, "balance", recipient))
    check(balance["confirmed"] == "60.00000000", "Recipient did not receive the expected amount")
    run(node, "submit", signed, success=False)
    run(node, "verify")

print(f"offline_payment: {checks} checks passed")
