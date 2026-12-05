"""Check historical and current wallet queries on nodes with body omissions."""
from contextlib import closing, contextmanager
from hashlib import sha3_384
import json
from pathlib import Path
import select
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile


core, history_tool = (Path(path).resolve() for path in sys.argv[1:3])
password = "test wallet history passphrase\n"
backup_password = "test backup history passphrase\n"


def execute(command, *args, secret=None, error=None):
    result = subprocess.run([*command, *map(str, args)], input=secret, text=True,
                            capture_output=True, timeout=45)
    assert (result.returncode == 0) == (error is None), (args, result.stderr)
    if error is not None:
        assert not result.stdout and error in result.stderr, (args, result.stdout, result.stderr)
    return result.stdout.strip()


@contextmanager
def service(command, startup):
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        endpoint = f"127.0.0.1:{listener.getsockname()[1]}"
    process = subprocess.Popen([*command, *startup, "run", "--listen", endpoint, "--local-rpc"],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        assert select.select([process.stdout], [], [], 10)[0] and process.stdout.readline().startswith("Running ")
        yield
    finally:
        process.terminate()
        try:
            _, errors = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise
        assert process.returncode == 0, errors


def frame(payload):
    return struct.pack("<I", len(payload)) + payload


def fee_request(version, scope):
    return bytes((version, 9)) + scope + struct.pack("<QB", 1, 0)


def raw_reply(directory, payload):
    with socket.socket(socket.AF_UNIX) as connection:
        connection.settimeout(5)
        connection.connect(str(directory / "local-rpc.sock"))
        connection.sendall(frame(payload))
        connection.shutdown(socket.SHUT_WR)
        with connection.makefile("rb") as stream:
            length, = struct.unpack("<I", stream.read(4))
            reply = stream.read(length)
            assert len(reply) == length and not stream.read(1)
            return reply


def exchange_fabricated_replies(command, directory, query, exchanges):
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(path))
        path.chmod(0o600)
        listener.listen()
        listener.settimeout(5)
        process = subprocess.Popen([*command, *map(str, query)], stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True)
        try:
            for request, reply in exchanges:
                with listener.accept()[0] as peer:
                    peer.settimeout(5)
                    with peer.makefile("rb") as stream:
                        assert stream.read() == frame(request)
                    peer.sendall(frame(reply))
            output, errors = process.communicate(timeout=10)
            return process.returncode, output, errors
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)
            path.unlink()


def reject_fabricated_reply(command, directory, request, reply, reason, query=("rpc-fee-observe", "1")):
    code, output, errors = exchange_fabricated_replies(command, directory, query, [(request, reply)])
    assert code != 0 and not output and reason in errors, (output, errors)


def index_checkpoint(directory):
    with closing(sqlite3.connect(directory / "wallet-history.sqlite")) as db:
        tip, height = db.execute("SELECT tip,height FROM history_meta").fetchone()
        rows = db.execute("SELECT count(*) FROM history_blocks").fetchone()[0]
    assert height == rows
    return tip.hex(), height


