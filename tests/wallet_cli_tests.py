"""Check offline wallet recovery and serialization using disposable directories."""
import fcntl
import hashlib
import os
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile


binary = str(Path(sys.argv[1]).resolve())
password = "disposable wallet recovery passphrase"
checks = 0
node_files = ("blocks.log", "chainstate.sqlite", "chainstate.required", "mempool.dat")


def check(condition, reason):
    global checks
    if not condition:
        raise AssertionError(reason)
    checks += 1


def command(directory, *arguments, legacy=False):
    option = ["--plaintext-regtest"] if legacy else ["--passphrase-fd", "0"]
    return [binary, "--datadir", str(directory), *option, *map(str, arguments)]


def run(directory, *arguments, success=True, legacy=False, creation=False, secret=None):
    supplied = (password + "\n") * (2 if creation else 1) if secret is None else secret
    result = subprocess.run(command(directory, *arguments, legacy=legacy),
                            input=supplied, text=True, capture_output=True, timeout=30)
    check((result.returncode == 0) == success,
          f"{arguments[0]} returned {result.returncode}: {result.stderr.strip()}")
    return result.stdout.strip()


def hashes(directory, names):
    return {name: hashlib.sha256((directory / name).read_bytes()).hexdigest() for name in names}


def corrupt_node_files(directory):
    for name in node_files:
        (directory / name).write_bytes(b"disposable damaged node data: " + name.encode())
    return hashes(directory, node_files)


def pair(first, second, secret_first, secret_second):
    processes = [subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.PIPE, text=True) for args in (first, second)]
    results = []
    try:
        # Both processes exist before either passphrase is supplied.
        for process, secret in zip(processes, (secret_first, secret_second)):
            try:
                process.stdin.write(secret)
            except BrokenPipeError:
                pass  # A process can reject the lock before reading input.
            try:
                process.stdin.close()
            except BrokenPipeError:
                pass
            process.stdin = None
        for process in processes:
            stdout, stderr = process.communicate(timeout=30)
            results.append((process.returncode, stdout.strip(), stderr.strip()))
        return results
    finally:
        for process in processes:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)


