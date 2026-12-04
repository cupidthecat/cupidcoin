#!/usr/bin/env python3
"""Replay the retained signed inputs with both qualified benchmark variants."""

from datetime import datetime, timezone
import gzip
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess

REVISION = "79ae68aba52f55627a6b0408ea1fb8f3ff667e2b"
WORKTREE = Path("/mnt/c/Users/imike/cupidcoin/build/private-index-phases")
VALIDATION = Path("/home/imike/.local/state/cupidcoin-validation/private-index-phases-79ae68aba52f")
BUILD = VALIDATION / "gcc"
OUTPUT = WORKTREE / "build/measurements/private-index-phases"
INPUTS = VALIDATION / "measurement-inputs"
ORIGINAL = WORKTREE / "docs/research/data/private-index-collection-2026-12-03"
QUALIFICATION = WORKTREE / "build/qualification" / REVISION
BASE_VERIFIER_SHA256 = "c3735e8e6e371acce170855b42b623cb545a5206e6f2115b1e37a28076448dd8"
FIXTURE_IDENTITIES = {
    256: ("c150d889a14aec36d8f9b7799d70081bc9724721ace9ab36978e188a8dc7286a",
          "35e699592a20883ec101096c757d97d28f1e4bd8cc4299dd9245b639391807fd",
          "892a8afac994f5be390d19c147d101ea0a930c8fe152950b27cb55b8da55d85a"),
    1024: ("346fa27b05e4421aa97fb37143298a6639b58db3318cfcc440745b364c683e27",
           "a2672e7a4e119c8eca4b23495210e59603245f3658857124caf571239aa933d9",
           "f276a21dba7d19eb6d7dc853e8b079000975f7578436591e217487cd5cd80f81"),
}


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def now():
    return datetime.now(timezone.utc).isoformat()


def verify_catalog(catalog, root):
    count = 0
    for line in catalog.read_text(encoding="utf-8").splitlines():
        expected, name = line.split("  ", 1)
        require(digest(root / name) == expected, f"catalog differs: {catalog}: {name}")
        count += 1
    require(count > 0, f"empty catalog: {catalog}")
    return count


def write_json(path, value):
    with path.open("x", encoding="utf-8", newline="\n") as destination:
        json.dump(value, destination, indent=2, sort_keys=True)
        destination.write("\n")


