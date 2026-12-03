"""Exercise a payment with independent wallet and regtest node directories."""
import hashlib
import json
import os
from pathlib import Path
from contextlib import contextmanager
import select
import socket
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


def tagged_txid(base):
    tag = b"CupidCoin/txid/v1"
    return hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + base).digest()


def request_bytes(unsigned, parents):
    return (b"CPRQ" + struct.pack("<II", 2, len(unsigned)) + unsigned +
            struct.pack("<I", len(parents)) +
            b"".join(struct.pack("<I", len(parent)) + parent for parent in parents))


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
    check(len(original) < 2097152 and original[:8] == b"CPRQ\x02\x00\x00\x00", "Unexpected package format")
    check(not (node / "wallet.cpw").exists(), "Preparation created a wallet")
    check(not (node / ".wallet.lock").exists(), "Preparation acquired a wallet lock")
    run(node, "prepare-payment", owner, recipient, "60", "0.001", request, success=False)
    check(request.read_bytes() == original, "Preparation replaced an existing file")

    inspected = json.loads(run(root / "no-wallet", "inspect-payment", request))
    check(not (root / "no-wallet").exists(), "Inspection opened local wallet or node data")
    check(inspected["txid"] == txid and inspected["chain_status"] == "unverified" and
          inspected["owner"] == owner and inspected["recipient"] == recipient and
          inspected["amount"] == "60.00000000" and inspected["fee"] == "0.00100000" and
          inspected["input_total"] == "100.00000000" and inspected["change"] == "39.99900000",
          "Inspection did not show the authenticated payment details")

    def reject(source, address=recipient, amount="60", fee="0.001", signer=wallet, secret=password,
               expected=txid):
        run(signer, "sign-payment", source, expected, address, amount, fee, signed, secret=secret, success=False)
        check(not signed.exists(), "Rejected signing request published a transaction")

    reject(request, address=owner)
    reject(request, amount="61")
    reject(request, fee="0.002")
    reject(request, signer=other)
    reject(request, secret="wrong password\n")
    reject(request, expected="11" * 48)
    unsigned_size = struct.unpack_from("<I", original, 8)[0]
    count = struct.unpack_from("<I", original, 12 + 33)[0]
    check(count == 2, "Fixture did not select multiple inputs")
    output_start = 12 + 37 + count * 56 + 4
    parent_count = 12 + unsigned_size
    check(struct.unpack_from("<I", original, parent_count)[0] == count,
          "Fixture should contain two different coinbase parents")
    parents = []
    parent_offsets = []
    cursor = parent_count + 4
    for _ in range(count):
        length = struct.unpack_from("<I", original, cursor)[0]
        parent_offsets.append(cursor + 4)
        parents.append(original[cursor + 4:cursor + 4 + length])
        cursor += 4 + length
    check(cursor == len(original), "Parent framing did not consume request")
    for i, parent in enumerate(parents):
        expected_parent = original[12 + 37 + 56 * i:12 + 37 + 56 * i + 48]
        check(tagged_txid(parent) == expected_parent, "Coinbase parent hash did not match input")
    unsigned = original[12:parent_count]
    check(tagged_txid(unsigned[:-8 * count]).hex() == txid, "Independent unsigned transaction hash mismatch")

    malformed = [original[:-1], original + b"\x00", b"\x00" * 2097153]
    for offset, replacement in (
        (0, b"BAD!"), (4, struct.pack("<I", 1)), (8, struct.pack("<I", 15658)),
        (12 + 4, struct.pack("<I", 0)),  # wrong network
        (12 + 37 + 48, struct.pack("<I", 1)),  # nonexistent output index
        (12 + 37 + 56, original[12 + 37:12 + 37 + 56]),  # duplicate input
        (output_start + 58 + 10, b"\x01" * 48),  # foreign change owner
        (parent_count, struct.pack("<I", 1)),
        (parent_count + 4, struct.pack("<I", 15658)),
        (parent_offsets[0] + 41, struct.pack("<Q", 0)),
        (parent_offsets[0] + 41, struct.pack("<Q", (1 << 64) - 1)),
        (parent_offsets[0] + 51, b"\x00" * 48),
    ):
        changed = bytearray(original)
        changed[offset:offset + len(replacement)] = replacement
        malformed.append(changed)
    for i, data in enumerate(malformed):
        invalid = root / f"invalid-{i}.cprq"
        invalid.write_bytes(data)
        run(root / "no-wallet", "inspect-payment", invalid, success=False)
        reject(invalid)

    # A dishonest preparer alters both parent amounts to preserve their sum.
    # Hash authentication must fail before any private key is needed.
    forged = bytearray(original)
    first = struct.unpack_from("<Q", forged, parent_offsets[0] + 41)[0]
    second = struct.unpack_from("<Q", forged, parent_offsets[1] + 41)[0]
    struct.pack_into("<Q", forged, parent_offsets[0] + 41, first + 1)
    struct.pack_into("<Q", forged, parent_offsets[1] + 41, second - 1)
    forged_request = root / "forged.cprq"
    forged_request.write_bytes(forged)
    run(root / "no-wallet", "inspect-payment", forged_request, success=False)
    reject(forged_request)
    swapped = root / "swapped.cprq"
    swapped.write_bytes(request_bytes(unsigned, parents[::-1]))
    reject(swapped)
    # Reordering both the inputs and the corresponding parents is otherwise
    # valid and preserves the displayed recipient, change and fee.
    alternate = root / "alternate.cprq"
    reordered = unsigned[:37] + unsigned[93:149] + unsigned[37:93] + unsigned[149:]
    alternate.write_bytes(request_bytes(reordered, parents[::-1]))
    alt = json.loads(run(root / "no-wallet", "inspect-payment", alternate))
    check(alt["txid"] != txid and alt["fee"] == inspected["fee"], "Substitution fixture changed payment intent")
    reject(alternate)
    fifo = root / "request-pipe"
    os.mkfifo(fifo)
    run(root / "no-wallet", "inspect-payment", fifo, success=False)

    # The bounded format also handles regular parents with maximal unsigned
    # bases. This synthetic fixture authenticates contents, not chain membership.
    network = 0x43555052
    owner_bytes = parents[0][51:99]
    small_output = struct.pack("<QH", 10000, 1) + owner_bytes
    parent_inputs = b"".join(bytes([i + 1]) * 48 + struct.pack("<II", 0, 0xffffffff)
                             for i in range(128))
    parent_bases = [struct.pack("<IIBQQQI", 1, network, 0, i + 1, 0, 0, 128) +
                    parent_inputs + struct.pack("<I", 128) + small_output * 128
                    for i in range(128)]
    empty_witnesses = bytes(8 * 128)
    maximum_parents = [base + empty_witnesses for base in parent_bases]
    maximum_inputs = b"".join(tagged_txid(base) + struct.pack("<II", 0, 0xffffffff)
                               for base in parent_bases)
    maximum_tx = (struct.pack("<IIBQQQI", 1, network, 0, 0, 0, 0, 128) + maximum_inputs +
                  struct.pack("<I", 2) + small_output * 2 + empty_witnesses)
    maximum = root / "maximum.cprq"
    maximum.write_bytes(request_bytes(maximum_tx, maximum_parents))
    check(maximum.stat().st_size == 2012973, "Maximum request size calculation changed")
    large = json.loads(run(root / "no-wallet", "inspect-payment", maximum))
    check(len(large["inputs"]) == 128 and large["input_total"] == "0.01280000" and
          large["fee"] == "0.01260000" and large["chain_status"] == "unverified",
          "Maximum request inspection returned incorrect amounts")
    same_id = tagged_txid(parent_bases[0])
    duplicate_parent_tx = (struct.pack("<IIBQQQI", 1, network, 0, 0, 0, 0, 2) +
                           same_id + struct.pack("<II", 0, 0xffffffff) +
                           same_id + struct.pack("<II", 1, 0xffffffff) +
                           struct.pack("<I", 1) + small_output + bytes(16))
    shared = root / "shared.cprq"
    shared.write_bytes(request_bytes(duplicate_parent_tx, maximum_parents[:1]))
    shared_info = json.loads(run(root / "no-wallet", "inspect-payment", shared))
    check(len(shared_info["inputs"]) == 2 and shared_info["fee"] == "0.00010000",
          "Two outputs from one parent did not authenticate")
    shared.write_bytes(request_bytes(duplicate_parent_tx, maximum_parents[:1] * 2))
    run(root / "no-wallet", "inspect-payment", shared, success=False)

    check(run(wallet, "sign-payment", request, txid, recipient, "60", "0.001", signed,
              secret=password) == txid, "Signing changed the transaction identifier")
    signed_bytes = signed.read_bytes()
    run(wallet, "sign-payment", request, txid, recipient, "60", "0.001", signed,
        secret=password, success=False)
    check(signed.read_bytes() == signed_bytes, "Signer overwrote a transaction file")
    check(snapshot(wallet) == wallet_before, "Signer changed wallet or chain files")
    check(request.read_bytes() == original, "Signer changed its source request")
    run(root / "wrong-id-submit", "submit", signed, "11" * 48, success=False)
    check(not (root / "wrong-id-submit").exists(), "Substitution check opened node storage")
    # Synchronize another node, relay the signed file through TCP, mine there,
    # then synchronize back. Neither connected node has the signing key.
    remote = root / "remote"
    with listener(node) as port:
        sync = json.loads(run(remote, "sync", port))
        check(sync["height"] == 102 and sync["stop"] == "complete", "Remote node did not synchronize")
    with listener(remote) as port:
        run(root / "relay", "relay", port, signed, "11" * 48, success=False)
        check(run(root / "relay", "relay", port, signed, txid) == txid, "Remote node rejected signed payment")
    check(json.loads(run(remote, "info"))["mempool"] == 1, "Relayed transaction was not durable")
    run(remote, "mine", 1, owner)
    with listener(remote) as port:
        check(json.loads(run(node, "sync", port))["height"] == 103, "Confirmation did not synchronize back")
    balance = json.loads(run(node, "balance", recipient))
    check(balance["confirmed"] == "60.00000000", "Recipient did not receive the expected amount")
    check(not (remote / "wallet.cpw").exists(), "Remote miner acquired a wallet")
    run(node, "submit", signed, success=False)
    # Hash authentication is not a claim of unspentness: signing a previously
    # reviewed request is possible offline even after its inputs are spent.
    stale = root / "stale.bin"
    check(run(wallet, "sign-payment", request, txid, recipient, "60", "0.001", stale,
              secret=password) == txid, "Offline signer incorrectly depends on current chain state")
    run(node, "submit", stale, success=False)
    run(node, "verify")

print(f"offline_payment: {checks} checks passed")
