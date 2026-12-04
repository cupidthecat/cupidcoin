#!/usr/bin/env python3
"""Check the optional metadata-shadow benchmark on retained signed fixtures.

Every invocation uses a fresh process. Input clones, commands, outputs and
rejections remain available after success or failure. This is a smoke check,
not a performance comparison; Node still performs normal startup verification.
"""

import argparse
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import traceback


BLOCKS, SPENDS, DEPTH = 8, 2, 2
MAX_NODES, MAX_BYTES = 10000, 8 * 1024 * 1024
MANIFEST = "block-body-bench.txt"
FULL_ANCHOR = "benchmark-full-anchor.txt"
HEADER_BYTES = 520
U64_MAX = (1 << 64) - 1


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha256(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for data in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(data)
    return digest.hexdigest()


def tagged(tag, data):
    name = tag.encode("ascii")
    return hashlib.sha3_384(len(name).to_bytes(4, "little") + name + data).digest()


def fold(tag, values):
    value = bytes(48)
    for item in values:
        value = tagged(tag, value + item)
    return value.hex()


def unique(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def reject_constant(value):
    raise ValueError(f"non-finite JSON value: {value}")


def read_json(path):
    require(path.stat().st_size <= 128 * 1024, "benchmark JSON exceeds its parser bound")
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique, parse_constant=reject_constant)


def save(path, value):
    with path.open("x", encoding="utf-8", newline="\n") as stream:
        json.dump(value, stream, sort_keys=True, indent=2, allow_nan=False)
        stream.write("\n")


def unsigned(value):
    return type(value) is int and 0 <= value <= U64_MAX


def finite(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def tree_files(directory):
    result = []
    for path in sorted(directory.rglob("*")):
        require(not path.is_symlink(), f"unexpected fixture symlink: {path}")
        if path.is_dir():
            continue
        require(path.is_file(), f"unexpected fixture entry: {path}")
        result.append({"path": path.relative_to(directory).as_posix(),
                       "bytes": path.stat().st_size, "sha256": sha256(path)})
    return result


def manifest(directory, workload=None):
    raw = (directory / MANIFEST).read_bytes()
    require(len(raw) <= 4096, "manifest exceeds its parser bound")
    lines = raw.decode("ascii").splitlines()
    forked = workload is None or workload["inactive_branches"] > 0
    growing = workload is None or workload["growing"]
    version = 3 if forked else (2 if growing else 1)
    require(lines and lines[0] == f"CUPID-BLOCK-BODY-BENCH-{version}", "fixture manifest version differs")
    names = ["growing", "inactive_branches", "inactive_depth"] if forked else []
    names += ["blocks", "spends", "body_bytes", "tip", "work", "coin_txid", "coin_amount", "owner",
              "history_count", "history_hash", "bodies_hash"]
    if growing or forked:
        names.append("coins_hash")
    if forked:
        names.append("arrivals_hash")
    pairs = [line.split(" ") for line in lines[1:]]
    require(all(len(pair) == 2 for pair in pairs) and [pair[0] for pair in pairs] == names,
            "manifest fields are missing, duplicated or reordered")
    values = dict(pairs)
    if workload is None:
        require(values["growing"] == "1" and values["blocks"] == str(BLOCKS) and values["spends"] == str(SPENDS) and
                values["inactive_depth"] == str(DEPTH) and values["inactive_branches"] in ("1", "2"),
                "manifest does not describe the finite smoke workload")
    else:
        require(values["blocks"] == str(workload["blocks"]) and values["spends"] == str(workload["spends"]),
                "manifest does not describe the requested history")
        if forked:
            require(values["growing"] == str(int(growing)) and
                    all(values[key] == str(workload[key]) for key in ("inactive_branches", "inactive_depth")),
                    "manifest does not describe the requested branches")
    return values, tagged("CupidCoin/benchmark-manifest/v1", raw).hex()


def closed_connection(directory):
    database = directory / "chainstate.sqlite"
    wal = directory / "chainstate.sqlite-wal"
    require(not wal.exists() or wal.stat().st_size == 0, "fixture has an uncheckpointed WAL")
    return sqlite3.connect(database.as_uri() + "?mode=ro&immutable=1", uri=True)


def row_digest(rows):
    """Bind all logical rows with explicit type and length framing."""
    digest, count = hashlib.sha256(), 0
    for row in rows:
        digest.update(len(row).to_bytes(4, "little"))
        for value in row:
            if value is None:
                kind, encoded = b"n", b""
            elif type(value) is bytes:
                kind, encoded = b"b", value
            elif type(value) is str:
                kind, encoded = b"s", value.encode("utf-8")
            elif type(value) is int:
                kind, encoded = b"i", str(value).encode("ascii")
            else:
                raise ValueError("unexpected SQLite row type")
            digest.update(kind + len(encoded).to_bytes(8, "little") + encoded)
        count += 1
    return {"rows": count, "sha256": digest.hexdigest()}


def database_catalog(directory):
    connection = closed_connection(directory)
    try:
        require(connection.execute("PRAGMA user_version").fetchone() == (3,), "fixture is not schema v3")
        tables = {}
        for table, order in (("metadata", "key"), ("blocks", "arrival"), ("coins", "outpoint"),
                             ("transaction_ids", "id"), ("branch_nodes", "hash"), ("branch_roots", "block_id")):
            tables[table] = row_digest(connection.execute(f"SELECT * FROM {table} ORDER BY {order}"))
        schema = row_digest(connection.execute("SELECT type,name,tbl_name,sql FROM sqlite_schema ORDER BY type,name"))
        metadata = dict(connection.execute("SELECT key,value FROM metadata"))
        records = connection.execute(
            "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival").fetchall()
        roots = dict(connection.execute("SELECT block_id,root FROM branch_roots"))
        coins = connection.execute("SELECT outpoint,value,checksum FROM coins ORDER BY outpoint").fetchall()
        history = [row[0] for row in connection.execute("SELECT id FROM transaction_ids ORDER BY id")]
    finally:
        connection.close()
    require(records and len(roots) == len(records), "fixture root cardinality differs")
    for ordinal, row in enumerate(records, 1):
        arrival, identity, body, body_hash, work, undo, state_hash = row
        require(arrival == ordinal and all(type(value) is bytes for value in row[1:]) and
                len(identity) == len(body_hash) == len(state_hash) == 48 and len(work) == 64 and len(body) >= 132,
                "stored record encoding differs")
        require(tagged("CupidCoin/block/v1", body[:132]) == identity and
                tagged("CupidCoin/chainstate-block/v1", body) == body_hash and
                tagged("CupidCoin/chainstate-record/v1", identity + work + undo) == state_hash,
                "stored record checksum differs")
        require(identity in roots and len(roots[identity]) == 48, "stored root is missing or malformed")
    require(all(type(point) is bytes and len(point) == 52 and type(value) is bytes and len(value) == 67 and
                tagged("CupidCoin/chainstate-coin/v1", point + value) == checksum for point, value, checksum in coins),
            "selected coin encoding or checksum differs")
    require(all(type(value) is bytes and len(value) == 48 for value in history), "selected history encoding differs")
    selected = [row for row in records if row[1] == metadata["tip"]]
    require(len(selected) == 1 and max(records, key=lambda row: row[4])[1] == metadata["tip"],
            "fixture selected work or tip differs")
    return {"tables": tables, "schema": schema, "tip": metadata["tip"].hex(), "work": selected[0][4].hex(),
            "genesis": metadata["genesis"].hex(),
            "parameters": tagged("CupidCoin/chainstate-parameters/v1", metadata["parameters"]).hex(),
            "network": int.from_bytes(metadata["parameters"][4:8], "little"),
            "selected_root": roots[metadata["tip"]].hex(), "records": len(records), "coins": len(coins),
            "history": len(history), "body_bytes": sum(len(row[2]) for row in records),
            "undo_bytes": sum(len(row[5]) for row in records),
            "largest_payload": max(len(row[2]) + len(row[5]) for row in records),
            "bodies_hash": fold("CupidCoin/benchmark-bodies/v1", (row[3] for row in records)),
            "arrivals_hash": fold("CupidCoin/benchmark-arrivals/v1", (row[1] for row in records)),
            "coins_hash": fold("CupidCoin/benchmark-coins/v1", (point + value for point, value, _ in coins)),
            "history_hash": fold("CupidCoin/benchmark-history/v1", history)}


def undo_items(data):
    require(len(data) >= 16 and int.from_bytes(data[:4], "little") == 1, "unexpected undo framing")
    offset, total = 4, 0
    for width in (119, 119, 48):
        require(offset + 4 <= len(data), "truncated undo count")
        count = int.from_bytes(data[offset:offset + 4], "little")
        offset += 4 + count * width
        require(offset <= len(data), "truncated undo records")
        total += count
    require(offset == len(data), "trailing undo records")
    return total


def anchor(metadata, records, roots):
    require(records, "this finite prefix fixture must include its funding blocks")
    digest = tagged("CupidCoin/restart-prefix/start/v1", metadata["parameters"] + metadata["genesis"])
    for _, identity, body, body_hash, work, undo, state_hash in records:
        digest = tagged("CupidCoin/restart-prefix/record/v1", digest + identity + body[:132] + body_hash + work +
                        state_hash + undo_items(undo).to_bytes(8, "little") + roots[identity])
    tip = max(records, key=lambda row: row[4])[1]
    digest = tagged("CupidCoin/restart-prefix/end/v1", digest + len(records).to_bytes(8, "little") + tip)
    return str(len(records)) + ":" + digest.hex()


def earlier_generation(directory):
    """Remove only the last losing branch from a private copy of signed input.

    Normal Node startup validates the resulting prefix before any export. The
    selected ledger/tip stay fixed; no signature, body, undo or root is invented.
    """
    connection = sqlite3.connect(directory / "chainstate.sqlite")
    try:
        cutoff = 2 + BLOCKS + DEPTH
        connection.execute("PRAGMA foreign_keys=ON")
        with connection:
            connection.execute("DELETE FROM branch_roots WHERE block_id IN (SELECT id FROM blocks WHERE arrival>?)", (cutoff,))
            connection.execute("DELETE FROM blocks WHERE arrival>?", (cutoff,))
        connection.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchall()
        metadata = dict(connection.execute("SELECT key,value FROM metadata"))
        records = connection.execute(
            "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival").fetchall()
        roots = dict(connection.execute("SELECT block_id,root FROM branch_roots"))
    finally:
        connection.close()
    require(len(records) == cutoff, "prefix construction removed the wrong arrival count")
    values, _ = manifest(directory)
    values["inactive_branches"] = "1"
    values["bodies_hash"] = fold("CupidCoin/benchmark-bodies/v1", (row[3] for row in records))
    values["arrivals_hash"] = fold("CupidCoin/benchmark-arrivals/v1", (row[1] for row in records))
    (directory / MANIFEST).write_text("CUPID-BLOCK-BODY-BENCH-3\n" +
        "".join(f"{name} {value}\n" for name, value in values.items()), encoding="ascii")
    (directory / FULL_ANCHOR).write_text(anchor(metadata, records, roots), encoding="ascii")
    half = 2 + (len(records) - 2 + 1) // 2
    (directory / "benchmark-half-anchor.txt").write_text(anchor(metadata, records[:half], roots), encoding="ascii")


def check_fixture(report, directory, catalog, workload=None):
    values, commitment = manifest(directory, workload)
    fixture = report["fixture"]
    blocks, spends = int(values["blocks"]), int(values["spends"])
    branches, depth = int(values.get("inactive_branches", "0")), int(values.get("inactive_depth", "0"))
    growing = workload is None or workload["growing"]
    regular = blocks + branches * depth
    retained = blocks * spends if growing else 0
    body_bytes = 181 + spends * (5428 + (58 if growing else 0))
    expected = {"regular_blocks": blocks, "initial_blocks": 2, "spends_per_regular_block": spends,
                "signatures": regular * spends, "regular_body_bytes": body_bytes,
                "regular_witness_payload_bytes": spends * (1952 + 3309),
                "all_non_genesis_encoded_bytes": 239 + 181 + regular * body_bytes,
                "live_utxos": 1 + retained, "growing_live_state": growing,
                "transaction_history_entries": 2 + blocks * (spends + 1),
                "regular_delta_spent_coins": 1, "regular_delta_created_coins": 1 + (spends if growing else 0),
                "manifest_sha3_commitment": commitment, "tip": values["tip"], "work": values["work"]}
    if branches:
        expected.update(inactive_branches=branches, inactive_depth=depth, all_non_genesis_blocks=2 + regular)
    for name in ("arrivals", "bodies", "coins", "history"):
        if name + "_hash" not in values:
            continue
        if branches:
            expected[name + "_sha3_commitment"] = values[name + "_hash"]
        require(values[name + "_hash"] == catalog[name + "_hash"], "manifest commitment differs from retained rows")
    require(fixture == expected and all(type(fixture[key]) is type(value) for key, value in expected.items()),
            "reported fixture identity differs")
    require(catalog["tip"] == values["tip"] and catalog["work"] == values["work"] and
            catalog["records"] == 2 + regular and catalog["coins"] == expected["live_utxos"] and
            catalog["history"] == expected["transaction_history_entries"], "retained fixture state differs")


def check_phases(report, names, allocated):
    require([phase["name"] for phase in report["phases"]] == names, "benchmark phase sequence differs")
    for phase in report["phases"]:
        require(finite(phase["milliseconds"]), "invalid elapsed time")
        require(all(unsigned(phase[key]) for key in ("sqlite_bytes_before", "sqlite_bytes_after", "sqlite_peak_bytes_during_phase")),
                "invalid SQLite allocation observation")
        require(phase["sqlite_peak_bytes_during_phase"] >= max(phase["sqlite_bytes_before"], phase["sqlite_bytes_after"]),
                "SQLite peak is below an endpoint")
        counters = phase["cpp_allocations"]
        require((type(counters) is list and len(counters) == 4) if allocated else counters is None,
                "allocation executable identity differs")
        if allocated:
            for counter in counters:
                require(all(unsigned(value) for key, value in counter.items() if key != "requested_size_filter"),
                        "invalid C++ allocation counter")
                for unit in ("calls", "bytes"):
                    require(counter[f"peak_live_{unit}"] >= max(counter[f"live_{unit}_before"], counter[f"live_{unit}_after"]),
                            "C++ peak is below an endpoint")


def check_report(report, directory, catalog, mode, selected, allocated, workload=None):
    require(report["benchmark"] == "block_body_residency_v1" and report["mode"] == mode and
            report["allocation_observation"] is allocated and report["state_checks_passed"] is True,
            "benchmark mode, executable or state validation differs")
    check_fixture(report, directory, catalog, workload)
    artifact_mode = mode in ("shadow-export", "shadow-compare")
    names = ["prepare_fixture"] if mode == "prepare-authenticated" else ["cached_constructor"] + (
        ["metadata_shadow_call"] if artifact_mode else []) + ["close_node"]
    check_phases(report, names, allocated)
    if mode == "prepare-authenticated":
        require("metadata_shadow" not in report, "preparation unexpectedly entered shadow mode")
        return
    storage = report["startup_storage_report"]
    expected = {"tip": catalog["tip"], "block_records": catalog["records"], "body_bytes": catalog["body_bytes"],
                "undo_bytes": catalog["undo_bytes"], "largest_record_payload_bytes": catalog["largest_payload"],
                "selected_coins": catalog["coins"], "selected_transaction_ids": catalog["history"],
                "branch_roots_verified": catalog["records"], "anchored_blocks": 0}
    require({key: value for key, value in storage.items() if key != "limits"} == expected and
            all(type(storage[key]) is type(value) for key, value in expected.items()),
            "shadow mode skipped or changed normal startup verification")
    shadow = report["metadata_shadow"]
    require(shadow["selected_state"] == selected and shadow["literal_unanchored_open"] is True and
            shadow["completed"] is True, "shadow mode did not complete in the requested representation")
    if not artifact_mode:
        require(shadow["artifact"] is None and shadow["timing"] is None, "open-only control performed shadow work")
        return
    timing = shadow["timing"]
    require(timing["clock"] == "steady_clock" and type(timing["callback_count"]) is int and timing["callback_count"] == 1,
            "shadow timing callback did not occur exactly once")
    boundaries = timing["boundaries"]
    require(type(boundaries) is list and len(boundaries) == 4 and
            all(type(value) is int and -(1 << 63) <= value < 1 << 63 for value in boundaries) and
            boundaries == sorted(boundaries), "invalid native timing boundaries")
    keys = ("capture_ticks", "operation_ticks", "final_checks_and_release_ticks")
    require(all(unsigned(timing[key]) and timing[key] == boundaries[index + 1] - boundaries[index]
                for index, key in enumerate(keys)) and unsigned(timing["whole_call_ticks"]) and
            sum(timing[key] for key in keys) == timing["whole_call_ticks"] == boundaries[-1] - boundaries[0],
            "shadow timing intervals do not partition the whole call")
    numerator, denominator = timing["period_numerator"], timing["period_denominator"]
    require(unsigned(numerator) and numerator > 0 and unsigned(denominator) and denominator > 0,
            "invalid clock period")
    milliseconds = float(Fraction(timing["whole_call_ticks"] * numerator * 1000, denominator))
    require(abs(milliseconds - report["phases"][1]["milliseconds"]) <= 0.000501,
            "native timing envelope differs from the rounded whole-call milliseconds")
    artifact = shadow["artifact"]
    require(all(unsigned(artifact[key]) for key in ("nodes", "frame_bytes", "file_bytes", "max_nodes", "max_file_bytes")) and
            artifact["nodes"] <= artifact["max_nodes"] and artifact["file_bytes"] <= artifact["max_file_bytes"],
            "artifact report exceeds its explicit resource budget")
    binding = artifact["binding"]
    for key in ("tip", "work", "genesis", "parameters", "network", "selected_root"):
        require(binding[key] == catalog[key] and type(binding[key]) is type(catalog[key]), "captured binding differs from fixture")
    require(binding["schema"] == 3 and binding["arrivals"] == catalog["records"] and binding["height"] == BLOCKS + 2 and
            binding["coins"] == catalog["coins"] and binding["transaction_ids"] == catalog["history"] and
            (directory / FULL_ANCHOR).read_text(encoding="ascii") == str(binding["arrivals"]) + ":" + binding["anchor"],
            "captured generation differs from the frozen fixture")


def check_artifact(path, artifact):
    require(path.stat().st_size <= MAX_BYTES, "artifact exceeds the smoke parser bound")
    data = path.read_bytes()
    require(len(data) <= MAX_BYTES and len(data) == artifact["file_bytes"] == HEADER_BYTES + artifact["frame_bytes"],
            "artifact byte accounting differs")
    require(data[:8] == b"CPMDSH01" and int.from_bytes(data[8:12], "little") == 1 and
            int.from_bytes(data[12:16], "little") == HEADER_BYTES, "artifact framing differs")
    binding = artifact["binding"]
    for name, offset, width in (("network", 16, 4), ("schema", 20, 4), ("arrivals", 120, 8), ("height", 224, 8),
                                ("coins", 344, 8), ("transaction_ids", 352, 8)):
        require(type(binding[name]) is int and int.from_bytes(data[offset:offset + width], "little") == binding[name],
                "literal artifact integer differs from report")
    for name, offset, width in (("parameters", 24, 48), ("genesis", 72, 48), ("anchor", 128, 48), ("tip", 176, 48),
                                ("work", 232, 64), ("selected_root", 296, 48), ("entries", 360, 48),
                                ("arrival_root", 408, 48), ("active", 456, 48)):
        require(data[offset:offset + width].hex() == binding[name], "literal artifact binding differs from report")
    require(unsigned(artifact["nodes"]) and int.from_bytes(data[504:512], "little") == artifact["nodes"] and
            int.from_bytes(data[512:520], "little") == artifact["frame_bytes"], "literal frame totals differ")
    previous, position = bytes(48), HEADER_BYTES
    for _ in range(artifact["nodes"]):
        require(position + 52 <= len(data), "truncated node frame")
        identity = data[position:position + 48]
        length = int.from_bytes(data[position + 48:position + 52], "little")
        position += 52
        require(identity > previous and length in (57, 147, 349) and position + length <= len(data),
                "node frame order or length differs")
        node = data[position:position + length]
        require(tagged("CupidCoin/entry-index-node/v1", node) == identity, "node content hash differs")
        position += length
        previous = identity
    require(position == len(data), "artifact has trailing bytes")
    return sha256(path)


class Smoke:
    def __init__(self, args):
        self.args = args
        if args.output is None:
            self.output = Path(tempfile.mkdtemp(prefix="cupid-metadata-shadow-bench-")).resolve()
        else:
            self.output = args.output.resolve()
            self.output.mkdir(mode=0o700, parents=False, exist_ok=False)
        info = self.output.stat()
        require(info.st_uid == os.geteuid() and info.st_mode & 0o022 == 0,
                "smoke output must be owned by this user and not writable by others")
        for name in ("commands", "fixtures", "clones", "clone-inputs", "artifacts", "provenance"):
            (self.output / name).mkdir()
        self.commands, self.fixtures, self.artifacts = [], {}, {}
        self.binaries = {}
        for name in ("ordinary", "allocation"):
            path = getattr(args, name).resolve(strict=True)
            require(path.is_file() and os.access(path, os.X_OK), f"benchmark is not executable: {path}")
            self.binaries[name] = {"path": str(path), "sha256": sha256(path), "bytes": path.stat().st_size}
        source = Path(__file__).resolve(strict=True)
        self.source_hash = sha256(source)
        shutil.copy2(source, self.output / "provenance" / source.name)
        save(self.output / "invocation.json", {"schema": "cupid.metadata-shadow-benchmark-smoke.v1",
             "source": {"path": str(source), "sha256": self.source_hash}, "binaries": self.binaries,
             "output": str(self.output), "timeout_seconds": args.timeout_seconds,
             "workload": {"blocks": BLOCKS, "spends": SPENDS, "growing": True,
                          "inactive_branches": 2, "inactive_depth": DEPTH},
             "limits": ["Every Node performs full unanchored startup; artifact data never authorizes startup.",
                        "The earlier generation is a private prefix of the same signed history, validated by Node before export.",
                        "Python checks fixture bytes, hashes, logical rows, literal framing and timing arithmetic; Node checks consensus.",
                        "No timing, allocation or memory threshold is a performance claim."]})

    def invoke(self, label, executable, directory, mode, selected=None, artifact=None,
               nodes=MAX_NODES, byte_limit=MAX_BYTES, extra=(), rejection=None):
        binary = self.binaries[executable]
        require(sha256(Path(binary["path"])) == binary["sha256"], "benchmark binary changed before invocation")
        run = self.output / "commands" / f"{len(self.commands) + 1:04d}-{label}"
        run.mkdir()
        command = [binary["path"], "--mode", mode, "--directory", str(directory), "--source-revision", "smoke-only"]
        if selected is not None:
            command += ["--selected-state", selected]
        if artifact is not None:
            command += ["--shadow-file", str(artifact), "--shadow-max-nodes", str(nodes), "--shadow-max-bytes", str(byte_limit)]
        command += list(extra)
        save(run / "command.json", {"argv": command, "cwd": str(self.output), "binary_sha256": binary["sha256"],
             "expected_returncode": 1 if rejection else 0, "expected_error_substring": rejection,
             "timeout_seconds": self.args.timeout_seconds})
        status = {"returncode": None, "timed_out": False, "spawn_error": None}
        started = time.monotonic()
        try:
            with (run / "stdout.json").open("xb") as stdout, (run / "stderr.txt").open("xb") as stderr:
                with subprocess.Popen(command, cwd=self.output, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr) as process:
                    try:
                        status["returncode"] = process.wait(timeout=self.args.timeout_seconds)
                    except subprocess.TimeoutExpired:
                        status["timed_out"] = True
                        process.kill()
                        status["returncode"] = process.wait()
        except OSError as error:
            status["spawn_error"] = str(error)
        finally:
            status["wall_seconds"] = time.monotonic() - started
            status["outputs"] = {name: {"bytes": (run / name).stat().st_size, "sha256": sha256(run / name)}
                                 for name in ("stdout.json", "stderr.txt") if (run / name).is_file()}
            save(run / "exit.json", status)
            self.commands.append({"directory": run.relative_to(self.output).as_posix(), "label": label, **status})
        require(not status["timed_out"] and status["spawn_error"] is None and
                status["returncode"] == (1 if rejection else 0), f"unexpected command result: {label}")
        if rejection:
            error = (run / "stderr.txt").read_text(encoding="utf-8")
            require((run / "stdout.json").stat().st_size == 0 and rejection in error,
                    f"rejection did not reach its intended failure: {label}")
            return None
        require((run / "stderr.txt").stat().st_size == 0, f"successful command wrote stderr: {label}")
        return read_json(run / "stdout.json")

    def freeze(self, name, directory):
        catalog = database_catalog(directory)
        inventory = tree_files(directory)
        self.fixtures[name] = {"directory": directory, "catalog": catalog, "inventory": inventory}
        save(self.output / (name + "-fixture.json"), {"directory": str(directory), "catalog": catalog, "files": inventory})
        return catalog

    def clone(self, name, label):
        fixture = self.fixtures[name]
        directory = self.output / "clones" / label
        shutil.copytree(fixture["directory"], directory)
        require(tree_files(directory) == fixture["inventory"], "clone differs from its frozen signed input")
        save(self.output / "clone-inputs" / (label + ".json"),
             {"source": str(fixture["directory"]), "clone": str(directory), "files": fixture["inventory"]})
        return directory

    def success(self, label, name, executable, selected, mode, artifact=None, directory=None, observed=False):
        directory = directory or self.clone(name, label)
        before = database_catalog(directory)
        require(before == self.fixtures[name]["catalog"], "input clone logical rows differ")
        old_artifact = sha256(artifact) if artifact and mode == "shadow-compare" else None
        report = self.invoke(label, executable, directory, mode, selected, artifact,
                             extra=["--observe-startup", "1"] if observed else [])
        check_report(report, directory, before, mode, selected, executable == "allocation")
        require(database_catalog(directory) == before, "successful shadow operation changed primary logical rows")
        require(report["checkpointed_database_bytes"] == (directory / "chainstate.sqlite").stat().st_size,
                "reported closed database extent differs")
        if artifact:
            details = report["metadata_shadow"]["artifact"]
            require(details["path"] == str(artifact) and details["max_nodes"] == MAX_NODES and
                    details["max_file_bytes"] == MAX_BYTES, "artifact path or requested limits differ")
            digest = check_artifact(artifact, details)
            require(old_artifact is None or digest == old_artifact, "comparison changed its input artifact")
            self.artifacts[str(artifact)] = digest
        if observed:
            observation = report["startup_observation"]
            require(observation["primary_connections"] == observation["ordered_scans_started"] ==
                    observation["ordered_statement_ends"] == 1 and observation["observer_errors"] == 0 and
                    observation["queries_pinned_to_read_transaction"] is True and
                    observation["ordered_scan_active_at_return"] is False,
                    "existing constructor observer did not complete normally")
        return report

    def rejected(self, label, executable, selected, mode, artifact, nodes=MAX_NODES, byte_limit=MAX_BYTES,
                 error="metadata shadow", inside=False):
        directory = self.clone("current", label)
        before = database_catalog(directory)
        if inside:
            artifact = directory / "forbidden-shadow.bin"
        old_artifact = sha256(artifact) if artifact.exists() else None
        self.invoke(label, executable, directory, mode, selected, artifact, nodes, byte_limit, rejection=error)
        require(database_catalog(directory) == before, "rejected artifact changed primary logical rows")
        require(sha256(artifact) == old_artifact if old_artifact is not None else not artifact.exists(),
                "rejected operation changed an existing artifact or created an output")
        self.success(label + "-normal-reopen", "current", executable, selected, "shadow-open", directory=directory)

    def run(self):
        current = self.output / "fixtures" / "current"
        prepared = self.invoke("prepare-signed-fixture", "ordinary", current, "prepare-authenticated",
            extra=["--blocks", str(BLOCKS), "--spends", str(SPENDS), "--grow-state", "1",
                   "--inactive-branches", "2", "--inactive-depth", str(DEPTH)])
        current_catalog = self.freeze("current", current)
        check_report(prepared, current, current_catalog, "prepare-authenticated", None, False)

        prefix = self.output / "fixtures" / "earlier"
        shutil.copytree(current, prefix)
        require(tree_files(prefix) == self.fixtures["current"]["inventory"], "prefix source bytes differ")
        earlier_generation(prefix)
        prefix_catalog = self.freeze("earlier", prefix)
        require(current_catalog["records"] == prefix_catalog["records"] + DEPTH and
                all(current_catalog[key] == prefix_catalog[key] for key in
                    ("tip", "work", "selected_root", "coins", "history", "coins_hash", "history_hash")),
                "earlier generation must change arrivals while retaining selected state")
        save(self.output / "prefix-derivation.json", {"source": str(current), "derived": str(prefix),
             "removed_arrivals": list(range(prefix_catalog["records"] + 1, current_catalog["records"] + 1)),
             "changed_tables": ["blocks", "branch_roots"], "selected_state_unchanged": True,
             "note": "Only the final losing branch was removed from a private copy. Node must verify this prefix before export."})
        self.success("earlier-normal-open", "earlier", "ordinary", "resident", "shadow-open")
        stale = self.output / "artifacts" / "earlier.bin"
        earlier_report = self.success("earlier-export", "earlier", "ordinary", "resident", "shadow-export", stale)

        reference_path, reference_report, reference_digest = None, None, None
        for executable in ("ordinary", "allocation"):
            for selected in ("resident", "disk-selected"):
                label = executable + "-" + selected
                self.success(label + "-open", "current", executable, selected, "shadow-open", observed=True)
                artifact = self.output / "artifacts" / (label + ".bin")
                report = self.success(label + "-export", "current", executable, selected, "shadow-export", artifact)
                digest = self.artifacts[str(artifact)]
                if reference_path is None:
                    reference_path, reference_report, reference_digest = artifact, report, digest
                require(digest == reference_digest and report["metadata_shadow"]["artifact"]["binding"] ==
                        reference_report["metadata_shadow"]["artifact"]["binding"],
                        "paired representations or executables exported different bytes/state")
                self.success(label + "-compare", "current", executable, selected, "shadow-compare", reference_path)

        earlier_binding = earlier_report["metadata_shadow"]["artifact"]["binding"]
        current_binding = reference_report["metadata_shadow"]["artifact"]["binding"]
        require(earlier_binding["tip"] == current_binding["tip"] and
                earlier_binding["arrivals"] + DEPTH == current_binding["arrivals"] and
                earlier_binding["anchor"] != current_binding["anchor"], "stale artifact is not a distinct same-tip generation")
        original = reference_path.read_bytes()
        malformed = {
            "truncated-header": original[:HEADER_BYTES - 1],
            "bad-magic": bytes([original[0] ^ 1]) + original[1:],
            "trailing-byte": original + b"\x00",
            "bad-node-hash": original[:-1] + bytes([original[-1] ^ 1]),
            "forged-arrival-count": original[:120] + (current_binding["arrivals"] + 1).to_bytes(8, "little") + original[128:],
        }
        for index, (name, data) in enumerate(malformed.items()):
            path = self.output / "artifacts" / (name + ".bin")
            with path.open("xb") as stream:
                stream.write(data)
            self.rejected(name, "allocation" if index % 2 else "ordinary",
                          "disk-selected" if index % 2 else "resident", "shadow-compare", path,
                          error="metadata node content hash mismatch" if name == "bad-node-hash" else "metadata shadow")
        self.rejected("stale-same-tip-generation", "allocation", "resident", "shadow-compare", stale)
        nodes = reference_report["metadata_shadow"]["artifact"]["nodes"]
        require(nodes > 0 and len(original) > HEADER_BYTES, "smoke artifact must contain a nonempty tree")
        self.rejected("compare-node-budget", "ordinary", "disk-selected", "shadow-compare", reference_path, nodes=nodes - 1)
        self.rejected("compare-byte-budget", "allocation", "resident", "shadow-compare", reference_path,
                      byte_limit=len(original) - 1)
        self.rejected("export-node-budget", "allocation", "disk-selected", "shadow-export",
                      self.output / "artifacts" / "node-budget-output.bin", nodes=nodes - 1)
        self.rejected("export-byte-budget", "ordinary", "resident", "shadow-export",
                      self.output / "artifacts" / "byte-budget-output.bin", byte_limit=len(original) - 1)
        self.rejected("artifact-inside-node", "ordinary", "resident", "shadow-export", reference_path,
                      error="shadow artifact must be outside", inside=True)
        self.rejected("exclusive-output", "allocation", "disk-selected", "shadow-export", reference_path)

        require(len(self.commands) == 39 and sum(row["returncode"] == 1 for row in self.commands) == 12,
                "finite smoke command coverage differs")
        for fixture in self.fixtures.values():
            require(tree_files(fixture["directory"]) == fixture["inventory"], "frozen fixture changed")
        for path, digest in self.artifacts.items():
            require(sha256(Path(path)) == digest, "retained valid artifact changed")
        for binary in self.binaries.values():
            require(sha256(Path(binary["path"])) == binary["sha256"], "benchmark binary changed")
        require(sha256(Path(__file__).resolve()) == self.source_hash and
                sha256(self.output / "provenance" / Path(__file__).name) == self.source_hash, "smoke checker source changed")
        summary = {"schema": "cupid.metadata-shadow-benchmark-smoke.v1", "status": "passed", "commands": self.commands,
                   "successful_commands": 27, "expected_rejections": 12, "normal_reopens_after_rejection": 12,
                   "deterministic_artifact_sha256": reference_digest, "valid_artifacts": self.artifacts,
                   "same_tip_generation_rejected": True, "output": str(self.output)}
        save(self.output / "summary.json", summary)
        print(json.dumps({key: value for key, value in summary.items() if key not in ("commands", "valid_artifacts")}, sort_keys=True))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ordinary", type=Path, required=True)
    parser.add_argument("--allocation", type=Path, required=True)
    parser.add_argument("--output", type=Path, help="new retained output directory; default is a fresh system temporary directory")
    parser.add_argument("--timeout-seconds", type=int, default=120)
    args = parser.parse_args()
    require(os.name == "posix" and 1 <= args.timeout_seconds <= 3600, "POSIX host and a finite timeout are required")
    smoke = Smoke(args)
    try:
        smoke.run()
    except Exception as error:
        save(smoke.output / "failure.json", {"status": "failed", "error": str(error), "traceback": traceback.format_exc(),
             "commands": smoke.commands, "output": str(smoke.output)})
        raise


if __name__ == "__main__":
    try:
        main()
    except Exception as error:
        print(f"metadata shadow benchmark smoke: {error}", file=sys.stderr)
        sys.exit(1)
