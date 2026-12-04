#!/usr/bin/env python3
"""Measure fresh-process archive operations over disposable standard regtest histories."""
import argparse
import hashlib
import json
from pathlib import Path
import platform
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="CMake build with CUPID_BENCHMARKS=ON")
    parser.add_argument("--blocks", type=int, nargs="+", default=[100, 1000])
    parser.add_argument("--disk-verify", action="store_true", help="also replay each archive in disposable indexed state")
    args = parser.parse_args()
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
            records.append({
                "blocks": count,
                "source_files_before_export": source_sizes,
                "source_files_after_export": sizes(source),
                "archive_sha256": digest(archive),
                "restored_files_after_verify": sizes(restored),
                "phases": phases,
            })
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