def main():
    for compiler in ("gcc", "clang"):
        require((QUALIFICATION / compiler / "exit-code.txt").read_text().strip() == "0",
                f"{compiler} qualification has not completed successfully")
    require(not OUTPUT.exists(), "measurement output already exists")
    require(not INPUTS.exists(), "measurement input directory already exists")
    require(digest(ORIGINAL / "verify.py") == BASE_VERIFIER_SHA256, "base verifier changed")
    source_count = verify_catalog(QUALIFICATION / "gcc/source-sha256.txt", VALIDATION / "src")
    binary_count = verify_catalog(QUALIFICATION / "gcc/binary-sha256.txt", BUILD)
    verify_catalog(QUALIFICATION / "gcc/dependency-sha256.txt", Path("/"))
    manifest = json.loads((ORIGINAL / "fixture-manifest.json").read_text())
    require(manifest["benchmark_revision"] == "40916c19b984c8654da11f1278bba14a51fc35f1",
            "original fixture benchmark revision differs")
    require([(item["blocks"], item["name"]) for item in manifest["fixtures"]] ==
            [(256, "256.bin"), (1024, "1024.bin")], "original fixture set differs")
    for item in manifest["fixtures"]:
        input_sha256, gzip_sha256, record_sha256 = FIXTURE_IDENTITIES[item["blocks"]]
        require(item["sha256"] == input_sha256 and item["gzip_sha256"] == gzip_sha256,
                "original fixture identity differs")
        require(digest(ORIGINAL / "runs" / f'{item["blocks"]}-record.jsonl') == record_sha256,
                "original recording identity differs")
    OUTPUT.mkdir(parents=True)
    INPUTS.mkdir()
    (OUTPUT / "fixtures").mkdir()
    (OUTPUT / "runs").mkdir()
    shutil.copyfile(ORIGINAL / "verify.py", OUTPUT / "base_verify.py")
    manifest.update({
        "benchmark_revision": REVISION,
        "source_archive": "docs/research/data/private-index-collection-2026-12-03",
        "source_benchmark_revision": "40916c19b984c8654da11f1278bba14a51fc35f1",
        "source_archive_git_revision": "c2c44c66c783cb6d52f8e47a6c6dd0e67d222e72",
    })
    for item in manifest["fixtures"]:
        case = str(item["blocks"])
        compressed = ORIGINAL / "fixtures" / (item["name"] + ".gz")
        require(digest(compressed) == item["gzip_sha256"], "retained compressed input changed")
        require(compressed.stat().st_size == item["gzip_bytes"], "compressed input size changed")
        raw = gzip.decompress(compressed.read_bytes())
        require(hashlib.sha256(raw).hexdigest() == item["sha256"], "retained signed input changed")
        require(len(raw) == item["uncompressed_bytes"], "signed input size changed")
        (INPUTS / item["name"]).write_bytes(raw)
        shutil.copyfile(compressed, OUTPUT / "fixtures" / compressed.name)
        for extension in ("jsonl", "exit.txt", "stderr.txt"):
            shutil.copyfile(ORIGINAL / "runs" / f"{case}-record.{extension}",
                            OUTPUT / "runs" / f"{case}-record.{extension}")
        require((OUTPUT / "runs" / f"{case}-record.exit.txt").read_text().strip() == "0", "original recording failed")
        require((OUTPUT / "runs" / f"{case}-record.stderr.txt").stat().st_size == 0, "original recording stderr is not empty")
        item["record_path"] = f"runs/{case}-record.jsonl"
        item["record_sha256"] = digest(OUTPUT / item["record_path"])
        require(item["record_sha256"] == FIXTURE_IDENTITIES[item["blocks"]][2],
                "copied recording identity differs")
    write_json(OUTPUT / "fixture-manifest.json", manifest)
    commands = []
    record = {
        "schema": "cupid.private-index-phase-measurement.v1",
        "benchmark_revision": REVISION,
        "started_utc": now(),
        "source_catalog_files_checked": source_count,
        "binary_catalog_files_checked": binary_count,
        "working_directory": str(BUILD),
        "commands": commands,
        "status": "incomplete",
        "limitations": [
            "The two signed recordings and their completion sidecars are reused byte for byte from the cited archive.",
            "Each replay is a fresh process. Commands run serially on an otherwise uncontrolled host; caches are not flushed.",
            "Timing observations include instrumentation and are not independent repeated trials or latency bounds.",
        ],
    }
    environment = os.environ.copy()
    environment["LC_ALL"] = "C"

    def run(name, argv):
        item = {"name": name, "argv": [str(value) for value in argv], "started_utc": now()}
        commands.append(item)
        prefix = OUTPUT / "runs" / name
        print(f"running {name}", flush=True)
        with Path(str(prefix) + ".jsonl").open("xb") as stdout, Path(str(prefix) + ".stderr.txt").open("xb") as stderr:
            completed = subprocess.run(item["argv"], cwd=BUILD, env=environment,
                                       stdout=stdout, stderr=stderr, check=False)
        item.update({"finished_utc": now(), "exit_code": completed.returncode})
        Path(str(prefix) + ".exit.txt").write_text(str(completed.returncode) + "\n")
        require(completed.returncode == 0, f"{name} failed; retained raw output must be inspected")
        require(Path(str(prefix) + ".stderr.txt").stat().st_size == 0, f"{name} wrote stderr")

    try:
        variants = {"control": BUILD / "private_index_collection_bench",
                    "phases": BUILD / "private_index_collection_phase_bench"}
        for variant, binary in variants.items():
            run(f"{variant}-vfs-self-check", [binary, "vfs-self-check"])
        for case in (256, 1024):
            for variant, binary in variants.items():
                for mode in ("off", "collect"):
                    run(f"{case}-{variant}-{mode}", [binary, "replay", INPUTS / f"{case}.bin", mode, "64"])
        verify_catalog(QUALIFICATION / "gcc/source-sha256.txt", VALIDATION / "src")
        verify_catalog(QUALIFICATION / "gcc/binary-sha256.txt", BUILD)
        verify_catalog(QUALIFICATION / "gcc/dependency-sha256.txt", Path("/"))
        record["status"] = "passed"
    except Exception as error:
        record["failure"] = f"{type(error).__name__}: {error}"
        raise
    finally:
        record["finished_utc"] = now()
        write_json(OUTPUT / "measurement-run.json", record)
    print(f"measurement complete: {OUTPUT}", flush=True)


if __name__ == "__main__":
    main()
