"""Offline archive and peer recovery commands preserve accepted history."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import json
from hashlib import sha3_384
from pathlib import Path
import select
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time

core, archive = (str(Path(path).resolve()) for path in sys.argv[1:3])
checks = 0


def check(condition, label):
    global checks
    if not condition:
        raise AssertionError(label)
    checks += 1


def run(binary, *args, success=True, reason=None):
    result = subprocess.run([binary, *map(str, args)], text=True,
                            capture_output=True, timeout=30)
    if (result.returncode == 0) != success:
        raise AssertionError(f"{args}: {result.returncode}: {result.stderr}")
    if not success:
        check(not result.stdout, "failure must not report success")
        if reason is not None:
            check(reason in result.stderr, f"expected {reason!r}, received {result.stderr!r}")
    return result.stdout.strip()


def offer_regtest_block(endpoint, genesis, block_id, block):
    wire_tag = b"CupidCoin/wire/v1"
    network = (0x43555052).to_bytes(4, "little")
    hello = (2).to_bytes(4, "little") + network + genesis

    def frame(kind, payload):
        kind_byte = bytes([kind])
        digest = sha3_384(len(wire_tag).to_bytes(4, "little") + wire_tag + network + kind_byte + payload)
        return b"CPRP2P01" + kind_byte + len(payload).to_bytes(4, "little") + digest.digest()[:16] + payload

    host, port = endpoint.split(":")
    with socket.create_connection((host, int(port)), timeout=5) as peer, peer.makefile("rb") as stream:
        for message, payload, expected in ((1, hello, frame(1, hello)),
                                           (11, block[:132], frame(8, block_id)),
                                           (3, block, frame(255, b""))):
            peer.sendall(frame(message, payload))
            check(stream.read(len(expected)) == expected, "branch offer receives the expected response")


@contextmanager
def serving(directory, ipv6=False, startup=(), connect=(), sync_error=None):
    host = "::1" if ipv6 else "127.0.0.1"
    with socket.socket(socket.AF_INET6 if ipv6 else socket.AF_INET) as reservation:
        reservation.bind((host, 0))
        port = reservation.getsockname()[1]
    endpoint = f"[::1]:{port}" if ipv6 else f"127.0.0.1:{port}"
    peers = [argument for peer in connect for argument in ("--connect", peer)]
    process = subprocess.Popen([core, "--network", "regtest", "--datadir", str(directory),
                                *startup, "run", "--listen", endpoint, *peers], stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True)
    try:
        readable, _, _ = select.select([process.stdout], [], [], 10)
        check(readable and process.stdout.readline().startswith("Running regtest peer service"),
              f"peer is listening at {endpoint}")
        if sync_error:
            readable, _, _ = select.select([process.stderr], [], [], 10)
            check(readable and sync_error in process.stderr.readline(),
                  "the outbound pass reports the local omission without stopping the service")
        yield endpoint
    finally:
        process.terminate()
        try:
            _, errors = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise
        check(process.returncode == 0, f"peer shuts down cleanly at {endpoint}: {errors}")


with tempfile.TemporaryDirectory(prefix="cupid-history-cli-") as name:
    root = Path(name)
    source, target, output = root / "source", root / "restored", root / "chain.archive"
    run(archive, "export", "regtest", source, output, success=False)
    check(not source.exists() and not output.exists(), "export cannot initialize missing source")
    genesis, genesis_archive = root / "genesis", root / "genesis.archive"
    run(core, "--datadir", genesis, "verify")
    genesis_report = json.loads(run(archive, "export", "regtest", genesis, genesis_archive))
    genesis_supply = json.loads(run(archive, "audit-supply", "regtest", genesis_archive,
                                   genesis_report["commitment"]))
    check(all(genesis_supply[key] == 0 for key in ("selected_height", "utxos", "scheduled_subsidy_atomic",
                                                  "unclaimed_reward_atomic", "utxo_value_atomic")),
          "genesis alone has no selected subsidy or UTXO value")
    owner = run(core, "--network", "regtest", "owner-address", "ab" * 48)
    run(core, "--datadir", source, "mine", 1, owner)
    prefix = root / "prefix.archive"
    prefix_report = json.loads(run(archive, "export", "regtest", source, prefix))
    info = json.loads(run(core, "--datadir", source, "mine", 2, owner))
    # Chain history does not depend on the separate, potentially damaged policy file.
    pending = source / "mempool.dat"
    pending.write_bytes(b"invalid pending policy")
    exported = json.loads(run(archive, "export", "regtest", source, output))
    check(exported["tip"] == info["tip"] and exported["block_records"] == 3 and
          exported["source_bound"], "export identifies complete source")
    check(pending.read_bytes() == b"invalid pending policy", "export does not load or rewrite pending file")
    commitment = exported["commitment"]
    original = output.read_bytes()
    unbound = json.loads(run(archive, "verify", "regtest", output))
    check(not unbound["source_bound"] and unbound["commitment"] == commitment,
          "self-contained verification reports no source binding")
    check(json.loads(run(archive, "verify", "regtest", output, commitment)) == exported,
          "expected commitment reproduces export identity")
    scratch = root / "scratch"
    scratch.mkdir(mode=0o700)
    check(json.loads(run(archive, "verify-disk", "regtest", output, scratch, commitment)) == exported,
          "disk replay verifies the complete source-bound archive")
    check(json.loads(run(archive, "verify-disk", "regtest", output, scratch)) == unbound,
          "disk replay without commitment reports no source binding")
    supply = json.loads(run(archive, "audit-supply", "regtest", output, commitment))
    check(supply == {"genesis": exported["genesis"], "tip": info["tip"], "commitment": commitment,
                     "selected_height": 3, "utxos": 3, "scheduled_subsidy_atomic": 15_000_000_000,
                     "unclaimed_reward_atomic": 0, "utxo_value_atomic": 15_000_000_000},
          "resident supply audit reports exact value of full coinbase claims")
    check(json.loads(run(archive, "audit-supply-disk", "regtest", output, scratch, commitment)) == supply,
          "disk and resident audits report the same selected supply")
    run(archive, "audit-supply", "regtest", output, success=False)
    run(archive, "audit-supply", "regtest", output, prefix_report["commitment"], success=False)
    run(archive, "audit-supply-disk", "regtest", output, scratch, prefix_report["commitment"], success=False)
    run(archive, "verify-disk", "regtest", output, scratch, "00" * 48, success=False)
    run(archive, "verify-disk", "private-test", output, scratch, success=False)
    run(archive, "verify-disk", "regtest", output, root / "missing-scratch", success=False)
    check(not list(scratch.iterdir()) and not (root / "missing-scratch").exists(),
          "disk replay cleans up after success and failure without creating a missing parent")
    location = json.loads(run(archive, "locate", "regtest", output, commitment, info["tip"]))
    check(json.loads(run(archive, "locate-disk", "regtest", output, scratch, commitment, info["tip"])) == location,
          "disk replay locates the same record")
    run(archive, "locate-disk", "regtest", output, scratch, commitment, "00" * 48, success=False)
    check(not list(scratch.iterdir()), "disk location success and failure leave no scratch files")
    offset = location["offset"]
    length = int.from_bytes(original[offset:offset + 4], "little")
    check(location["id"] == info["tip"] and location["commitment"] == commitment and
          location["body_hash"] == original[offset + 4:offset + 52].hex() and
          offset + 52 + length + 56 == len(original), "verified locator identifies the last canonical record")
    recovered = root / "recovered.block"
    for bad_offset in ("-1", "18446744073709551616", "224", "0", str(offset + 1)):
        run(archive, "recover-body", "regtest", output, bad_offset, location["id"],
            location["body_hash"], recovered, success=False)
    run(archive, "locate", "regtest", output, "00" * 48, location["id"], success=False)
    run(archive, "locate", "regtest", output, commitment, "00" * 48, success=False)
    run(archive, "recover-body", "regtest", output, offset, location["id"],
        "00" * 48, recovered, success=False)
    run(archive, "recover-body", "private-test", output, offset, location["id"],
        location["body_hash"], recovered, success=False)
    check(not recovered.exists(), "failed direct recovery publishes nothing")
    recovery = json.loads(run(archive, "recover-body", "regtest", output, offset,
                              location["id"], location["body_hash"], recovered))
    check(recovery == {"id": location["id"], "body_hash": location["body_hash"],
                       "body_bytes": length} and
          recovered.read_bytes() == original[offset + 52:offset + 52 + length],
          "direct recovery publishes exact canonical bytes")
    run(archive, "recover-body", "regtest", output, offset, location["id"],
        location["body_hash"], recovered, success=False)
    check(recovered.read_bytes() == original[offset + 52:offset + 52 + length],
          "recovery never replaces an existing body")
    run(archive, "verify", "private-test", output, success=False)
    run(archive, "verify", "regtest", output, "00" * 48, success=False)
    run(archive, "restore", "regtest", output, target, success=False)
    run(archive, "restore", "regtest", output, target, "00" * 48, success=False)
    check(not target.exists(), "wrong or absent commitment cannot publish target")
    check(json.loads(run(archive, "restore", "regtest", output, target, commitment)) == exported,
          "restore publishes exact verified chain")
    restored = json.loads(run(core, "--datadir", target, "verify"))
    check(restored["tip"] == info["tip"] and restored["stored_blocks"] == 3,
          "ordinary node can fully verify restored history")
    disk_target = root / "disk-restored"
    run(archive, "restore-disk", "regtest", output, disk_target, success=False)
    run(archive, "restore-disk", "regtest", output, disk_target, "00" * 48, success=False)
    check(not disk_target.exists(), "disk restore requires the correct complete commitment")
    check(json.loads(run(archive, "restore-disk", "regtest", output, disk_target, commitment)) == exported,
          "disk restore publishes the same complete history")
    check(json.loads(run(core, "--datadir", disk_target, "verify")) == restored,
          "ordinary verification agrees with the disk-restored history")
    with sqlite3.connect(disk_target / "chainstate.sqlite") as db:
        check(db.execute("PRAGMA user_version").fetchone()[0] == 3,
              "disk restore initializes the authenticated branch schema")
    run(archive, "restore-disk", "regtest", output, disk_target, commitment, success=False)
    disk_output = root / "disk-export.archive"
    run(archive, "export-disk", "regtest", source, disk_output, scratch, success=False)
    run(archive, "export-disk", "private-test", disk_target, disk_output, scratch, success=False)
    run(archive, "export-disk", "regtest", disk_target, disk_output, root / "missing-scratch", success=False)
    check(not disk_output.exists() and not list(scratch.iterdir()), "failed indexed exports publish nothing")
    (disk_target / "mempool.dat").write_bytes(b"invalid pending policy")
    check(json.loads(run(archive, "export-disk", "regtest", disk_target, disk_output, scratch)) == exported and
          disk_output.read_bytes() == original and not list(scratch.iterdir()),
          "indexed export independently replays and publishes identical bytes")
    check((disk_target / "mempool.dat").read_bytes() == b"invalid pending policy",
          "indexed export neither opens nor modifies pending policy")
    run(archive, "export-disk", "regtest", disk_target, disk_output, scratch, success=False)
    check(disk_output.read_bytes() == original, "indexed export never replaces an existing archive")
    repair_args = ("repair-body", "regtest", target, location["id"], location["body_hash"], recovered)
    run(archive, *repair_args, success=False)
    run(core, "--datadir", target, "enable-branch-state")
    run(core, "--datadir", target, "enable-block-metadata")
    run(archive, "restore-omissions", "regtest", output, target, commitment,
        success=False, reason="requires schema v5")
    target_pending = target / "mempool.dat"
    target_pending.write_bytes(b"invalid pending policy")
    with sqlite3.connect(target / "chainstate.sqlite") as db:
        db.execute("UPDATE blocks SET body=zeroblob(136) WHERE arrival=3")
    run(archive, "repair-body", "private-test", *repair_args[2:], success=False)
    run(archive, *repair_args[:4], "00" * 48, recovered, success=False)
    check(json.loads(run(archive, *repair_args)) == recovery, "repair publishes the verified body")
    check(json.loads(run(archive, *repair_args)) == recovery, "repair can be retried")
    check(target_pending.read_bytes() == b"invalid pending policy", "repair leaves pending policy untouched")
    target_pending.unlink()
    check(json.loads(run(core, "--datadir", target, "verify")) == restored,
          "ordinary node fully verifies the repaired chain")
    run(core, "--datadir", target, "separate-block-bodies")
    with sqlite3.connect(target / "chainstate.sqlite") as db:
        check(db.execute("PRAGMA user_version").fetchone() == (5,), "separation command activates schema v5")
        db.execute("UPDATE block_bodies SET body=zeroblob(136) WHERE arrival=3")
    check(json.loads(run(archive, *repair_args)) == recovery, "repair accepts the detached layout")
    check(json.loads(run(core, "--datadir", target, "verify")) == restored,
          "ordinary node verifies the repaired detached chain")
    restore_omissions = ("restore-omissions", "regtest", output, target, commitment)
    db_path = target / "chainstate.sqlite"
    def body_rows():
        with closing(sqlite3.connect(db_path)) as db:
            return db.execute("SELECT arrival,body,omitted FROM block_bodies ORDER BY arrival").fetchall()
    with closing(sqlite3.connect(db_path)) as db:
        identities = db.execute("SELECT id,body_hash FROM blocks ORDER BY arrival").fetchall()
    ids = [block_id.hex() for block_id, _ in identities]
    original_rows = body_rows()
    restart = run(core, "--datadir", target, "restart-anchor")
    damaged_archive = root / "damaged-footer.archive"
    damaged_archive.write_bytes(original[:-1] + bytes([original[-1] ^ 1]))
    omit_args = ("omit-bodies", "regtest", output, target, commitment, restart)
    run(archive, *omit_args, ids[0], ids[0], success=False, reason="duplicate body omission")
    run(archive, "omit-bodies", "regtest", prefix, target, prefix_report["commitment"], restart, ids[0], ids[2],
        success=False, reason="archive lacks a requested block")
    run(archive, *omit_args[:4], "00" * 48, restart, ids[0], ids[2], success=False,
        reason="expected export commitment")
    run(archive, *omit_args[:2], damaged_archive, *omit_args[3:], ids[0], ids[2], success=False,
        reason="final commitment failed")
    check(body_rows() == original_rows, "failed omission leaves every body in place")
    with closing(sqlite3.connect(db_path)) as db, db:
        damaged_body = original_rows[2][1][:-1] + bytes([original_rows[2][1][-1] ^ 1])
        db.execute("UPDATE block_bodies SET body=? WHERE arrival=3", (damaged_body,))
    damaged_rows = body_rows()
    run(archive, *omit_args, ids[0], ids[2], success=False, reason="retained body differs")
    check(body_rows() == damaged_rows, "body omission cannot mask damage or publish a partial batch")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE block_bodies SET body=? WHERE arrival=3", (original_rows[2][1],))

    def omit_bodies(*arrivals, directory=target):
        report = json.loads(run(archive, *omit_args[:3], directory, *omit_args[4:],
                                *(ids[arrival - 1] for arrival in arrivals)))
        check(report == {"omitted_bodies": len(arrivals), "archive_commitment": commitment},
              "bound archive replaces the requested bodies")

    target_pending.write_bytes(b"unread pending policy")
    omit_bodies(1, 3)
    omitted_rows = body_rows()
    check(target_pending.read_bytes() == b"unread pending policy" and output.read_bytes() == original,
          "body omission preserves the archive and pending policy")
    check(json.loads(run(archive, *omit_args, ids[0], ids[2])) ==
          {"omitted_bodies": 0, "archive_commitment": commitment}, "omission retries without rewrites")
    tag = b"CupidCoin/chainstate-body-omission/v1"
    for arrival in (1, 3):
        block_id, body_hash = identities[arrival - 1]
        marker = sha3_384(len(tag).to_bytes(4, "little") + tag + arrival.to_bytes(8, "little") +
                          block_id + body_hash).digest()
        check(omitted_rows[arrival - 1] == (arrival, None, marker), "omission matches independent marker encoding")
    check(omitted_rows[1] == original_rows[1], "unrequested body is retained")
    run(archive, "restore-omissions", "regtest", prefix, target, prefix_report["commitment"],
        success=False, reason="block body is explicitly omitted")
    check(body_rows() == omitted_rows, "a valid but incomplete archive leaves both omissions in place")
    run(archive, *restore_omissions[:-1], "00" * 48, success=False, reason="expected export commitment")
    check(body_rows() == omitted_rows, "a wrong export commitment rolls back all replacements")
    run(archive, "restore-omissions", "regtest", damaged_archive, target, commitment,
        success=False, reason="final commitment failed")
    check(body_rows() == omitted_rows, "a damaged archive footer rolls back all replacements")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE block_bodies SET body=zeroblob(136) WHERE arrival=2")
    damaged_rows = body_rows()
    run(archive, *restore_omissions, success=False, reason="chainstate block checksum failed")
    check(body_rows() == damaged_rows, "recovery neither overwrites a retained body nor commits partial repair")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE block_bodies SET body=? WHERE arrival=2", (original_rows[1][1],))
    check(json.loads(run(archive, *restore_omissions)) ==
          {"restored_bodies": 2, "archive_commitment": commitment} and body_rows() == original_rows,
          "all omissions restore the exact bytes in one operation")
    check(json.loads(run(archive, *restore_omissions)) ==
          {"restored_bodies": 0, "archive_commitment": commitment}, "repeat recovery verifies the repaired node")
    omit_bodies(1)
    check(json.loads(run(archive, "restore-omissions", "regtest", prefix, target, prefix_report["commitment"])) ==
          {"restored_bodies": 1, "archive_commitment": prefix_report["commitment"]} and body_rows() == original_rows,
          "a covering prefix repairs the older body and preserves the local suffix")

    prefix_peer, full_peer = root / "prefix-peer", root / "full-peer"
    run(archive, "restore", "regtest", prefix, prefix_peer, prefix_report["commitment"])
    run(archive, "restore", "regtest", output, full_peer, commitment)
    peer_repair = ("restore-peer", "regtest", target)
    omit_bodies(1, 3)
    with serving(prefix_peer) as behind, serving(full_peer, ipv6=True) as complete:
        run(archive, *peer_repair, behind, success=False, reason="reports the body unavailable")
        check(body_rows() == omitted_rows, "an incomplete peer leaves every omission in place")
        run(archive, *peer_repair, "--limits", 2, 100000, 10000, behind, complete,
            success=False, reason="block request allowance")
        check(body_rows() == omitted_rows, "failed and successful by-ID requests share the request limit")
        run(archive, *peer_repair, "--limits", 8, 100000, 0, behind, complete,
            success=False, reason="network time allowance")
        peer_report = json.loads(run(archive, *peer_repair, behind, complete))
        check(peer_report["restored_bodies"] == 2 and peer_report["charged_bytes"] > 0 and
              body_rows() == original_rows, "IPv4 and IPv6 peers supply both exact bodies")
        omit_bodies(1, 3)
        run(archive, *peer_repair, "--limits", 8, peer_report["charged_bytes"] - 1, 10000, behind, complete,
            success=False, reason="wire byte allowance")
        check(body_rows() == omitted_rows, "the cumulative wire limit prevents publication of staged bodies")

        with socket.socket() as probe, ThreadPoolExecutor(max_workers=1) as executor:
            probe.bind(("127.0.0.1", 0))
            probe.listen()
            probe.settimeout(5)

            def check_write_slot():
                client, _ = probe.accept()
                with client:
                    client.settimeout(5)
                    if not client.recv(1):
                        raise AssertionError("expected a peer greeting before checking the write slot")
                    with closing(sqlite3.connect(db_path, timeout=0)) as db:
                        db.execute("BEGIN IMMEDIATE")
                        db.rollback()
                    return json.loads(run(archive, *restore_omissions))["restored_bodies"]

            probe_result = executor.submit(check_write_slot)
            endpoint = f"127.0.0.1:{probe.getsockname()[1]}"
            peer_report = json.loads(run(archive, *peer_repair, endpoint, complete))
            check(probe_result.result(timeout=6) == 2 and peer_report["restored_bodies"] == 0 and
                  peer_report["charged_bytes"] > 0 and body_rows() == original_rows,
                  "peer fallback rechecks the bodies after a concurrent archive repair commits")
    check(json.loads(run(archive, *peer_repair, complete)) == {"restored_bodies": 0, "charged_bytes": 0},
          "retry validates restored history without contacting the stopped peer")
    check(target_pending.read_bytes() == b"unread pending policy", "bulk restore leaves pending policy untouched")
    target_pending.unlink()
    check(json.loads(run(core, "--datadir", target, "verify")) == restored and
          run(core, "--datadir", target, "restart-anchor") == restart,
          "recovery preserves complete verified chain and restart commitment")

    runtime = ("--restart-anchor", restart, "--allow-omitted-bodies")
    omit_bodies(1, 2)
    run(core, "--datadir", target, "--allow-omitted-bodies", "info", success=False, reason="requires --restart-anchor")
    check(json.loads(run(core, "--datadir", target, *runtime, "info")) == restored,
          "explicit anchored runtime opens checked omissions")
    run(core, "--datadir", target, *runtime, "verify", success=False, reason="block body is explicitly omitted")
    run(core, "--datadir", full_peer, "enable-branch-state")
    run(core, "--datadir", full_peer, "enable-block-metadata")
    run(core, "--datadir", full_peer, "separate-block-bodies")
    peer_db = full_peer / "chainstate.sqlite"
    omit_bodies(1, directory=full_peer)
    with closing(sqlite3.connect(db_path)) as db:
        blocked = db.execute("SELECT hex(id) FROM blocks WHERE arrival=2").fetchone()[0].lower()
    fork_owner = run(core, "--network", "regtest", "owner-address", "cd" * 48)
    run(core, "--datadir", prefix_peer, "mine", 3, fork_owner)
    with serving(prefix_peer) as winner, serving(target, startup=runtime, connect=(winner,),
                                                sync_error=f"block body is explicitly omitted: {blocked}") as partial:
        run(core, "--datadir", root / "full-sync", "sync", partial, success=False)
        run(archive, "restore-peer", "regtest", full_peer, partial, success=False, reason="reports the body unavailable")
        with closing(sqlite3.connect(peer_db)) as db, db:
            db.execute("UPDATE block_bodies SET body=?,omitted=NULL WHERE arrival=1", (original_rows[0][1],))
        omit_bodies(3, directory=full_peer)
        check(json.loads(run(archive, "restore-peer", "regtest", full_peer, partial))["restored_bodies"] == 1,
              "a node with an omission stays up and serves retained history by ID")
    extended = json.loads(run(core, "--datadir", target, *runtime, "mine", 1, owner))
    check(extended["height"] == 4 and json.loads(run(core, "--datadir", target, *runtime, "info")) == extended,
          "a direct extension is retained and the old anchor authenticates its prefix on reopen")
    check(json.loads(run(archive, *restore_omissions))["restored_bodies"] == 2 and
          json.loads(run(core, "--datadir", target, "verify")) == extended,
          "offline repair and ordinary verification preserve the extension")

    higher_fork = json.loads(run(core, "--datadir", prefix_peer, "mine", 1, fork_owner))
    omit_bodies(2)
    with serving(prefix_peer) as winner, serving(full_peer, ipv6=True) as fallback:
        with serving(target, startup=runtime, connect=(winner, fallback),
                     sync_error=f"block body is explicitly omitted: {blocked}"):
            deadline = time.monotonic() + 10
            while True:
                with closing(sqlite3.connect(db_path)) as db:
                    tip = db.execute("SELECT hex(value) FROM metadata WHERE key='tip'").fetchone()[0].lower()
                if tip == higher_fork["tip"]:
                    break
                if time.monotonic() >= deadline:
                    raise AssertionError("running node did not restore the body and publish the winning fork")
                time.sleep(0.02)
            check(body_rows()[1] == original_rows[1], "the IPv6 peer supplied the exact accepted bytes")
    after_recovery = json.loads(run(core, "--datadir", target, "verify"))
    check(after_recovery["tip"] == higher_fork["tip"] and after_recovery["height"] == 5,
          "ordinary restart and full replay agree after automatic recovery")

    def derived_rows():
        with closing(sqlite3.connect(db_path)) as db:
            return (
                db.execute("SELECT value FROM metadata WHERE key='tip'").fetchone(),
                db.execute("SELECT work,undo,state_hash FROM blocks ORDER BY arrival").fetchall(),
                db.execute("SELECT * FROM coins ORDER BY outpoint").fetchall(),
                db.execute("SELECT * FROM branch_roots ORDER BY block_id").fetchall(),
            )

    retained_bodies = body_rows()
    retained_state = derived_rows()
    fork_anchor = run(core, "--datadir", target, "restart-anchor")
    fork_archive = root / "after-fork.archive"
    fork_commitment = json.loads(run(archive, "export", "regtest", target, fork_archive))["commitment"]
    with closing(sqlite3.connect(db_path)) as db:
        suffix_id = db.execute("SELECT hex(id) FROM blocks WHERE arrival=4").fetchone()[0].lower()
    run(archive, "omit-bodies", "regtest", fork_archive, target, fork_commitment, restart, ids[0], suffix_id,
        success=False, reason="outside the restart anchor")
    check(derived_rows() == retained_state and body_rows() == retained_bodies,
          "a body outside the anchor rolls back earlier omissions")
    omit_bodies(1, 3)
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE blocks SET state_hash=zeroblob(48) WHERE arrival=3")
        db.execute("DELETE FROM coins WHERE outpoint=(SELECT outpoint FROM coins LIMIT 1)")
    damaged_state, omitted_rows = derived_rows(), body_rows()
    run(archive, *restore_omissions, success=False, reason="undo checksum")
    run(archive, *restore_omissions[:-1], "00" * 48, "--reindex", success=False,
        reason="expected export commitment")
    run(archive, "restore-omissions", "regtest", prefix, target, prefix_report["commitment"], "--reindex",
        success=False, reason="block body is explicitly omitted")
    check(derived_rows() == damaged_state and body_rows() == omitted_rows,
          "failed archive recovery leaves both omissions and derived state in place")
    check(json.loads(run(archive, *restore_omissions, "--reindex")) ==
          {"restored_bodies": 2, "archive_commitment": commitment, "reindexed": True} and
          derived_rows() == retained_state and body_rows() == retained_bodies,
          "archive recovery rebuilds derived state from both branches, including the local suffix")

    with closing(sqlite3.connect(db_path)) as db:
        undo_rows = db.execute("SELECT arrival,id,state_hash,undo FROM blocks ORDER BY arrival").fetchall()
    (first, second, after_prefix) = (undo_rows[i][1].hex() for i in (0, 1, 3))
    omit = ("--datadir", target, "--restart-anchor", fork_anchor, "omit-undo")
    run(core, *omit, first, success=False, reason="requires schema v6")
    run(core, "--datadir", target, "enable-undo-omissions")
    with closing(sqlite3.connect(db_path)) as db:
        check(db.execute("PRAGMA user_version").fetchone() == (6,), "undo omission migration enables schema v6")
    run(core, "--datadir", target, "omit-undo", first, success=False, reason="requires --restart-anchor")
    wrong_anchor = fork_anchor.split(":")[0] + ":" + "00" * 48
    run(core, "--datadir", target, "--restart-anchor", wrong_anchor, "omit-undo", first,
        success=False, reason="does not match the stored history prefix")
    run(core, "--datadir", target, "--restart-anchor", restart, "omit-undo", first, after_prefix,
        success=False, reason="outside the restart anchor")
    run(core, *omit, first, "ff" * 48, success=False, reason="accepted non-genesis block")
    check(derived_rows() == retained_state and body_rows() == retained_bodies,
          "failure on a later ID rolls back an earlier write")

    with closing(sqlite3.connect(db_path)) as db, db:
        undo = undo_rows[1][3]
        coin = 12 + int.from_bytes(undo[4:8], "little") * 119
        damaged = undo[:coin] + bytes([undo[coin] ^ 1]) + undo[coin + 1:]
        db.execute("UPDATE blocks SET undo=? WHERE arrival=2", (damaged,))
    damaged_state = derived_rows()
    run(core, *omit, first, second, success=False, reason="stored undo differs from replayed bytes")
    check(derived_rows() == damaged_state, "omission cannot hide corrupted undo or commit a partial batch")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE blocks SET undo=? WHERE arrival=2", (undo,))

    target_pending.write_bytes(b"unread pending policy")
    check(json.loads(run(core, *omit, first, second)) == {"omitted_undo": 2} and
          target_pending.read_bytes() == b"unread pending policy",
          "omission publishes both markers without opening pending policy")
    target_pending.unlink()
    check(json.loads(run(core, *omit, first, second)) == {"omitted_undo": 0},
          "retry after an acknowledged or uncertain omission has no changes")
    report = derived_rows()
    check(report[0] == retained_state[0] and report[2:] == retained_state[2:] and body_rows() == retained_bodies,
          "undo omission preserves tip, selected coins, roots and bodies")
    for arrival, block_id, state_hash, undo in undo_rows[:2]:
        spent = int.from_bytes(undo[4:8], "little")
        created_at = 8 + spent * 119
        created = int.from_bytes(undo[created_at:created_at + 4], "little")
        history_at = created_at + 4 + created * 119
        history = int.from_bytes(undo[history_at:history_at + 4], "little")
        items = (spent + created + history).to_bytes(8, "little")
        tag = b"CupidCoin/chainstate-undo-omission/v1"
        digest = sha3_384(len(tag).to_bytes(4, "little") + tag + arrival.to_bytes(8, "little") +
                          block_id + state_hash + items).digest()
        check(report[1][arrival - 1] == (retained_state[1][arrival - 1][0], b"UND1" + items + digest, state_hash),
              "marker bytes match independent encoding and preserve work and checksum")
    run(core, "--datadir", target, "verify", success=False, reason="undo is explicitly omitted")
    check(run(core, "--datadir", target, "--restart-anchor", fork_anchor, "restart-anchor") == fork_anchor,
          "checked undo markers preserve the original restart commitment")
    check(json.loads(run(core, "--datadir", target, "--restart-anchor", fork_anchor, "verify")) == after_recovery,
          "anchored verification can reproduce omitted undo from a retained block body")
    omit_bodies(2)
    run(core, *omit, after_prefix, success=False, reason="block body is explicitly omitted")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE metadata SET value=X'01' WHERE key='tip'")
        db.execute("PRAGMA ignore_check_constraints=ON")
        db.execute("UPDATE blocks SET work=X'00' WHERE arrival=3")
    damaged_state, omitted_rows = derived_rows(), body_rows()
    with serving(full_peer, ipv6=True) as complete:
        run(archive, *peer_repair, complete, success=False)
        run(archive, *peer_repair, "--reindex", "--limits", 0, 100000, 10000, complete,
            success=False, reason="omitted bodies exceed the recovery block allowance")
        check(derived_rows() == damaged_state and body_rows() == omitted_rows,
              "failed peer recovery leaves the malformed tip, work and checked omission intact")
        report = json.loads(run(archive, *peer_repair, "--reindex", "--limits", 8, 100000, 10000, complete))
        check(report["restored_bodies"] == 1 and report["charged_bytes"] > 0 and report["reindexed"] is True,
              "IPv6 peer recovery repairs the omitted body and rebuilds the damaged derived state")
    check(json.loads(run(archive, *peer_repair, "--reindex", complete)) ==
          {"restored_bodies": 0, "charged_bytes": 0, "reindexed": True},
          "peer reindex retries locally after the peer has stopped")
    check(derived_rows() == retained_state and body_rows() == retained_bodies and
          json.loads(run(core, "--datadir", target, "verify")) == after_recovery and
          run(core, "--datadir", target, "restart-anchor") == fork_anchor,
          "peer recovery reproduces both retained branches, the verified tip and the restart anchor")

    prune = ("prune-history", "regtest", fork_archive, target, fork_commitment, fork_anchor)
    run(archive, *prune, 0, success=False, reason="retain at least one recent block")
    run(archive, *prune[:-1], restart, 2, success=False, reason="complete accepted history")
    zero = {"through_height": 0, "omitted_bodies": 0, "omitted_undo": 0, "archive_commitment": fork_commitment}
    check(json.loads(run(archive, *prune, 20)) == zero, "a retention window covering the chain omits nothing")
    bad_fork = root / "bad-fork.archive"
    fork_bytes = fork_archive.read_bytes()
    bad_fork.write_bytes(fork_bytes[:-1] + bytes([fork_bytes[-1] ^ 1]))
    run(archive, *prune[:2], bad_fork, *prune[3:], 2, success=False, reason="final commitment failed")
    run(archive, *prune[:2], output, *prune[3:4], commitment, fork_anchor, 2,
        success=False, reason="archive lacks a requested block")
    check(body_rows() == retained_bodies and derived_rows() == retained_state,
          "a damaged or incomplete archive rolls back body and undo changes together")

    run(core, *omit, first)
    omit_bodies(2)
    applied = json.loads(run(archive, *prune, 2))
    check(applied == {"through_height": 3, "omitted_bodies": 4, "omitted_undo": 4,
                      "archive_commitment": fork_commitment}, "prune fills in earlier partial omissions on both branches")
    markers = derived_rows()[1]
    missing = [arrival for arrival, body, _ in body_rows() if body is None]
    # The fixed canonical header stores the height at bytes 116 through 123.
    expected_missing = [arrival for arrival, body, _ in retained_bodies
                        if int.from_bytes(body[116:124], "little") <= 3]
    check(len(missing) == 5 and missing == expected_missing and
          [arrival for arrival, (_, undo, _) in enumerate(markers, 1) if undo.startswith(b"UND1")] == missing,
          "the selected and inactive branches both keep bodies and undo above the cutoff")
    check(json.loads(run(archive, *prune, 2)) == {**zero, "through_height": 3},
          "repeating the same policy agrees with existing markers")
    keeper = ("--datadir", target, "--restart-anchor", fork_anchor, "--allow-omitted-bodies")
    check(json.loads(run(core, *keeper, "info")) == after_recovery and
          run(core, *keeper, "restart-anchor") == fork_anchor,
          "anchored startup verifies the pruned chain at the same selected tip")
    pruned_bodies, pruned_state = body_rows(), derived_rows()
    with closing(sqlite3.connect(db_path)) as db, db:
        original_nodes = db.execute("SELECT hash,node FROM branch_nodes ORDER BY hash").fetchall()
        db.execute("INSERT INTO branch_nodes VALUES(?,?)", (b"\x91" * 48, bytes(54)))
    run(core, "--datadir", target, "collect-branch-garbage", success=False, reason="explicitly omitted")
    run(core, *keeper, "verify", success=False, reason="explicitly omitted")
    report = json.loads(run(core, "--disk-selected-state", "--indexed-chain-metadata",
                            *keeper, "collect-branch-garbage"))
    check(report == {"roots_verified": len(retained_bodies), "roots_anchored": len(retained_bodies),
                     "nodes_retained": len(original_nodes), "nodes_removed": 1},
          "indexed disk-selected collection checks every root of a node pruned on both branches")
    with closing(sqlite3.connect(db_path)) as db:
        check(db.execute("SELECT hash,node FROM branch_nodes ORDER BY hash").fetchall() == original_nodes,
              "collection preserves every previously retained tree node byte for byte")
    check(body_rows() == pruned_bodies and derived_rows() == pruned_state and
          run(core, *keeper, "restart-anchor") == fork_anchor,
          "collection preserves omission markers, derived state and the independent commitment")

    # Keep every node reachable outside the repair lineage. Remove the nodes
    # unique to the old branch to model missing historical state on disk.
    with closing(sqlite3.connect(db_path)) as db, db:
        by_id = dict(db.execute("SELECT id,header FROM block_metadata"))
        roots = dict(db.execute("SELECT block_id,root FROM branch_roots"))
        nodes = dict(original_nodes)
        base_id = bytes.fromhex(first)
        target_id = bytes.fromhex(extended["tip"])
        lineage = set()
        current = target_id
        while current != base_id:
            assert current not in lineage
            lineage.add(current)
            current = by_id[current][8:56]

        def reachable(root_hashes):
            seen = set()
            stack = list(root_hashes)
            while stack:
                node = stack.pop()
                if node in seen or not any(node):
                    continue
                seen.add(node)
                encoded = nodes[node]
                if encoded[0] == 1:
                    stack.extend((encoded[56:104], encoded[104:152]))
            return seen

        missing_nodes = reachable(roots[key] for key in lineage) - reachable(
            value for key, value in roots.items() if key not in lineage)
        check(len(missing_nodes) >= len(lineage) >= 2, "fixture drops nodes shared only by the inactive lineage")
        db.executemany("DELETE FROM branch_nodes WHERE hash=?", ((key,) for key in missing_nodes))
    absent_nodes = [(key, value) for key, value in original_nodes if key not in missing_nodes]

    def branch_nodes():
        with closing(sqlite3.connect(db_path)) as db:
            return db.execute("SELECT hash,node FROM branch_nodes ORDER BY hash").fetchall()

    run(core, *keeper, "collect-branch-garbage", success=False, reason="authenticated branch node is missing")
    branch = ("restore-branch", "regtest", fork_archive, target, fork_commitment, fork_anchor, first,
              target_id.hex())
    run(archive, *branch[:-2], after_recovery["tip"], branch[-1], success=False, reason="not on the target")
    run(archive, *branch[:5], wrong_anchor, *branch[6:], success=False, reason="does not match the stored history")
    run(archive, *branch[:2], output, target, commitment, *branch[5:],
        success=False, reason="does not cover the requested branch")
    run(archive, *branch[:2], bad_fork, *branch[3:], success=False, reason="final commitment failed")
    check(branch_nodes() == absent_nodes, "rejected archives and ancestry leave the branch nodes untouched")

    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("DELETE FROM branch_nodes WHERE hash=?", (roots[base_id],))
    run(archive, *branch, success=False, reason="authenticated branch node is missing")
    check(branch_nodes() == [(key, value) for key, value in absent_nodes if key != roots[base_id]],
          "a missing ancestor node prevents replay from publishing replacements")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("INSERT INTO branch_nodes VALUES(?,?)", (roots[base_id], nodes[roots[base_id]]))

    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("CREATE TRIGGER fail_branch_insert AFTER INSERT ON branch_nodes WHEN NEW.hash=X'" +
                   roots[target_id].hex() + "' BEGIN SELECT RAISE(ABORT,'branch insert interrupted'); END")
    run(archive, *branch, success=False, reason="branch insert interrupted")
    check(branch_nodes() == absent_nodes and derived_rows() == pruned_state,
          "a failed late replay insert rolls back earlier recovered nodes and undo together")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("DROP TRIGGER fail_branch_insert")
    restored_undo_ids = {block_id for arrival, block_id, _, _ in undo_rows
                         if block_id in lineage and len(pruned_state[1][arrival - 1][1]) == 60}
    restored_undo_bytes = sum(len(undo) for _, block_id, _, undo in undo_rows if block_id in restored_undo_ids)
    repaired_undo_rows = list(pruned_state[1])
    for arrival, block_id, _, _ in undo_rows:
        if block_id in restored_undo_ids:
            repaired_undo_rows[arrival - 1] = retained_state[1][arrival - 1]
    repaired_state = (pruned_state[0], repaired_undo_rows, *pruned_state[2:])
    repaired = json.loads(run(archive, *branch))
    check(repaired == {"replayed_blocks": len(lineage),
                       "body_bytes": sum(len(body) for arrival, body, _ in retained_bodies
                                         if undo_rows[arrival - 1][1] in lineage),
                       "restored_nodes": len(missing_nodes), "restored_undos": len(restored_undo_ids),
                       "restored_undo_bytes": restored_undo_bytes, "archive_commitment": fork_commitment},
          "archive replay reports exact recovered nodes and canonical undo bytes")
    repeated = {key: value for key, value in repaired.items()
                if key not in ("restored_undos", "restored_undo_bytes")}
    repeated["restored_nodes"] = 0
    check(json.loads(run(archive, *branch)) == repeated and
          branch_nodes() == original_nodes and body_rows() == pruned_bodies and derived_rows() == repaired_state and
          run(core, *keeper, "restart-anchor") == fork_anchor,
          "an exact repeat omits zero undo telemetry and preserves repaired bytes, selected state and anchor")
    repruned = {**zero, "through_height": 3, "omitted_undo": len(restored_undo_ids)}
    check(json.loads(run(archive, *prune, 2)) == repruned and derived_rows() == pruned_state,
          "history pruning can omit newly materialized undo again while its parents remain readable")
    undo_only = json.loads(run(archive, *branch))
    check(undo_only == {**repaired, "restored_nodes": 0} and
          branch_nodes() == original_nodes and derived_rows() == repaired_state,
          "offline replay commits bounded undo recovery even when every tree node already exists")
    check(json.loads(run(archive, *branch)) == repeated,
          "undo-only recovery is idempotent and emits no nonzero retention fields on retry")
    check(json.loads(run(archive, *prune, 2)) == repruned and derived_rows() == pruned_state,
          "a second prune restores the exact original omission records")
    check(json.loads(run(core, *keeper, "collect-branch-garbage"))["nodes_removed"] == 0,
          "collection can traverse every root again after branch recovery")

    # Remove the same cold nodes again, then use only peers as the byte source.
    with closing(sqlite3.connect(db_path)) as db, db:
        db.executemany("DELETE FROM branch_nodes WHERE hash=?", ((key,) for key in missing_nodes))
    full_branch_peer = root / "complete-branch-peer"
    run(archive, "restore", "regtest", fork_archive, full_branch_peer, fork_commitment)
    peer_branch = ("restore-branch-peer", "regtest", target, fork_anchor, first, target_id.hex())
    run(archive, *peer_branch[:3], wrong_anchor, *peer_branch[4:], "127.0.0.1:9",
        success=False, reason="does not match the stored history")
    with serving(prefix_peer) as incomplete, serving(full_branch_peer, ipv6=True) as complete:
        run(archive, *peer_branch, incomplete, success=False, reason="reports the body unavailable")
        run(archive, *peer_branch, "--limits", len(lineage), 134217728, 30000, incomplete, complete,
            success=False, reason="block request allowance")
        run(archive, *peer_branch, "--limits", 256, 128, 30000, complete,
            success=False, reason="wire byte allowance")
        check(branch_nodes() == absent_nodes, "failed peer retrieval never publishes staged nodes")

        with socket.socket() as probe, ThreadPoolExecutor(max_workers=1) as executor:
            probe.bind(("127.0.0.1", 0))
            probe.listen()
            probe.settimeout(5)

            def check_branch_write_slot():
                client, _ = probe.accept()
                with client:
                    client.settimeout(5)
                    if not client.recv(1):
                        raise AssertionError("expected a branch recovery greeting")
                    with closing(sqlite3.connect(db_path, timeout=0)) as db:
                        db.execute("BEGIN IMMEDIATE")
                        db.rollback()

            checked_writer = executor.submit(check_branch_write_slot)
            probe_endpoint = f"127.0.0.1:{probe.getsockname()[1]}"
            peer_result = json.loads(run(archive, *peer_branch, probe_endpoint, incomplete, complete))
            checked_writer.result(timeout=6)
        check(peer_result["charged_bytes"] > peer_result["body_bytes"] and
              {key: peer_result[key] for key in ("replayed_blocks", "body_bytes", "restored_nodes",
                                                "restored_undos", "restored_undo_bytes")} ==
              {key: repaired[key] for key in ("replayed_blocks", "body_bytes", "restored_nodes",
                                             "restored_undos", "restored_undo_bytes")},
              "bounded IPv6 fallback reproduces archive node and undo recovery")
        retry = json.loads(run(archive, *peer_branch, complete))
        check(retry["restored_nodes"] == 0 and "restored_undos" not in retry and "restored_undo_bytes" not in retry and
              branch_nodes() == original_nodes and body_rows() == pruned_bodies and derived_rows() == repaired_state,
              "peer repair is idempotent and retains the exact authenticated undo bytes")
    check(json.loads(run(archive, *prune, 2)) == repruned and derived_rows() == pruned_state,
          "recovered undo is pruned before its parent trees are omitted again")
    prune_branches = ("prune-branch-state", "regtest", fork_archive, target, fork_commitment, fork_anchor)
    marked = {key for key, header in by_id.items()
              if (height := int.from_bytes(header[116:124], "little")) <= 3 and height % 2}
    kept_nodes = reachable(root for key, root in roots.items() if key not in marked)
    expected_nodes = [(key, value) for key, value in original_nodes if key in kept_nodes]
    check(len(marked) >= 2 and len(expected_nodes) < len(original_nodes),
          "fixture has obsolete trees on competing branches")

    def branch_schema():
        with closing(sqlite3.connect(db_path)) as db:
            return db.execute("PRAGMA user_version").fetchone()[0]

    run(archive, *prune_branches, 0, 2, success=False, reason="retain at least one recent height")
    for interval in (1, 257):
        run(archive, *prune_branches, 2, interval, success=False, reason="interval must be from 2 through 256")
    run(archive, *prune_branches[:2], output, target, commitment, fork_anchor, 2, 2,
        success=False, reason="archive lacks a branch pruning target")
    run(archive, *prune_branches[:2], bad_fork, *prune_branches[3:], 2, 2,
        success=False, reason="final commitment failed")
    check(branch_schema() == 6 and branch_nodes() == original_nodes,
          "archive preflight failure keeps the original format and nodes")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("CREATE TRIGGER fail_branch_sweep AFTER DELETE ON branch_nodes "
                   "BEGIN SELECT RAISE(ABORT,'injected omission sweep fault'); END")
    run(archive, *prune_branches, 2, 2, success=False, reason="injected omission sweep fault")
    check(branch_schema() == 6 and branch_nodes() == original_nodes and derived_rows() == pruned_state,
          "a sweep failure rolls back the schema upgrade and all new omission records")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("DROP TRIGGER fail_branch_sweep")
    removed_nodes = len(original_nodes) - len(expected_nodes)
    state_prune = json.loads(run(archive, *prune_branches, 2, 2))
    check(state_prune == {"through_height": 3, "omitted_roots": len(marked), "nodes_retained": len(expected_nodes),
                          "nodes_removed": removed_nodes, "archive_commitment": fork_commitment}
          and branch_schema() == 7 and branch_nodes() == expected_nodes,
          "pruning keeps the exact reachable union of periodic and recent roots")
    domain = b"CupidCoin/chainstate-branch-omission/v1"
    marks = {key: sha3_384(len(domain).to_bytes(4, "little") + domain + key + roots[key]).digest() for key in marked}
    with closing(sqlite3.connect(db_path)) as db:
        check(dict(db.execute("SELECT block_id,marker FROM branch_omissions")) == marks,
              "durable markers bind the exact block IDs and roots")
    run(core, "--datadir", target, "info", success=False, reason="omitted branch state requires a local restart anchor")
    run(core, "--datadir", target, "--restart-anchor", restart, "--allow-omitted-bodies", "info",
        success=False, reason="covering the omission")
    run(archive, *prune_branches, 20, 2, success=False, reason="branch state is explicitly omitted")
    check(json.loads(run(archive, *prune_branches, 2, 2)) ==
          {**state_prune, "omitted_roots": 0, "nodes_removed": 0},
          "repeating a retention policy reuses the durable omission records")
    check(json.loads(run(archive, *prune, 2)) == {**zero, "through_height": 3} and
          branch_nodes() == expected_nodes and body_rows() == pruned_bodies and derived_rows() == pruned_state,
          "repeating history pruning after tree pruning needs no previously omitted parent")
    run(archive, *prune[:2], bad_fork, *prune[3:], 2, success=False, reason="final commitment failed")
    check(branch_nodes() == expected_nodes and body_rows() == pruned_bodies and derived_rows() == pruned_state,
          "a damaged archive cannot pass an idempotent history prune")
    # Corrupt an existing undo marker whose parent is explicitly omitted.
    # The repeat must not treat arbitrary bytes as an authorized omission.
    child = next(key for key, header in by_id.items()
                 if header[8:56] in marked and int.from_bytes(header[116:124], "little") <= 3)
    with closing(sqlite3.connect(db_path)) as db, db:
        old_marker, = db.execute("SELECT undo FROM blocks WHERE id=?", (child,)).fetchone()
        assert old_marker.startswith(b"UND1")
        db.execute("UPDATE blocks SET undo=? WHERE id=?", (old_marker[:-1] + bytes([old_marker[-1] ^ 1]), child))
    damaged_markers = derived_rows()
    run(archive, *prune, 2, success=False, reason="undo omission marker differs")
    check(branch_nodes() == expected_nodes and body_rows() == pruned_bodies and derived_rows() == damaged_markers,
          "a corrupted existing marker still prevents a repeat without changing the store")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE blocks SET undo=? WHERE id=?", (old_marker, child))
    # Advancing the cutoff can remove new undo. It must still validate the
    # parent even though older markers no longer need their omitted trees.
    run(archive, *prune, 1, success=False, reason="branch state is explicitly omitted")
    check(branch_nodes() == expected_nodes and body_rows() == pruned_bodies and derived_rows() == pruned_state,
          "a missing parent prevents new omission and rolls back the whole batch")
    check(json.loads(run(core, *keeper, "collect-branch-garbage")) ==
          {"roots_verified": len(roots), "roots_anchored": len(roots), "roots_omitted": len(marked),
           "nodes_retained": len(expected_nodes), "nodes_removed": 0},
          "the collector authenticates the retained trees in the new schema")

    late_peer = root / "late-child-of-omitted-parent"
    run(archive, "restore", "regtest", prefix, late_peer, prefix_report["commitment"])
    late_owner = run(core, "--network", "regtest", "owner-address", "ef" * 48)
    late_tip = json.loads(run(core, "--datadir", late_peer, "mine", 1, late_owner))["tip"]
    late_file = root / "late.blk"
    run(core, "--datadir", late_peer, "export-block", late_tip, late_file)
    genesis = by_id[base_id][8:56].hex()
    with serving(target, startup=keeper[2:]) as receiver:
        offer_regtest_block(receiver, bytes.fromhex(genesis), bytes.fromhex(late_tip), late_file.read_bytes())
        run(core, "--datadir", full_branch_peer, "sync", receiver)
    check(run(core, *keeper, "restart-anchor") == fork_anchor,
          "an inbound offer with no source for missing bodies leaves accepted history intact")

    live_target = root / "live-branch-recovery"
    shutil.copytree(target, live_target)
    with serving(late_peer) as sender, serving(live_target, startup=keeper[2:], connect=(sender,),
            sync_error=f"branch state is explicitly omitted: {base_id.hex()}") as receiver:
        run(core, "--datadir", full_branch_peer, "sync", receiver)
        deadline = time.monotonic() + 10
        with closing(sqlite3.connect(live_target / "chainstate.sqlite")) as db:
            while True:
                accepted = db.execute("SELECT count(*) FROM blocks WHERE id=?", (bytes.fromhex(late_tip),))
                if accepted.fetchone() == (1,) or time.monotonic() >= deadline:
                    break
                time.sleep(0.03)
            check(db.execute("SELECT count(*) FROM blocks WHERE id=?", (bytes.fromhex(late_tip),)).fetchone() == (1,)
                  and dict(db.execute("SELECT block_id,marker FROM branch_omissions")) ==
                  {key: marker for key, marker in marks.items() if key != base_id},
                  "the running node fetches the old body, rebuilds its tree and accepts the blocked fork")
    received = root / "live-recovered.blk"
    run(core, "--datadir", live_target, *keeper[2:], "export-block", late_tip, received)
    check(received.read_bytes() == late_file.read_bytes(),
          "the original anchor still opens the store and the accepted body survives restart")

    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE branch_omissions SET marker=zeroblob(48) WHERE block_id=?", (base_id,))
    run(core, *keeper, "info", success=False, reason="branch omission marker differs")
    with closing(sqlite3.connect(db_path)) as db, db:
        db.execute("UPDATE branch_omissions SET marker=? WHERE block_id=?", (marks[base_id], base_id))
    run(archive, *branch, success=False, reason="branch state is explicitly omitted")
    with serving(full_branch_peer, ipv6=True) as complete:
        restore_base = (*peer_branch[:-2], genesis, base_id.hex(), complete)
        ready = json.loads(run(archive, *restore_base))
        check(ready["restored_roots"] == 1 and ready["replayed_blocks"] == 1 and
              ready["restored_undos"] == 1 and
              ready["restored_undo_bytes"] == len(next(undo for _, key, _, undo in undo_rows if key == base_id)) and
              ready["charged_bytes"] > ready["body_bytes"],
              "peer recovery clears the tree marker and reports its exact retained canonical undo")
        retried = json.loads(run(archive, *restore_base))
        check("restored_roots" not in retried and retried["restored_nodes"] == 0 and
              "restored_undos" not in retried and "restored_undo_bytes" not in retried,
              "peer recovery retry leaves repaired root and undo intact without nonzero telemetry")
    check(json.loads(run(archive, *branch))["restored_roots"] >= 1
          and run(core, *keeper, "restart-anchor") == fork_anchor,
          "recovering the inactive lineage leaves accepted history and the selected tip unchanged")

    report = json.loads(run(archive, "restore-omissions", "regtest", fork_archive, target,
                            fork_commitment, "--reindex"))
    check(report["restored_bodies"] == 5 and derived_rows() == retained_state and body_rows() == retained_bodies and
          json.loads(run(core, "--datadir", target, "verify")) == after_recovery,
          "reindex restores exact body and undo rows from both branches")
    with closing(sqlite3.connect(db_path)) as db:
        check(branch_schema() == 7 and db.execute("SELECT count(*) FROM branch_omissions").fetchone() == (0,),
              "full reindex fills every tree and clears the omission table")

    run(archive, "restore", "regtest", output, target, commitment, success=False)
    run(archive, "export", "regtest", source, output, success=False)
    check(output.read_bytes() == original, "existing source archive is unchanged")
    for profile in ("private-test", "testnet-v1"):
        profile_source = root / profile
        profile_file = root / (profile + ".archive")
        profile_target = root / (profile + "-restored")
        run(core, "--network", profile, "--datadir", profile_source, "info")
        report = json.loads(run(archive, "export", profile, profile_source, profile_file))
        check(report["block_records"] == 0 and report["archive_bytes"] == 280,
              "genesis-only profile is representable")
        check(json.loads(run(archive, "verify-disk", profile, profile_file, scratch, report["commitment"])) == report
              and not list(scratch.iterdir()), "disk replay supports the genesis-only profile")
        run(archive, "restore", profile, profile_file, profile_target, report["commitment"])
        check(json.loads(run(core, "--network", profile, "--datadir", profile_target, "verify"))["tip"]
              == report["tip"], "profile-specific genesis restored")
print(f"history archive CLI: {checks} checks passed")