def exercise(root, profile):
    directory = root / profile
    command = [core, "--network", profile, "--datadir", directory]
    wallet_command = [*command, "--passphrase-fd", "0"]
    vault, backup, restored = (root / f"{profile}-{name}.chd" for name in ("original", "backup", "restored"))
    execute(wallet_command, "hd-init", vault, secret=password * 2)
    execute(wallet_command, "hd-backup", vault, backup, secret=password + backup_password * 2)
    address = json.loads(execute(wallet_command, "hd-address", vault, "receive", secret=password))["address"]
    execute(wallet_command, "hd-restore", backup, restored, secret=backup_password + password * 2)
    vault_before = restored.read_bytes()

    first = json.loads(execute(command, "mine", "1", address))
    execute(command, "history-indexed", address, "1", "1")
    assert index_checkpoint(directory) == (first["tip"], 1)
    complete = json.loads(execute(command, "mine", "2", address))
    for step in ("enable-branch-state", "enable-block-metadata", "separate-block-bodies"):
        execute(command, step)
    anchor = execute(command, "restart-anchor")
    archive = root / f"{profile}.archive"
    commitment = json.loads(execute([history_tool], "export", profile, directory, archive))["commitment"]
    db_path = directory / "chainstate.sqlite"
    with closing(sqlite3.connect(db_path)) as db, db:
        ident, digest, canonical = db.execute(
            "SELECT b.id,b.body_hash,p.body FROM blocks b JOIN block_bodies p ON p.arrival=b.arrival WHERE b.arrival=3"
        ).fetchone()
        genesis = db.execute("SELECT value FROM metadata WHERE key='genesis'").fetchone()[0]
        tag = b"CupidCoin/chainstate-body-omission/v1"
        proof = sha3_384(len(tag).to_bytes(4, "little") + tag + (3).to_bytes(8, "little") + ident + digest).digest()
        db.execute("UPDATE block_bodies SET body=NULL,omitted=? WHERE arrival=3", (proof,))

    startup = ("--restart-anchor", anchor, "--allow-omitted-bodies")
    missing = f"block body is explicitly omitted: {ident.hex()}"
    direct = [*command, *startup]
    assert len(json.loads(execute(direct, "history", address, "1", "2"))["entries"]) == 2
    execute(direct, "history", address, "2", "2", error=missing)
    for query in (("history-indexed", address, "1", "1"), ("watch-history-indexed", "1", "1", address)):
        execute([*direct, "--disk-selected-state", "--indexed-chain-metadata"], *query, error=missing)
        assert index_checkpoint(directory) == (first["tip"], 1)
    execute(direct, "watch-history", "2", "2", address, error=missing)
    execute(direct, "fee-observe", "2", error=missing)
    for scan in ("hd-recovery-scan", "hd-recovery-scan-indexed"):
        execute([*direct, "--passphrase-fd", "0"], scan, restored, "1", "0", secret=password, error=missing)
        assert restored.read_bytes() == vault_before

    version, scope = (1, b"") if profile == "regtest" else (2, canonical[4:8] + genesis)
    request = fee_request(version, scope)
    reply = bytes((version, 9, 2)) + scope + ident
    with service(command, startup):
        assert raw_reply(directory, request) == reply
        execute(command, "rpc-watch-history", "2", "2", address, error=missing)
        execute(command, "rpc-fee-observe", "2", error=missing)
        execute(wallet_command, "hd-recovery-scan-rpc", restored, "1", "0", secret=password, error=missing)
        assert restored.read_bytes() == vault_before
        execute(command, "rpc-fee-observe", "2", "11" * 48, error="Local RPC request rejected by node")
        assert len(json.loads(execute(command, "rpc-watch-history", "1", "2", address))["entries"]) == 2
        assert json.loads(execute(command, "rpc-info"))["tip"] == complete["tip"]

    reject_fabricated_reply(command, directory, request, reply + b"\0", "Trailing local RPC fields")
    if scope:
        wrong_scope = scope[:4] + bytes(48)
        reject_fabricated_reply(command, directory, request, bytes((version, 9, 2)) + wrong_scope + ident,
                                "Local RPC reply network or genesis mismatch")

    with closing(sqlite3.connect(db_path)) as db, db:
        retained = db.execute("SELECT body FROM block_bodies WHERE arrival=2").fetchone()[0]
        damaged = retained[:-1] + bytes((retained[-1] ^ 1,))
        db.execute("UPDATE block_bodies SET body=? WHERE arrival=2", (damaged,))
    execute(direct, "history", address, "2", "1", error="chainstate block checksum failed")
    with service(command, startup):
        execute(command, "rpc-watch-history", "2", "1", address, error="Local RPC request rejected by node")
        assert json.loads(execute(command, "rpc-info"))["tip"] == complete["tip"]
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE block_bodies SET body=? WHERE arrival=2", (retained,))
    result = json.loads(execute([history_tool], "restore-omissions", profile, archive, directory, commitment))
    assert result["restored_bodies"] == 1
    assert json.loads(execute(command, "verify"))["tip"] == complete["tip"]
    scans = []
    for scan in ("hd-recovery-scan", "hd-recovery-scan-indexed"):
        output = execute(wallet_command, scan, restored, "1", "0", secret=password)
        scans.append([json.loads(line) for line in output.splitlines()])
    with service(command, ()):
        output = execute(wallet_command, "hd-recovery-scan-rpc", restored, "1", "0",
                         complete["tip"], secret=password)
        scans.append([json.loads(line) for line in output.splitlines()])
        execute(wallet_command, "hd-recovery-scan-rpc", restored, "1", "0", first["tip"],
                secret=password, error="recovery tip changed")
    assert scans[0] == scans[1] == scans[2] and scans[0][0]["matches"][0]["first_received_height"] == 1
    assert scans[0][-1]["type"] == "summary" and scans[0][-1]["tip"] == complete["tip"]
    assert not scans[0][-1]["counters_advanced"] and restored.read_bytes() == vault_before
    if profile != "regtest":
        assert scans[0][-1]["issuance_suspended"]
    assert index_checkpoint(directory) == (complete["tip"], 3)
    if profile == "regtest":
        late = json.loads(execute(wallet_command, "hd-address", vault, "change", secret=password))["address"]
        execute(command, "mine", "14", address)
        tail = json.loads(execute(command, "mine", "1", late))
        expected = execute(wallet_command, "hd-recovery-scan", restored, "2", "1", secret=password)
        with service(command, ()):
            actual = execute(wallet_command, "hd-recovery-scan-rpc", restored, "2", "1", secret=password)
        pages = [json.loads(line) for line in actual.splitlines()]
        assert actual == expected and pages[1]["matches"][0]["first_received_height"] == 18
        assert pages[-1]["tip"] == tail["tip"] and restored.read_bytes() == vault_before


