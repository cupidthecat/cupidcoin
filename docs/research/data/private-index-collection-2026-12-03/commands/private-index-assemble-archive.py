#!/usr/bin/env python3
"""Assemble completed private-index evidence; never build or run a benchmark."""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import xml.etree.ElementTree as ET

CORE = "1faee1546e511a0e518fd0f0726521a15dfeac64"
BENCH = "40916c19b984c8654da11f1278bba14a51fc35f1"
ROOT = next(parent for parent in Path(__file__).resolve().parents
            if (parent / "CMakeLists.txt").is_file() and (parent / "src/chain.cpp").is_file())
ARCHIVE = ROOT / "docs/research/data/private-index-collection-2026-12-03"
STATE = Path("/home/imike/.local/state/cupidcoin-validation")
CORE_HOME = STATE / ("private-index-final-" + CORE[:12])
BENCH_HOME = STATE / ("private-index-benchmark-" + BENCH[:12])
CORE_EVIDENCE = ROOT / "build/final-validation" / CORE
BENCH_EVIDENCE = ROOT / "build/benchmark-validation" / BENCH
MEASUREMENTS = ROOT / "build/measurements" / BENCH
V = runpy.run_path(str(ARCHIVE / "verify.py"), run_name="archive_verifier")
MAPS = {"source": {}, "binary": {}}


