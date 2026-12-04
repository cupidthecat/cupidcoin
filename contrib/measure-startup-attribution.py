#!/usr/bin/env python3
"""Measure matched ordinary and instrumented schema-v3 startup."""

import argparse
import importlib.util
import json
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import tempfile
import time


CHECK_PATH = Path(__file__).resolve().with_name("check-startup-attribution-bench.py")
SPEC = importlib.util.spec_from_file_location("cupid_startup_checks", CHECK_PATH)
checker = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(checker)
common = checker.common
require, save, sha256 = checker.require, checker.save, checker.sha256

FIXTURES = {
    "short-history": {"blocks": 64, "spends": 2, "growing": False, "inactive_branches": 0, "inactive_depth": 0},
    "long-history": {"blocks": 512, "spends": 2, "growing": False, "inactive_branches": 0, "inactive_depth": 0},
    "growing-utxo": {"blocks": 512, "spends": 2, "growing": True, "inactive_branches": 0, "inactive_depth": 0},
    "inactive-branches": {"blocks": 512, "spends": 2, "growing": False, "inactive_branches": 4, "inactive_depth": 64},
}
INDEX_PHASES = ("root_authority_build", "metadata_records", "metadata_active", "owner_build")


def millis(ticks, constructor):
    return ticks * constructor["period_numerator"] * 1000 / constructor["period_denominator"]


def sample_summary(ordinary, profiled):
    base = ordinary["startup_attribution"]["constructor"]
    instrumented = profiled["startup_attribution"]
    constructor = instrumented["constructor"]
    timing = instrumented["timing"]
    phases = {phase["name"]: phase["exclusive_ticks"] for phase in timing["phases"]}
    result = {
        "ordinary_ms": millis(base["ticks"], base),
        "profiled_ms": millis(constructor["ticks"], constructor),
        "index_subtotal_ms": millis(sum(phases[name] for name in INDEX_PHASES), constructor),
        "outside_load_ms": millis(timing["outside_load_ticks"], constructor),
    }
    result.update({name + "_ms": millis(ticks, constructor) for name, ticks in phases.items()})
    result["paired_difference_ms"] = result["profiled_ms"] - result["ordinary_ms"]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--source-revision", required=True, help="commit used to build both executables")
    parser.add_argument("--samples", type=int, default=3)
    args = parser.parse_args()
    require(re.fullmatch("[0-9a-f]{40}", args.source_revision) is not None, "use the full source commit ID")
    require(1 <= args.samples <= 20, "samples must be in 1..20")
    output = args.output.resolve()
    output.mkdir()
    binaries = {variant: (args.build / name).resolve(strict=True) for variant, name in
                (("ordinary", "block_body_bench"), ("profiled", "block_body_startup_bench"))}
    benchmark = CHECK_PATH.parent.parent / "benchmarks" / "block_body_bench.cpp"
    sources = (Path(__file__).resolve(), CHECK_PATH, checker.COMMON_PATH, benchmark)
    source_hashes = {path.name: sha256(path) for path in sources}
    hashes = {variant: sha256(path) for variant, path in binaries.items()}
    invocations = []
    common_args = ("--source-revision", args.source_revision, "--source-sha256", source_hashes[benchmark.name])

    def invoke(variant, directory, label, *options):
        binary = binaries[variant]
        require(sha256(binary) == hashes[variant], "executable changed during measurement")
        command = [str(binary), "--directory", str(directory), *options, *common_args]
        start = time.monotonic_ns()
        result = subprocess.run(command, capture_output=True, text=True, timeout=240)
        entry = {"label": label, "variant": variant, "arguments": list(options + common_args),
                 "returncode": result.returncode, "elapsed_ns": time.monotonic_ns() - start,
                 "stderr": result.stderr}
        if result.returncode != 0:
            save(output / "failed-command.json", {**entry, "stdout": result.stdout})
        require(result.returncode == 0 and not result.stderr, f"measurement command failed: {label}")
        entry["report"] = json.loads(result.stdout)
        invocations.append(entry)
        return entry["report"]

    fixtures, groups = {}, []
    for label, workload in FIXTURES.items():
        directory = output / label
        options = ("--blocks", str(workload["blocks"]), "--spends", str(workload["spends"]),
                   "--grow-state", str(int(workload["growing"])),
                   "--inactive-branches", str(workload["inactive_branches"]),
                   "--inactive-depth", str(workload["inactive_depth"]))
        prepared = invoke("ordinary", directory, label, "--mode", "prepare-authenticated", *options)
        catalog, inventory = common.database_catalog(directory), common.tree_files(directory)
        common.check_report(prepared, directory, catalog, "prepare-authenticated", None, False, workload)
        fixtures[label] = {"options": options, "catalog": catalog, "files": inventory,
                           "profile": prepared["fixture"]}
        for selected in ("resident", "disk-selected"):
            for anchor in ("none", "half", "full"):
                samples = []
                for sample in range(args.samples):
                    reports = {}
                    order = ("profiled", "ordinary") if sample % 2 else ("ordinary", "profiled")
                    for variant in order:
                        with tempfile.TemporaryDirectory(prefix="sample-", dir=output) as temporary:
                            clone = Path(temporary) / "node"
                            shutil.copytree(directory, clone)
                            require(common.tree_files(clone) == inventory, "copied sample differs from input")
                            report = invoke(variant, clone, f"{label}-{selected}-{anchor}-{sample + 1}",
                                            "--mode", "startup-open", "--selected-state", selected,
                                            "--startup-anchor", anchor, "--observe-startup", "0")
                            checker.check_report(report, clone, catalog, selected, anchor, variant == "profiled",
                                                 False, workload)
                            require(common.database_catalog(clone) == catalog, "startup changed primary rows")
                            reports[variant] = report
                    require(all(reports["ordinary"][key] == reports["profiled"][key] for key in
                                ("fixture", "startup_storage_report")), "ordinary and instrumented state differs")
                    samples.append(sample_summary(reports["ordinary"], reports["profiled"]))
                medians = {key: round(statistics.median(sample[key] for sample in samples), 3) for key in samples[0]}
                groups.append({"fixture": label, "selected_state": selected, "anchor": anchor,
                               "samples": len(samples), "medians_ms": medians})
        require(common.tree_files(directory) == inventory, "signed fixture changed during measurement")
        print(f"{label}: finished {6 * args.samples} matched pairs", flush=True)

    for path in sources:
        require(sha256(path) == source_hashes[path.name], "measurement source changed")
    save(output / "measurements.json", {"source_revision": args.source_revision, "binary_sha256": hashes,
         "source_sha256": source_hashes, "environment": platform.platform(), "fixtures": fixtures,
         "groups": groups, "invocations": invocations})


if __name__ == "__main__":
    main()