def observe_pruned_wallet(root):
    directory = root / "pruned-wallet"
    command = [core, "--network", "regtest", "--datadir", directory]
    wallet = [*command, "--passphrase-fd", "0"]
    vault = root / "pruned-wallet.chd"
    execute(wallet, "hd-init", vault, secret=password * 2)
    owner = json.loads(execute(wallet, "hd-address", vault, "receive", secret=password))["address"]
    miner, payee, next_payee = [execute(command, "owner-address", byte * 48) for byte in ("a5", "b6", "c7")]
    execute(command, "mine", "1", owner)
    execute(command, "mine", "99", miner)

    def sign(recipient, value, path):
        return json.loads(execute(wallet, "hd-create-payment", vault, recipient, value, "0.001", path,
                                  secret=password))

    confirmed_file, pending_file, competing_file = (root / (name + ".tx")
                                                   for name in ("confirmed", "pending", "competing"))
    competing = sign(next_payee, "1.50", competing_file)["txid"]
    competing_query = ("payment-status", competing_file, competing)
    assert json.loads(execute(command, *competing_query))["inputs"] == "present"
    confirmed = sign(payee, "1.25", confirmed_file)["txid"]
    assert execute(command, "submit", confirmed_file, confirmed) == confirmed
    assert json.loads(execute(command, *competing_query))["inputs"] == "reserved"
    confirmation = json.loads(execute(command, "mine", "1", miner))
    tip = json.loads(execute(command, "mine", "1", miner))
    receipt = sign(next_payee, "2.50", pending_file)
    pending = receipt["txid"]
    assert execute(command, "submit", pending_file, pending) == pending
    saved_bump = root / "retained-parents-bump.cprq"
    bump_args = (pending, receipt["change"]["address"], next_payee, "2.50", "0.002")
    quote = json.loads(execute(command, "prepare-pending-fee-bump", *bump_args, saved_bump))
    assert quote["original_txid"] == pending and quote["fee"] == "0.00200000"
    execute(command, "payment-status", competing_file, confirmed, error="does not match the reviewed transaction ID")
    queries = [
        ("transaction-status", confirmed),
        ("transaction-status", pending),
        ("transaction-status", "42" * 48),
        ("payment-status", confirmed_file, confirmed),
        ("payment-status", pending_file, pending),
        competing_query,
        ("pending-history", next_payee),
        ("watch-pending", next_payee),
        ("watch-balance", payee),
        ("watch-utxos", "16", payee),
        ("watch-utxos-economical", "1000", "1000", "16", payee),
    ]
    expected = {query: json.loads(execute(command, *query)) for query in queries}
    for query, state in zip(queries[:3], ("confirmed", "pending", "unknown"), strict=True):
        assert expected[query] == {"txid": query[1], "tip": tip["tip"], "tip_height": tip["height"], "status": state}
    for query, state, inputs in zip(queries[3:6], ("confirmed", "pending", "unknown"),
                                    (None, None, "missing"), strict=True):
        assert expected[query] == {
            "txid": query[2], "tip": tip["tip"], "tip_height": tip["height"], "status": state, "inputs": inputs
        }
    assert expected[("watch-balance", payee)]["confirmed"] == "1.25000000"
    assert expected[("watch-pending", next_payee)]["entries"] == [
        {"txid": pending, "received": "2.50000000", "spent": "0.00000000"}
    ]

    for step in ("enable-branch-state", "enable-block-metadata", "separate-block-bodies", "enable-undo-omissions"):
        execute(command, step)
    anchor = execute(command, "restart-anchor")
    archive = root / "pruned-wallet.archive"
    commitment = json.loads(execute([history_tool], "export", "regtest", directory, archive))["commitment"]
    pruned = json.loads(execute([history_tool], "prune-history", "regtest", archive, directory, commitment, anchor, 1))
    assert pruned["through_height"] == confirmation["height"] == 101 and pruned["omitted_bodies"] == 101
    startup = ("--restart-anchor", anchor, "--allow-omitted-bodies")
    indexed = ("--disk-selected-state", "--indexed-chain-metadata")
    for options in ((), indexed[:1], indexed):
        for query, observation in expected.items():
            assert json.loads(execute(command, *startup, *options, *query)) == observation, (query, options)
    execute([*command, *startup, *indexed], "history", payee, confirmation["height"], 1,
            error=f"block body is explicitly omitted: {confirmation['tip']}")
    missing_parent = f"block body is explicitly omitted: {confirmation['tip']}"
    withheld_bump = root / "omitted-parent-bump.cprq"
    execute([*command, *startup, *indexed], "prepare-pending-fee-bump", *bump_args, withheld_bump,
            error=missing_parent)
    with service(command, (*startup, *indexed)):
        for (name, *args), observation in expected.items():
            if name != "pending-history":
                assert json.loads(execute(command, "rpc-" + name, *args)) == observation, (name, args)
        execute(command, "rpc-prepare-pending-fee-bump", *bump_args, withheld_bump, error=missing_parent)
    assert not withheld_bump.exists()
    assert json.loads(execute(command, "inspect-payment", saved_bump))["txid"] == quote["txid"]
    request = bytes((1, 20)) + competing_file.read_bytes()
    status = bytes.fromhex(competing + tip["tip"]) + struct.pack("<QB", tip["height"], 0)
    rpc_query = ("rpc-payment-status", competing_file, competing)
    reject_fabricated_reply(command, directory, request, bytes((1, 20, 0)) + status + b"\0",
                            "Invalid local RPC payment input state", rpc_query)
    code, output, errors = exchange_fabricated_replies(command, directory, rpc_query, [
        (request, bytes((1, 20, 1))),
        (bytes((1, 13)) + bytes.fromhex(competing), bytes((1, 13, 0)) + status),
    ])
    assert code == 0 and json.loads(output) == {**expected[competing_query], "inputs": None}, errors
    assert execute(command, *startup, *indexed, "restart-anchor") == anchor


with tempfile.TemporaryDirectory(prefix="cupid-wallet-history-availability-") as workspace:
    for network in ("regtest", "private-test"):
        exercise(Path(workspace), network)
        print(f"{network}: historical queries, preserved checkpoints and verified recovery passed")
    observe_pruned_wallet(Path(workspace))
    print("pruned regtest: current wallet observations match retained history and running RPC")
