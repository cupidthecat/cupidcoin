#!/usr/bin/env python3
"""Exercise each body-memory benchmark mode in a fresh process on small fixtures."""

import argparse
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile


BLOCKS = 16
SPENDS = 2
TIMEOUT_SECONDS = 90
MAX_JSON_BYTES = 128 * 1024
MODES = ("prepare", "open", "verify", "reindex", "retain-control")
PHASES = {
    "prepare": ["prepare_fixture"],
    "open": ["cached_constructor", "close_node"],
    "verify": ["cached_constructor", "full_verify", "close_node"],
    "reindex": ["reindex_constructor", "close_node"],
    "retain-control": ["cached_constructor", "retain_owned_body_copies",
                       "release_owned_body_copies", "close_node"],
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def unique_object(pairs):
    result = {}
    for name, value in pairs:
        require(name not in result, f"duplicate JSON key: {name}")
        result[name] = value
    return result


def reject_constant(value):
    raise ValueError(f"non-finite JSON constant: {value}")


def nonnegative(value):
    return type(value) in (int, float) and math.isfinite(value) and value >= 0


def check_report(report, mode, observed, expected_fixture):
    require(type(report) is dict, "benchmark output is not a JSON object")
    require(report["benchmark"] == "block_body_residency_v1", "unexpected benchmark identity")
    require(report["mode"] == mode, "reported mode differs from requested mode")
    require(report["allocation_observation"] is observed, "wrong allocation-observation executable")
    require(report["state_checks_passed"] is True, "fixture state checks did not pass")
    expected_streaming = True if observed and mode != "prepare" else None
    expected_control = True if observed and mode == "retain-control" else None
    require(report["streaming_size_class_check"] is expected_streaming,
            "streaming check failed or its availability was misreported")
    require(report["positive_control_check"] is expected_control,
            "positive control failed or its availability was misreported")

    fixture = report["fixture"]
    require(fixture["regular_blocks"] == BLOCKS and fixture["initial_blocks"] == 2,
            "fixture block count differs from requested smoke workload")
    require(fixture["spends_per_regular_block"] == SPENDS and fixture["live_utxos"] == 1,
            "fixture spend or live-UTXO count differs from requested workload")
    require(fixture["signatures"] == BLOCKS * SPENDS, "fixture signature count changed")
    if expected_fixture is not None:
        require(fixture == expected_fixture, "a mode changed the prepared fixture's reported identity/state")

    phases = report["phases"]
    require(type(phases) is list and [p["name"] for p in phases] == PHASES[mode],
            "missing, duplicate or reordered operation phases")
    for phase in phases:
        require(nonnegative(phase["milliseconds"]), "invalid elapsed time")
        for name in ("sqlite_bytes_before", "sqlite_bytes_after", "sqlite_peak_bytes_during_phase"):
            require(type(phase[name]) is int and phase[name] >= 0, f"invalid SQLite observation: {name}")
        allocations = phase["cpp_allocations"]
        if observed:
            require(type(allocations) is list and len(allocations) == 4,
                    "allocation observations are missing")
            require([a["requested_size_filter"] for a in allocations] ==
                    [None, 1952, 3309, fixture["regular_body_bytes"]],
                    "unexpected allocation-size classes")
            for allocation in allocations:
                for name, value in allocation.items():
                    if name != "requested_size_filter":
                        require(type(value) is int and value >= 0, f"invalid allocation counter: {name}")
        else:
            require(allocations is None, "ordinary executable reported instrumented C++ counters")
        for point in ("process_memory_before", "process_memory_after"):
            for name, value in phase[point].items():
                require(value is None or type(value) is int and value >= 0,
                        f"invalid process-memory observation: {name}")
        for name in ("kernel_read_bytes", "kernel_write_bytes", "kernel_cancelled_write_bytes"):
            value = phase[name]
            require(value is None or type(value) is int and value >= 0,
                    f"invalid process I/O observation: {name}")
    require(type(report["checkpointed_database_bytes"]) is int and report["checkpointed_database_bytes"] > 0,
            "missing checkpointed database size")
    return fixture


def diagnostic(text):
    if text is None:
        return "(empty)"
    if isinstance(text, bytes):
        text = text.decode("utf-8", errors="replace")
    return text[:8192] if text else "(empty)"


def invoke(binary, directory, mode, observed, expected_fixture):
    command = [str(binary), "--mode", mode, "--directory", str(directory),
               "--source-revision", "smoke-only"]
    if mode == "prepare":
        command += ["--blocks", str(BLOCKS), "--spends", str(SPENDS)]
    try:
        completed = subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                                   timeout=TIMEOUT_SECONDS, check=False)
    except subprocess.TimeoutExpired as error:
        raise RuntimeError(f"{binary.name} {mode} timed out after {TIMEOUT_SECONDS}s\n"
                           f"stderr:\n{diagnostic(error.stderr)}\n"
                           f"stdout:\n{diagnostic(error.stdout)}") from error
    try:
        require(completed.returncode == 0, f"unexpected exit code {completed.returncode}")
        require(len(completed.stdout.encode("utf-8")) <= MAX_JSON_BYTES, "benchmark JSON is too large")
        report = json.loads(completed.stdout, object_pairs_hook=unique_object, parse_constant=reject_constant)
        return check_report(report, mode, observed, expected_fixture)
    except (ValueError, KeyError, TypeError, OverflowError) as error:
        raise RuntimeError(f"{binary.name} {mode}: {error}\n"
                           f"stderr:\n{diagnostic(completed.stderr)}\n"
                           f"stdout:\n{diagnostic(completed.stdout)}") from error


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ordinary", type=Path, help="path to block_body_bench")
    parser.add_argument("observed", type=Path, help="path to block_body_alloc_bench")
    arguments = parser.parse_args()
    binaries = (arguments.ordinary.resolve(), arguments.observed.resolve())
    for binary in binaries:
        require(binary.is_file(), f"benchmark executable does not exist: {binary}")
    # Each executable prepares its own public test fixture. Every later mode is
    # a new process; setup allocation peaks cannot carry into an open/verify run.
    with tempfile.TemporaryDirectory(prefix="cupid-body-bench-smoke-") as temporary:
        for binary, observed in zip(binaries, (False, True)):
            directory = Path(temporary) / ("observed" if observed else "ordinary")
            fixture = None
            for mode in MODES:
                fixture = invoke(binary, directory, mode, observed, fixture)
    print(json.dumps({"block_body_benchmark_smoke": "passed", "executables": 2,
                      "fresh_processes": 2 * len(MODES), "regular_blocks_per_fixture": BLOCKS,
                      "spends_per_regular_block": SPENDS, "modes": MODES}, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, ValueError) as error:
        print(f"block body benchmark smoke: {error}", file=sys.stderr)
        sys.exit(1)
