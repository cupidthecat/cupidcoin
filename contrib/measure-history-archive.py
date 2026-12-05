#!/usr/bin/env python3
"""Measure fresh-process archive operations over disposable standard regtest histories."""
import argparse
from contextlib import closing
import filecmp
import hashlib
import json
from pathlib import Path
import platform
import shutil
import sqlite3
import subprocess
import tempfile
import time


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1024 * 1024):
            sha.update(chunk)
    return sha.hexdigest()


def measure(root, name, *command):
    timing = root / (name + ".time")
    start = time.monotonic_ns()
    result = subprocess.run(
        ["/usr/bin/time", "-f", "%M", "-o", str(timing), *map(str, command)],
        text=True, capture_output=True, timeout=600,
    )
    elapsed_ms = (time.monotonic_ns() - start) / 1_000_000
    if result.returncode:
        raise RuntimeError(f"{name}: {result.returncode}: {result.stderr}")
    return {
        "elapsed_ms": elapsed_ms,
        "peak_rss_kib": int(timing.read_text().strip()),
        "result": json.loads(result.stdout),
        "stderr": result.stderr,
    }


def sizes(directory):
    # Logical lengths of closed ordinary files, including any retained sidecars.
    return {file.name: file.stat().st_size for file in sorted(directory.iterdir())
            if file.is_file() and not file.is_symlink()}


def logical_state(directory):
    """Stream the records common to resident and authenticated schemas."""
    result = {}
    with closing(sqlite3.connect((directory / "chainstate.sqlite").as_uri() + "?mode=ro", uri=True)) as db:
        for table, query in (
                ("blocks", "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival"),
                ("coins", "SELECT outpoint,value,checksum FROM coins ORDER BY outpoint"),
                ("transaction_ids", "SELECT id FROM transaction_ids ORDER BY id"),
                ("tip", "SELECT value FROM metadata WHERE key='tip'")):
            sha = hashlib.sha256()
            count = 0
            for row in db.execute(query):
                count += 1
                for value in row:
                    if isinstance(value, int):
                        sha.update(b"I" + value.to_bytes(8, "little", signed=False))
                    elif isinstance(value, bytes):
                        sha.update(b"B" + len(value).to_bytes(8, "little"))
                        sha.update(value)
                    else:
                        raise RuntimeError(f"unexpected {table} value type")
            result[table] = {"rows": count, "sha256": sha.hexdigest()}
        result["schema"] = db.execute("PRAGMA user_version").fetchone()[0]
    return result


def restore_pairs(root, core, history, archive, exported, samples, first_resident, first_verified, restored):
    expected = exported["commitment"]
    reference = logical_state(restored)
    if reference["schema"] != 2:
        raise RuntimeError("resident restore did not use schema v2")
    pairs = []
    for i in range(samples):
        order = ("restore", "restore-disk") if i % 2 == 0 else ("restore-disk", "restore")
        results = {}
        for mode in order:
            if i == 0 and mode == "restore":
                directory, restored_result, verified = restored, first_resident, first_verified
            else:
                directory = root / f"pair-{i}-{mode}"
                restored_result = measure(root, f"pair-{i}-{mode}", history, mode,
                                          "regtest", archive, directory, expected)
                verified = measure(root, f"pair-{i}-{mode}-verify", core, "--network", "regtest",
                                   "--datadir", directory, "verify")
            state = logical_state(directory)
            expected_schema = 2 if mode == "restore" else 3
            if (restored_result["result"] != exported or verified["result"] != first_verified["result"] or
                    state["schema"] != expected_schema or
                    any(state[key] != reference[key] for key in reference if key != "schema") or
                    (directory / "blocks.log").stat().st_size != 64):
                raise RuntimeError(f"{mode} disagrees with the verified reference restoration")
            results[mode] = {"restore": restored_result, "verify": verified,
                             "logical_state": state, "files_after_verify": sizes(directory)}
        pairs.append({"order": list(order), "results": results})
    return pairs