def need(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def digest(path):
    return V["hash_file"](path)


def write_json(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + "\n", encoding="utf-8")


def copy(source, target):
    need(source.is_file(), f"Missing retained evidence: {source}")
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    need(digest(source) == digest(target), f"Copy differs: {target}")


def compress(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    with source.open("rb") as original, target.open("wb") as raw:
        with gzip.GzipFile(filename="", fileobj=raw, mode="wb", compresslevel=9, mtime=0) as compressed:
            shutil.copyfileobj(original, compressed)
    with gzip.open(target, "rb") as restored:
        need(hashlib.sha256(restored.read()).hexdigest() == digest(source), f"Compressed fixture differs: {target}")


def catalog(path):
    result = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.fullmatch(r"([0-9a-f]{64}) [ *](.+)", line)
        need(match and match[2] not in result, f"Invalid catalog: {path}")
        result[match[2]] = match[1]
    need(result, f"Empty catalog: {path}")
    return result


def cache(path):
    values = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.match(r"([^/:][^:]*):[^=]+=(.*)$", line)
        if match:
            values[match[1]] = match[2]
    keys = ("CMAKE_BUILD_TYPE", "CMAKE_CXX_COMPILER", "CUPID_SANITIZERS", "CUPID_QT_WALLET",
            "CUPID_BENCHMARKS", "CUPID_CRYPTO_INTEROP", "CUPID_FUZZING", "OPENSSL_CRYPTO_LIBRARY",
            "SQLite3_LIBRARY", "CMAKE_CXX_FLAGS", "CMAKE_CXX_FLAGS_RELEASE", "CMAKE_CXX_FLAGS_DEBUG")
    return {key: values[key] for key in keys if key in values}


def ctest(path, log, expected):
    suite = ET.parse(path).getroot()
    tests = suite.findall(".//testcase")
    need(int(suite.attrib["tests"]) == expected == len(tests), f"Wrong test count: {path}")
    need(all(int(suite.attrib.get(key, "0")) == 0 for key in ("failures", "errors", "disabled", "skipped")),
         f"Non-passing CTest suite: {path}")
    need(all(test.find("failure") is None and test.find("error") is None and test.find("skipped") is None
             for test in tests), f"Non-passing testcase: {path}")
    seconds = re.findall(r"Total Test time \(real\) =\s*([0-9.]+) sec", log)
    need(len(seconds) == 1, f"Missing CTest wall time: {path}")
    return {"tests": expected, "failures": 0, "ctest_wall_seconds": float(seconds[0]),
            "ctest_wall_seconds_as_printed": seconds[0], "junit_suite_seconds": suite.attrib["time"],
            "junit_timestamp_as_recorded": suite.attrib.get("timestamp"),
            "test_cases": [{"name": item.attrib["name"], "seconds": float(item.attrib["time"])} for item in tests]}


def normalized_source_archive(label, source):
    raw = catalog(source)
    need(len(raw) == 1, f"Expected one source tar: {source}")
    original, expected = next(iter(raw.items()))
    tar = Path(original)
    need(tar.is_file() and digest(tar) == expected, f"Source tar differs: {tar}")
    name = label + "-source-archive-sha256.txt"
    (ARCHIVE / name).write_text(f"{expected}  {tar.name}\n", encoding="utf-8")
    MAPS["source"][name] = str(tar.parent)
    copy(source, ARCHIVE / "provenance" / label / "archive-sha256.txt")
    return {"sha256": expected, "recorded_path": original, "normalized_catalog": name,
            "bytes": tar.stat().st_size, "included_in_archive": False}


def qualification(label, evidence, revision, source_root, build_root, tests, source_count):
    need((evidence / "exit-code.txt").read_text().strip() == "0", f"Incomplete qualification: {label}")
    need((evidence / "revision.txt").read_text().strip() == revision, f"Wrong revision: {label}")
    sources = catalog(evidence / "source-sha256.txt")
    need(len(sources) == source_count, f"Wrong source count: {label}")
    need(all(not Path(name).is_absolute() and ".." not in Path(name).parts for name in sources),
         f"Non-relative source catalog: {label}")
    recheck = (evidence / "source-recheck.txt").read_text().splitlines()
    need(len(recheck) == source_count and all(line.endswith(": OK") for line in recheck), f"Source recheck failed: {label}")
    for source in sorted(evidence.iterdir()):
        if source.is_file() and source.name != "archive-sha256.txt":
            copy(source, ARCHIVE / (label + "-" + source.name))
    archive = normalized_source_archive(label, evidence / "archive-sha256.txt")
    MAPS["source"][label + "-source-sha256.txt"] = str(source_root)
    MAPS["binary"][label + "-binary-sha256.txt"] = str(build_root)
    log = (evidence / "command-output.log").read_text()
    result = {"revision": revision, "exit_code": 0, "source_files": source_count, "source_recheck": "passed",
              "source_archive": archive, "configuration": cache(evidence / "CMakeCache.txt"),
              "ctest": ctest(evidence / "ctest.xml", log, tests),
              "timestamps_utc": re.findall(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$", log, re.M)}
    if (evidence / "smoke").exists():
        smoke = evidence / "smoke"
        source, checkpoints = V["verify_case"]((smoke / "input-16.bin").read_bytes(), V["rows"](smoke / "record.jsonl"),
                                               V["rows"](smoke / "off.jsonl"), V["rows"](smoke / "collect.jsonl"),
                                               require_observed=True)
        V["verify_vfs_self_check"](V["rows"](evidence / "vfs-self-check.jsonl"))
        for item in sorted(smoke.iterdir()):
            if item.suffix == ".bin":
                compress(item, ARCHIVE / "provenance" / label / "smoke" / (item.name + ".gz"))
            else:
                copy(item, ARCHIVE / "provenance" / label / "smoke" / item.name)
        result["smoke"] = {"blocks": source["blocks"], "shared_checkpoints": checkpoints, "sha256": source["sha256"],
                           "strict_case_validation": "passed", "vfs_self_check": "passed",
                           "process_status_scope": "The successful qualification script ran all smoke commands under set -e; no separate smoke exit sidecars were captured."}
    return result, sources


def historical():
    old = CORE_EVIDENCE / "gcc"
    need((old / "exit-code.txt").read_text().strip() == "1", "Initial core preflight status changed")
    log = (old / "command-output.log").read_text()
    need("/lib64/" in log and "No such file or directory" in log and "+ cmake -S " not in log and
         "+ cmake --build " not in log, "Initial core failure was not the recorded pre-compile dependency lookup")
    for item in sorted(old.iterdir()):
        if item.is_file():
            copy(item, ARCHIVE / "provenance" / "core-gcc-initial-preflight" / item.name)
    observations = {}
    for label in ("observer-01", "observer-02"):
        directory = ROOT / "build/validation" / label
        for item in sorted(directory.rglob("*")):
            if not item.is_file():
                continue
            target = ARCHIVE / "provenance" / label / item.relative_to(directory)
            if item.suffix == ".bin":
                compress(item, target.with_suffix(".bin.gz"))
            else:
                copy(item, target)
        suite = ET.parse(directory / "ctest.xml").getroot()
        observations[label] = {"tests": int(suite.attrib["tests"]), "failures": int(suite.attrib.get("failures", "0")),
                               "source_snapshot_available": False,
                               "source_catalog_status": "Recorded historical hashes; no claim of verification against the final source."}
    need(observations["observer-01"]["failures"] == 1 and observations["observer-02"]["failures"] == 0,
         "Development observer outcomes differ")
    observations["observer-01"]["failure"] = "Initial VFS fixture could not open a raw handle; its source catalog, CTest XML and failure log are retained."
    observations["observer-02"]["result"] = "Corrected development fixture passed its observer test, standalone self-check and signed 16-block smoke before the frozen benchmark qualification."
    return {"core_gcc_initial_preflight": {"exit_code": 1, "compiled": False,
            "reason": "The initial launcher looked for OpenSSL in lib64; the qualifying run used the existing lib/libcrypto.a."},
            "development_observer": observations}


def spread(values):
    need(values, "Cannot summarize an empty observation set")
    return {"min": min(values), "max": max(values)}


def mode_summary(rows):
    checkpoints = rows[1:-1]
    final = checkpoints[-1]
    measured = [row for row in checkpoints if row["collection"] is not None]
    result = {"checkpoints": rows[-1]["checkpoints"], "collections": rows[-1]["collections"],
              "final_identity": rows[-1]["identity"], "final_indexes": final["indexes"],
              "final_checkpoint_vfs_logical_extents": final["vfs_current_logical_extents"],
              "final_process_lifetime_peak_rss_bytes": rows[-1]["process_lifetime_peak_rss_bytes"],
              "checkpoint_vfs_ranges": {name: spread([row["vfs_current_logical_extents"][name] for row in checkpoints])
                                        for name in V["EXTENTS"]}, "index_observation_ranges": {}, "free_page_reuse": {}}
    for name in ("owner", "metadata"):
        result["index_observation_ranges"][name] = {key: spread([row["indexes"][name][key] for row in checkpoints])
                                                    for key in final["indexes"][name]}
        events = [{"height": row["identity"]["height"], **row["since_previous_checkpoint"][name]}
                  for row in checkpoints if row["since_previous_checkpoint"] is not None and
                  row["since_previous_checkpoint"][name]["reusable_pages_decrease"] > 0]
        result["free_page_reuse"][name] = {"net_decrease_events": len(events),
            "events_without_logical_page_growth": sum(event["page_count_change"] <= 0 for event in events),
            "sum_net_freelist_decrease_pages": sum(event["reusable_pages_decrease"] for event in events), "events": events}
    if measured:
        values = [row["collection"] for row in measured]
        scalars = [key for key, value in values[0].items() if type(value) is int]
        result["collection_ranges"] = {key: spread([value[key] for value in values]) for key in scalars}
        result["sqlite_peak_above_entry_ranges"] = {peak: spread([value[peak] - value[first] for value in values])
                                                   for first, _, peak in V["SQLITE_COUNTERS"]}
        result["vfs_collection_ranges"] = {name: {field: spread([value["vfs_logical_extents"][name][field] for value in values])
                                                  for field in ("before_bytes", "after_bytes", "peak_bytes")}
                                             for name in V["EXTENTS"]}
        result["vfs_peak_above_entry_ranges"] = {name: spread([value["vfs_logical_extents"][name]["peak_bytes"] -
                                                                value["vfs_logical_extents"][name]["before_bytes"] for value in values])
                                                 for name in V["EXTENTS"]}
        result["largest_pauses"] = [{"height": row["identity"]["height"], "phase": row["phase"],
                                     "combined_pause_ns": row["collection"]["combined_pause_ns"]}
                                    for row in sorted(measured, key=lambda item: item["collection"]["combined_pause_ns"], reverse=True)[:5]]
        result["pause_ranges_by_phase"] = {phase: spread([row["collection"]["combined_pause_ns"] for row in measured if row["phase"] == phase])
                                           for phase in ("after", "repeat")}
        result["total_nodes_removed"] = {name: sum(value[name]["nodes_removed"] for value in values) for name in ("owner", "metadata")}
        last_before = next(row for row in reversed(checkpoints) if row["phase"] == "before")
        last_after = next(row for row in reversed(checkpoints) if row["phase"] == "after")
        result["final_first_collection_page_changes"] = {name: {
            "before_pages": last_before["indexes"][name]["page_count"], "after_pages": last_after["indexes"][name]["page_count"],
            "before_free_pages": last_before["indexes"][name]["freelist_count"], "after_free_pages": last_after["indexes"][name]["freelist_count"]}
            for name in ("owner", "metadata")}
    return result


def measurements():
    need((MEASUREMENTS / "exit-code.txt").read_text().strip() == "0", "Measurement is not complete")
    need((MEASUREMENTS / "revision.txt").read_text().strip() == BENCH, "Measurement revision differs")
    for item in sorted((MEASUREMENTS / "runs").iterdir()):
        need(item.is_file(), "Unexpected nested measurement directory")
        copy(item, ARCHIVE / "runs" / item.name)
    for name in ("command-output.log", "exit-code.txt", "revision.txt"):
        copy(MEASUREMENTS / name, ARCHIVE / ("measurement-" + name))
    copy(MEASUREMENTS / "fixtures.sha256", ARCHIVE / "fixtures.sha256")
    raw_binary = catalog(MEASUREMENTS / "binary-sha256.txt")
    need(len(raw_binary) == 1, "Expected one measurement executable")
    path, sha = next(iter(raw_binary.items()))
    need(Path(path) == BENCH_HOME / "gcc/private_index_collection_bench" and digest(Path(path)) == sha,
         "Measurement executable differs")
    need(catalog(BENCH_EVIDENCE / "gcc/binary-sha256.txt")["private_index_collection_bench"] == sha,
         "Measurement executable does not match qualification")
    (ARCHIVE / "measurement-binary-sha256.txt").write_text(f"{sha}  private_index_collection_bench\n")
    MAPS["binary"]["measurement-binary-sha256.txt"] = str(BENCH_HOME / "gcc")
    copy(MEASUREMENTS / "binary-sha256.txt", ARCHIVE / "provenance/measurement/binary-sha256.txt")
    V["process_status"](ARCHIVE, "vfs-self-check")
    V["verify_vfs_self_check"](V["rows"](ARCHIVE / "runs/vfs-self-check.jsonl"))
    fixtures, cases, starts = [], [], {}
    for blocks in (256, 1024):
        original = MEASUREMENTS / "fixtures" / f"{blocks}.bin"
        compressed = ARCHIVE / "fixtures" / f"{blocks}.bin.gz"
        compress(original, compressed)
        rows = {}
        for mode in ("record", "off", "collect"):
            V["process_status"](ARCHIVE, f"{blocks}-{mode}")
            rows[mode] = V["rows"](ARCHIVE / "runs" / f"{blocks}-{mode}.jsonl")
        source, checkpoint_count = V["verify_case"](original.read_bytes(), rows["record"], rows["off"], rows["collect"], require_observed=True)
        fixtures.append({"name": f"{blocks}.bin", "blocks": blocks, "sha256": source["sha256"],
                         "uncompressed_bytes": source["bytes"], "gzip_sha256": digest(compressed),
                         "gzip_bytes": compressed.stat().st_size, "gzip_mtime": 0, "gzip_embedded_filename": ""})
        cases.append({"blocks": blocks, "interval": rows["off"][0]["interval"], "fixture_sha256": source["sha256"],
                      "shared_checkpoints": checkpoint_count, "consumed_frame_commitment": source["commitment"],
                      "off": mode_summary(rows["off"]), "collect": mode_summary(rows["collect"])})
        starts[str(blocks)] = {"off": rows["off"][0], "collect": rows["collect"][0]}
    write_json(ARCHIVE / "fixture-manifest.json", {"schema": "cupid.private-index-collection.fixtures.v1",
               "benchmark_revision": BENCH, "fixtures": fixtures})
    limits = [
        "One recorded signed fixture and one fresh replay per mode at each size; pause values are observations, not a statistical performance comparison.",
        "The workload keeps one coin at height one and two thereafter, but transaction history and accepted metadata remain live and grow.",
        "Owner 2n-1 and metadata 6N-1 counts apply to the current roots of this straight-chain workload; retained copied Chains and forks are covered by separate correctness tests.",
        "SQL page_count times page_size is the logical database page extent, not a VFS file-length measurement or filesystem allocated-block count.",
        "A collection can free rows while increasing SQL page_count to hold its marking workspace; no immediate file-shrink behavior is inferred.",
        "Freelist decreases between checkpoints show net reuse; their sum may count the same page repeatedly and does not identify unique physical pages.",
        "VFS current extents and simultaneous peaks cover tracked logical files. RAM journals, shared-memory regions, filesystem allocated blocks and physical device writes are excluded.",
        "C++ requested-byte peaks cover successful scoped C++ allocations, not total heap. SQLite counters are process-global and their independent peaks must not be added.",
        "Process-lifetime peak RSS includes the input, resident oracle, manual ledger, observer, validation and reopen work; it does not isolate Node or collector memory.",
        "Full reconciliation warms the indexes before collection. There is no automatic collection scheduler, physical compaction, pruning, cache eviction or concurrent-workload measurement."]
    comparison = {"schema": "cupid.private-index-collection.comparison.v1", "core_revision": CORE,
                  "benchmark_revision": BENCH, "measurement_binary_sha256": sha, "limits": limits, "cases": cases}
    write_json(ARCHIVE / "comparison.json", comparison)
    return comparison, starts


def hashes():
    files = sorted(path for path in ARCHIVE.rglob("*") if path.is_file() and path.name != "SHA256SUMS" and "__pycache__" not in path.parts)
    text = "".join(f"{digest(path)}  {path.relative_to(ARCHIVE).as_posix()}\n" for path in files)
    (ARCHIVE / "SHA256SUMS").write_text(text, encoding="utf-8")
    print(f"SHA256SUMS covers {len(files)} retained files.")


def assemble():
    qualifications, sources = {}, {}
    for kind in ("gcc", "clang"):
        qualifications["core-" + kind], sources["core-" + kind] = qualification(
            "core-" + kind, CORE_EVIDENCE / (kind + "-01"), CORE, CORE_HOME / "src", CORE_HOME / kind, 49, 251)
        qualifications["bench-" + kind], sources["bench-" + kind] = qualification(
            "bench-" + kind, BENCH_EVIDENCE / kind, BENCH, BENCH_HOME / "src", BENCH_HOME / kind, 1, 252)
    need(sources["core-gcc"] == sources["core-clang"], "Core compiler source catalogs differ")
    need(sources["bench-gcc"] == sources["bench-clang"], "Benchmark compiler source catalogs differ")
    differences = sorted(name for name in set(sources["core-gcc"]) | set(sources["bench-gcc"])
                         if sources["core-gcc"].get(name) != sources["bench-gcc"].get(name))
    need(differences == ["CMakeLists.txt", "benchmarks/private_index_collection_bench.cpp",
                         "benchmarks/private_index_collection_vfs.hpp"], "Unexpected core/benchmark source differences")
    need(all(sources["core-gcc"].get(name) == sha for name, sha in sources["bench-gcc"].items()
             if name.startswith(("src/", "include/", "tests/"))), "Production or test sources changed")
    history = historical()
    comparison, starts = measurements()
    for name in ("qualify-private-indexes.sh", "qualify-private-benchmark.sh", "measure-private-indexes.sh"):
        copy(ROOT / "build" / name, ARCHIVE / "commands" / name)
    copy(Path(__file__), ARCHIVE / "commands/private-index-assemble-archive.py")
    log = (MEASUREMENTS / "command-output.log").read_text()
    cpu = {}
    for line in (CORE_EVIDENCE / "gcc-01/cpu.txt").read_text().splitlines():
        if ":" in line:
            key, value = line.split(":", 1)
            cpu[key.strip()] = value.strip()
    environment = {"schema": "cupid.private-index-collection.environment.v1",
        "measurement_timestamps_utc": re.findall(r"^\d{4}-\d\d-\d\dT\d\d:\d\d:\d\dZ$", log, re.M),
        "cpu_recording_source": "core-gcc-cpu.txt", "cpu_as_recorded": cpu,
        "qualification_configurations": {key: value["configuration"] for key, value in qualifications.items()},
        "measurement_start_rows": starts, "verification_roots_as_used": MAPS,
        "dependency_catalogs": [key + "-dependency-sha256.txt" for key in qualifications],
        "environment_limits": ["CPU information was captured by the core qualification scripts on the shared WSL host.",
            "The archive preserves raw configuration and compiler logs; it does not claim a controlled bare-metal environment.",
            "No host memory, allocator, OS-cache or power isolation was established."]}
    write_json(ARCHIVE / "environment.json", environment)
    write_json(ARCHIVE / "validation-summary.json", {"schema": "cupid.private-index-collection.validation.v1",
        "core_revision": CORE, "benchmark_revision": BENCH, "qualifications": qualifications, "earlier_attempts": history,
        "source_agreement": {"core_gcc_clang_files": 251, "benchmark_gcc_clang_files": 252,
            "core_benchmark_differences": differences, "src_include_tests_unchanged": True},
        "measurement": {"completed_commands": 7, "all_exit_codes_zero": True, "all_stderr_empty": True,
                        "cases": [case["blocks"] for case in comparison["cases"]], "strict_case_checks": "passed"},
        "archive_verification": {"command": "python3 -B verify.py --require-observed-metrics with explicit source/binary roots and --check-dependencies",
            "self_test_negative_controls": 52, "result_evidence": "archive-verifier.log",
            "scope": "Checks retained evidence and supplied file hashes; it does not independently execute consensus or cryptographic verification."}})
    write_json(ARCHIVE / "verification-roots.json", MAPS)
    hashes()
    for case in comparison["cases"]:
        collect = case["collect"]
        print(json.dumps({"blocks": case["blocks"], "final_collected_indexes": collect["final_indexes"],
                          "largest_pause": collect["largest_pauses"][0],
                          "cpp_peak": collect["collection_ranges"]["peak_live_requested_cpp_bytes"]}, sort_keys=True))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hash-only", action="store_true")
    args = parser.parse_args()
    if args.hash_only:
        hashes()
    else:
        assemble()
