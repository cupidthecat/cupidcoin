"""Exercise deterministic wallets, shared payment selection and fork recovery."""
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
password = "disposable deterministic vault password\n"
backup_password = "disposable independent backup password\n"
checks = 0


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def run(directory, *arguments, secret=None, success=True):
    options = [] if secret is None else ["--passphrase-fd", "0"]
    result = subprocess.run([binary, "--datadir", str(directory), *options, *map(str, arguments)],
                            input=secret or "", text=True, capture_output=True, timeout=60)
    check((result.returncode == 0) == success,
          f"{arguments[0]} returned {result.returncode}: {result.stderr.strip()}")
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


with tempfile.TemporaryDirectory(prefix="cupid-hd-cli-") as temporary:
    root = Path(temporary)
    vaults, node, other, legacy = root / "vaults", root / "node", root / "other", root / "legacy"
    alice, bob = vaults / "alice.chd", vaults / "bob.chd"
    check(data(node, "hd-init", alice, secret=password * 2) == {"receive_count": 0, "change_count": 0},
          "New wallet did not start with empty issuance counters")
    data(node, "hd-init", bob, secret=password * 2)
    check(not node.exists(), "Vault creation opened chainstate")
    r0 = data(node, "hd-address", alice, "receive", secret=password)
    r1 = data(node, "hd-address", alice, "receive", secret=password)
    c0 = data(node, "hd-address", alice, "change", secret=password)
    recipient = data(node, "hd-address", bob, "receive", secret=password)["address"]
    check([r0["index"], r1["index"], c0["index"]] == [0, 1, 0], "Incorrect issuance sequence")
    check(len({r0["address"], r1["address"], c0["address"], recipient}) == 4, "Wallet addresses repeated")
    check(data(node, "hd-owners", alice, "receive", 0, 2, secret=password) == [r0, r1],
          "Export did not reproduce issued receive addresses")
    original = alice.read_bytes()
    run(node, "hd-state", alice, secret="wrong\n", success=False)
    run(node, "hd-init", alice, secret=password * 2, success=False)
    check(alice.read_bytes() == original, "Wrong password or occupied creation changed vault")
    backup = root / "backup" / "alice.chd"
    data(node, "hd-backup", alice, backup, secret=password + backup_password * 2)
    r2 = data(node, "hd-address", alice, "receive", secret=password)
    restored = root / "restored" / "alice.chd"
    check(data(node, "hd-restore", backup, restored, secret=backup_password + password * 2) ==
          {"receive_count": 2, "change_count": 1}, "Backup did not preserve its counter snapshot")
    check(data(node, "hd-recovery-owners", restored, "receive", 2, 1, secret=password) == [r2],
          "Recovery preview did not reproduce a later address")
    data(node, "hd-advance-recovery", restored, 3, 1, secret=password)
    check(data(node, "hd-owners", restored, "receive", 0, 3, secret=password) == [r0, r1, r2],
          "Advanced recovery lost issued owners")
    run(node, "hd-advance-recovery", restored, 2, 1, secret=password, success=False)
    corrupt = root / "backup" / "corrupt.chd"
    raw = bytearray(backup.read_bytes())
    raw[-1] ^= 1
    corrupt.write_bytes(raw)
    corrupt.chmod(0o600)
    run(node, "hd-restore", corrupt, root / "bad-restore" / "wallet.chd",
        secret=backup_password + password * 2, success=False)
    check(not (root / "bad-restore" / "wallet.chd").exists(), "Corrupt backup published a vault")
    check(not node.exists(), "Recovery commands opened node storage")

    legacy_owner = run(legacy, "init", secret=password * 2)
    legacy_before = (legacy / "wallet.cpw").read_bytes()
    run(node, "mine", 1, r0["address"])
    run(node, "mine", 1, r1["address"])
    run(node, "mine", 100, legacy_owner)
    with listener(node) as port:
        check(data(other, "sync", port)["height"] == 102, "Independent node failed to synchronize")
    signed, conflict = root / "payment.bin", root / "conflict.bin"
    payment = data(node, "hd-create-payment", alice, recipient, "60", "0.001", signed, secret=password)
    competing = data(node, "hd-create-payment", alice, recipient, "60", "0.001", conflict, secret=password)
    check(payment["change"]["index"] == 1 and competing["change"]["index"] == 2,
          "Payment reused a change address")
    check(payment["txid"] != competing["txid"] and struct.unpack_from("<I", signed.read_bytes(), 33)[0] == 2,
          "Payment did not combine the two independently derived receive keys")
    before = data(node, "hd-state", alice, secret=password)
    run(node, "hd-create-payment", alice, recipient, "60", "0.001", signed, secret=password, success=False)
    check(data(node, "hd-state", alice, secret=password) == before, "Occupied output reserved another address")
    check(run(node, "submit", signed, payment["txid"]) == payment["txid"], "Multi-key payment rejected")
    run(node, "submit", conflict, competing["txid"], success=False)
    run(node, "mine", 1, legacy_owner)
    check(data(node, "balance", recipient)["confirmed"] == "60.00000000", "Recipient balance mismatch")
    check(data(node, "balance", payment["change"]["address"])["confirmed"] == "39.99900000",
          "Fresh change address did not receive exact change")

    # Partition: the other node mines a longer competing branch. The
    # disconnected payment must return to the local pool after synchronization.
    run(other, "mine", 2, r2["address"])
    with listener(other) as port:
        check(data(node, "sync", port)["height"] == 104, "Higher-work competing chain did not win")
    check(data(node, "balance", recipient)["confirmed"] == "0.00000000", "Disconnected receipt still confirmed")
    pending = data(node, "pending-history", recipient)["entries"]
    check(len(pending) == 1 and pending[0]["txid"] == payment["txid"], "Disconnected payment was not recovered")
    run(node, "mine", 1, legacy_owner)
    check(data(node, "balance", recipient)["confirmed"] == "60.00000000", "Recovered payment did not confirm")
    next_payment = data(node, "hd-send", alice, recipient, "1", "0.001", secret=password)
    check(next_payment["change"]["index"] == 3, "Online send reused change")
    run(node, "mine", 1, legacy_owner)
    check(data(node, "balance", recipient)["confirmed"] == "61.00000000", "Online HD send did not confirm")

    # Migration spends legacy funds into a newly issued deterministic owner.
    # The old encrypted key is retained, and submission remains explicit.
    migration = root / "migration.bin"
    move = data(node, "hd-migrate-payment", legacy / "wallet.cpw", alice, "49.999", "0.001", migration,
                secret=password * 2)
    check(move["recipient"]["index"] == 3 and (legacy / "wallet.cpw").read_bytes() == legacy_before,
          "Migration changed the old key or reused a receive address")
    check(run(node, "submit", migration, move["txid"]) == move["txid"], "Migration payment rejected")
    run(node, "mine", 1, legacy_owner)
    check(data(node, "balance", move["recipient"]["address"])["confirmed"] == "49.99900000",
          "Migration did not fund the deterministic owner")
    check(not (node / "wallet.cpw").exists() and not (other / "wallet.cpw").exists(),
          "Node operations created a single-key wallet")
    run(node, "verify")

print(f"hd_wallet_cli: {checks} checks passed")