with tempfile.TemporaryDirectory(prefix="cupid-wallet-cli-") as temporary:
    root = Path(temporary)
    # Argument errors must not even create the requested directory or lock.
    invalid = [
        ("init", "extra"), ("address", "extra"), ("wallet-migrate", "extra"),
        ("wallet-passphrase-change", "extra"),
        ("wallet-backup",), ("wallet-restore",), ("wallet-backup", ""),
        ("wallet-restore", "."), ("wallet-backup", ".."),
    ]
    for number, arguments in enumerate(invalid):
        directory = root / f"bad-arguments-{number}"
        run(directory, *arguments, success=False)
        check(not directory.exists(), "Malformed wallet arguments created filesystem state")
    directory = root / "bad-plaintext"
    run(directory, "wallet-backup", root / "unused.cpw", legacy=True, success=False)
    check(not directory.exists(), "Invalid plaintext backup initialized a directory")
    directory = root / "bad-plaintext-rotation"
    run(directory, "wallet-passphrase-change", legacy=True, success=False)
    check(not directory.exists(), "Invalid plaintext rotation initialized a directory")

    original = root / "nested" / "original"
    address = run(original, "init", creation=True)
    check(all(not (original / name).exists() for name in node_files),
          "Wallet creation opened node storage")
    check((original.stat().st_mode & 0o777) == 0o700, "New wallet directory is not private")
    lock_inode = (original / ".wallet.lock").stat().st_ino
    original_bytes = (original / "wallet.cpw").read_bytes()
    snapshot = corrupt_node_files(original)
    check(run(original, "address") == address, "Damaged node files blocked wallet address")
    check(run(original, "init") == address, "Damaged node files blocked existing wallet unlock")
    backup = root / "recovery.cpw"
    check(run(original, "wallet-backup", backup) == address, "Damaged node files blocked backup")
    check(hashes(original, node_files) == snapshot, "Wallet recovery altered node files")
    check((original / "wallet.cpw").read_bytes() == original_bytes, "Backup changed the wallet")
    check((original / ".wallet.lock").stat().st_ino == lock_inode, "Wallet lock was replaced")
    backup_bytes = backup.read_bytes()
    run(original, "wallet-backup", backup, success=False)
    check(backup.read_bytes() == backup_bytes, "Existing backup was overwritten")
    run(original, "wallet-backup", root / "wrong-password.cpw", secret="wrong\n", success=False)
    check(not (root / "wrong-password.cpw").exists(), "Wrong password published a backup")

    new_password = "another disposable wallet passphrase"
    rotation_input = password + "\n" + (new_password + "\n") * 2
    for secret in ("wrong\n" + (new_password + "\n") * 2,
                   password + "\nshort\nshort\n",
                   password + "\n" + new_password + "\nwrong confirmation\n",
                   password + "\n" + new_password + "\n"):
        run(original, "wallet-passphrase-change", secret=secret, success=False)
        check((original / "wallet.cpw").read_bytes() == original_bytes,
              "Rejected rotation changed encrypted wallet")
    check(run(original, "wallet-passphrase-change", secret=rotation_input) == address,
          "Passphrase rotation changed the receiving address")
    check(run(original, "address", secret=new_password + "\n") == address,
          "Rotated wallet cannot unlock")
    run(original, "address", success=False)
    check(backup.read_bytes() == backup_bytes, "Rotation changed an earlier backup")
    check(hashes(original, node_files) == snapshot, "Rotation altered damaged node files")
    check((original / ".wallet.lock").stat().st_ino == lock_inode, "Rotation replaced the lock")
    rotated_backup = root / "rotated-backup.cpw"
    check(run(original, "wallet-backup", rotated_backup, secret=new_password + "\n") == address,
          "Rotated wallet cannot create a backup")
    check(run(root / "rotated-restored", "wallet-restore", rotated_backup,
              secret=new_password + "\n") == address, "Rotated backup failed recovery")

    restored = root / "restored"
    restored.mkdir(mode=0o750)
    restored_snapshot = corrupt_node_files(restored)
    run(restored, "wallet-restore", backup, secret="wrong\n", success=False)
    check(not (restored / "wallet.cpw").exists(), "Wrong password published a restored wallet")
    check(run(restored, "wallet-restore", backup) == address, "Backup restored a different owner")
    check((restored.stat().st_mode & 0o777) == 0o750, "Restore changed existing directory permissions")
    check(hashes(restored, node_files) == restored_snapshot, "Restore altered damaged node files")
    check(backup.read_bytes() == backup_bytes, "Restore changed its source backup")
    restored_bytes = (restored / "wallet.cpw").read_bytes()
    run(restored, "wallet-restore", backup, success=False)
    check((restored / "wallet.cpw").read_bytes() == restored_bytes, "Restore replaced an existing wallet")

    # Recovery into a new directory still works when the former device contents
    # are unavailable to the command; only the separate backup is supplied.
    original.rename(root / "offline-original-device")
    recovered = root / "lost-device" / "wallet"
    check(run(recovered, "wallet-restore", backup) == address, "Lost-device recovery changed identity")
    check(run(recovered, "address") == address, "Recovered wallet could not be reopened")
    check(all(not (recovered / name).exists() for name in node_files),
          "Lost-device wallet restoration initialized node storage")
    # Node commands are now explicit: fund the recovered identity, sign with the
    # restored wallet, and independently admit its serialized payment.
    run(recovered, "mine", "101")
    payment = root / "recovered-payment.bin"
    payment_id = run(recovered, "create-payment", address, "1", "0.00001", payment)
    check(run(recovered, "submit", payment) == payment_id, "CLI-restored wallet could not sign a valid payment")

    occupied = root / "occupied"
    occupied.mkdir()
    (occupied / "wallet.cpw").write_bytes(b"preserve this damaged wallet")
    damaged = (occupied / "wallet.cpw").read_bytes()
    run(occupied, "wallet-restore", backup, success=False)
    check((occupied / "wallet.cpw").read_bytes() == damaged, "Restore destroyed an occupied corrupt wallet")
    corrupt_backup = root / "corrupt-backup.cpw"
    corrupt_backup.write_bytes(backup_bytes[:-1])
    corrupt_backup.chmod(0o600)
    invalid_restore = root / "invalid-restore"
    run(invalid_restore, "wallet-restore", corrupt_backup, success=False)
    check(not (invalid_restore / "wallet.cpw").exists(), "Corrupt backup created a wallet")
    check(corrupt_backup.read_bytes() == backup_bytes[:-1], "Failed restore changed its corrupt source")

    legacy = root / "legacy"
    legacy_address = run(legacy, "init", legacy=True)
    legacy_bytes = (legacy / "wallet.pem").read_bytes()
    legacy_snapshot = corrupt_node_files(legacy)
    check(run(legacy, "wallet-migrate", creation=True) == legacy_address, "Migration changed identity")
    check((legacy / "wallet.pem").read_bytes() == legacy_bytes, "Migration changed its plaintext source")
    check(hashes(legacy, node_files) == legacy_snapshot, "Migration altered damaged node files")

    # The wallet lock is independent of a live node's blocks.log lock.
    live = root / "live"
    live_address = run(live, "init", creation=True)
    with socket.socket() as available:
        available.bind(("127.0.0.1", 0))
        port = available.getsockname()[1]
    server = subprocess.Popen([binary, "--datadir", str(live), "serve", str(port)],
                              text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        ready, _, _ = select.select([server.stdout], [], [], 10)
        check(bool(ready) and server.stdout.readline().strip()
              == f"Starting regtest peer listener at 127.0.0.1:{port}",
              "Live node did not start")
        names = [item.name for item in live.iterdir() if item.name not in ("wallet.cpw", ".wallet.lock")]
        live_snapshot = hashes(live, names)
        check(run(live, "address") == live_address, "Running node blocked wallet address")
        check(run(live, "wallet-backup", root / "live-backup.cpw") == live_address,
              "Running node blocked wallet backup")
        check(run(live, "wallet-passphrase-change", secret=rotation_input) == live_address,
              "Running node blocked passphrase rotation")
        check(run(live, "address", secret=new_password + "\n") == live_address,
              "Rotated live-node wallet could not be reopened")
        check(hashes(live, names) == live_snapshot, "Wallet operation altered live node files")
    finally:
        server.terminate()
        try:
            server.communicate(timeout=5)
        except subprocess.TimeoutExpired:
            server.kill()
            server.communicate(timeout=5)

    # Retain the same lock inode while proving cross-process exclusion.
    with (recovered / ".wallet.lock").open("r+b") as locked:
        fcntl.flock(locked, fcntl.LOCK_EX | fcntl.LOCK_NB)
        run(recovered, "address", success=False)
        run(recovered, "wallet-passphrase-change", secret=rotation_input, success=False)
    check(run(recovered, "address") == address, "Wallet lock could not be reacquired")
    race = root / "creation-race"
    results = pair(command(race, "init"), command(race, "init", legacy=True),
                   (password + "\n") * 2, "")
    check(sum(code == 0 for code, _, _ in results) == 1, f"Creation race had unexpected outcomes: {results}")
    check((race / "wallet.cpw").exists() != (race / "wallet.pem").exists(),
          "Concurrent initialization published two wallet identities")

    migration_race = root / "migration-race"
    race_address = run(migration_race, "init", legacy=True)
    race_source = (migration_race / "wallet.pem").read_bytes()
    results = pair(command(migration_race, "wallet-migrate"), command(migration_race, "wallet-migrate"),
                   (password + "\n") * 2, (password + "\n") * 2)
    check(sum(code == 0 for code, _, _ in results) == 1, f"Migration race had unexpected outcomes: {results}")
    check(run(migration_race, "address") == race_address, "Concurrent migration changed wallet identity")
    check((migration_race / "wallet.pem").read_bytes() == race_source, "Concurrent migration changed source")

print(f"wallet_cli: {checks} checks passed; offline recovery, live node and concurrent wallet operations")