def export_pairs(root, core, history, source, archive, exported, samples):
    indexed = root / "export-source"
    scratch = root / "export-scratch"
    shutil.copytree(source, indexed)
    scratch.mkdir(mode=0o700)
    migration = measure(root, "export-source-migration", core, "--network", "regtest",
                        "--datadir", indexed, "enable-branch-state")
    reference = logical_state(indexed)
    if reference["schema"] != 3:
        raise RuntimeError("export comparison requires an authenticated schema-v3 source")

    pairs = []
    for i in range(samples):
        order = ("export", "export-disk") if i % 2 == 0 else ("export-disk", "export")
        results = {}
        for mode in order:
            name = f"pair-{i}-{mode}"
            destination = root / f"{name}.archive"
            args = (history, mode, "regtest", indexed, destination)
            if mode == "export-disk":
                args += (scratch,)
            observed = measure(root, name, *args)
            if (observed["result"] != exported or not filecmp.cmp(archive, destination, shallow=False) or
                    any(scratch.iterdir())):
                raise RuntimeError(f"{mode} disagrees with the verified reference archive or left scratch data")
            results[mode] = observed
            destination.unlink()
        pairs.append({"order": list(order), "results": results})
    if logical_state(indexed) != reference:
        raise RuntimeError("archive export changed the source ledger or retained records")
    return {"source_migration": migration, "source_files_after_export": sizes(indexed),
            "source_state": reference, "pairs": pairs}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="CMake build with CUPID_BENCHMARKS=ON")
    parser.add_argument("--blocks", type=int, nargs="+", default=[100, 1000])
    parser.add_argument("--disk-verify", action="store_true", help="also replay each archive in disposable indexed state")
    parser.add_argument("--disk-restore", action="store_true", help="compare resident and indexed restoration")
    parser.add_argument("--restore-pairs", type=int, default=1, help="matched restore pairs, alternating order (1..5)")
    parser.add_argument("--disk-export", action="store_true", help="compare resident and indexed export")
    parser.add_argument("--export-pairs", type=int, default=1, help="matched export pairs, alternating order (1..5)")
    args = parser.parse_args()
    if not 1 <= args.restore_pairs <= 5 or (not args.disk_restore and args.restore_pairs != 1):
        parser.error("--restore-pairs requires --disk-restore and a count in 1..5")
    if not 1 <= args.export_pairs <= 5 or (not args.disk_export and args.export_pairs != 1):
        parser.error("--export-pairs requires --disk-export and a count in 1..5")
    binaries = {name: (args.build / name).resolve()
                for name in ("cupidcoin", "cupidcoin-history", "history_archive_fixture")}
    records = []
    for count in args.blocks:
        with tempfile.TemporaryDirectory(prefix="cupid-history-measure-") as directory:
            root = Path(directory)
            source, restored, archive = root / "source", root / "restored", root / "chain.archive"
            core, history, fixture = (binaries[name] for name in binaries)
            phases = {}
            phases["prepare"] = measure(root, "prepare", fixture, source, count)
            source_sizes = sizes(source)
            phases["export"] = measure(root, "export", history, "export", "regtest", source, archive)
            exported = phases["export"]["result"]
            expected = exported["commitment"]
            phases["verify"] = measure(root, "verify", history, "verify", "regtest", archive, expected)
            if args.disk_verify:
                scratch = root / "scratch"
                scratch.mkdir(mode=0o700)
                phases["verify_disk"] = measure(root, "verify-disk", history, "verify-disk", "regtest",
                                                archive, scratch, expected)
                if phases["verify_disk"]["result"] != exported or any(scratch.iterdir()):
                    raise RuntimeError("disk replay identity or scratch cleanup mismatch")
            phases["restore"] = measure(root, "restore", history, "restore", "regtest", archive, restored, expected)
            phases["restored_verify"] = measure(root, "restored-verify", core, "--network", "regtest",
                                                "--datadir", restored, "verify")
            generated = phases["prepare"]["result"]
            checked = phases["restored_verify"]["result"]
            if not (exported == phases["verify"]["result"] == phases["restore"]["result"] and
                    generated["tip"] == exported["tip"] == checked["tip"] and
                    checked["chainwork"] == exported["work"] and
                    generated["body_bytes"] == exported["body_bytes"] and
                    count == generated["blocks"] == exported["block_records"] == checked["stored_blocks"] and
                    exported["archive_bytes"] == archive.stat().st_size and
                    (restored / "blocks.log").stat().st_size == 64 and checked["mempool"] == 0):
                raise RuntimeError("archive benchmark identity or restored state mismatch")
            record = {
                "blocks": count,
                "source_files_before_export": source_sizes,
                "source_files_after_export": sizes(source),
                "archive_sha256": digest(archive),
                "restored_files_after_verify": sizes(restored),
                "phases": phases,
            }
            if args.disk_restore:
                record["restore_pairs"] = restore_pairs(root, core, history, archive, exported,
                    args.restore_pairs, phases["restore"], phases["restored_verify"], restored)
            if args.disk_export:
                record["export_comparison"] = export_pairs(root, core, history, source, archive,
                    exported, args.export_pairs)
            records.append(record)
    source = Path(__file__).resolve().parents[1]
    print(json.dumps({
        "environment": platform.platform(),
        "binary_sha256": {name: digest(path) for name, path in binaries.items()},
        "source_sha256": {name: digest(source / name) for name in
                          ("src/history_archive.cpp", "src/history_archive_main.cpp",
                           "benchmarks/history_archive_fixture.cpp", "contrib/measure-history-archive.py")},
        "method": "GNU time per-process maximum RSS, monotonic wall time; no OS cache eviction",
        "workloads": records,
    }, indent=2))


if __name__ == "__main__":
    main()
