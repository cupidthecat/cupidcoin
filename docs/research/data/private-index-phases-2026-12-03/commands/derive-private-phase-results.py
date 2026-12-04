#!/usr/bin/env python3
"""Derive supplemental phase summaries from strictly validated retained runs."""
import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import types

VERIFIER_SHA256 = "8fe9f4865ff3556bfe65bc45bb05a12d23beeda9f2ffd0264fe180cab9d3ac96"
COMPARISON_SCHEMA = "cupid.private-index-phases.comparison.v1"
ENVIRONMENT_SCHEMA = "cupid.private-index-phases.environment.v1"
CPP_KEYS = ("cpp_allocation_calls", "cpp_requested_bytes", "peak_live_requested_cpp_bytes",
            "own_cpp_bytes_live_at_return")
LIMITATIONS = [
    "Each case/variant/mode is one fresh replay process over the same retained signed bytes. These are not independent repeated trials.",
    "First and repeat refer to the first collection and immediate unchanged-state repeat at each checkpoint, including height one.",
    "Phase shares are ratios of summed observed native ticks. They are not means of per-call percentages, statistical estimates, latency bounds or speedup claims.",
    "Instrumentation, scheduling, filesystem state and unflushed operating-system caches remain in the observations. Probe overhead is reported separately and is never subtracted.",
    "C++ counters describe requested allocations in each measured call. SQLite heap and page-cache-overflow highwaters are process-global; per-connection cache values are endpoint samples.",
    "VFS extents are actual logical file lengths, with simultaneous totals. SQL page_count times page_size describes page-accounting extent and can differ from actual file length.",
    "Native tick accounting is exact. Each displayed nanosecond integer is floored independently from the recorded rational period; sums of floored components need not equal a floored whole call.",
    "Recorded state/report agreement and internal qualification do not constitute independent cryptographic review or production readiness.",
]


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(1024 * 1024), b""):
            result.update(block)
    return result.hexdigest()


def load_verifier(path):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == VERIFIER_SHA256, "supplemental verifier source differs from the reviewed version")
    module = types.ModuleType("private_index_phase_evidence")
    module.__file__ = str(path.resolve())
    exec(compile(data, str(path), "exec"), module.__dict__)
    return module


def observed(values):
    require(values and all(type(value) is int and value >= 0 for value in values), "expected nonempty integer observations")
    return {"samples": len(values), "minimum": min(values), "maximum": max(values),
            "sum_of_samples": sum(values), "final": values[-1]}


def rational(value):
    return {"numerator": value.numerator, "denominator": value.denominator}


def ns_floor(ticks, period):
    return ticks * period.numerator // period.denominator


def native_observed(values, period):
    return {"ticks": observed(values), "nanoseconds_floor_per_sample": observed([ns_floor(value, period) for value in values]),
            "exact_nanoseconds_of_sum": rational(sum(values) * period),
            "nanoseconds_floor_of_sum_ticks": ns_floor(sum(values), period)}


def share(numerator, denominator):
    require(0 <= numerator <= denominator, "invalid aggregate phase share")
    if denominator == 0:
        return None
    return rational(Fraction(numerator, denominator))


def native_totals(calls, period, phase_names):
    require(calls, "phase aggregate has no observations")
    timings = [call["phase_timing"] for call in calls]
    call_ticks = sum(value["call_ticks"] for value in timings)
    outside_ticks = sum(value["outside_collectors_ticks"] for value in timings)
    result = {"calls": len(calls), "whole_calls": native_observed([value["call_ticks"] for value in timings], period),
        "outside_collectors": native_observed([value["outside_collectors_ticks"] for value in timings], period),
        "outside_share_of_whole_call_ticks": share(outside_ticks, call_ticks), "collectors": {}}
    sum_phases = 0
    for name in ("owner", "metadata"):
        total = sum(value[name]["total_ticks"] for value in timings)
        entry = {"total": native_observed([value[name]["total_ticks"] for value in timings], period),
                 "share_of_whole_call_ticks": share(total, call_ticks), "phases": {}}
        for phase in phase_names:
            values = [value[name]["intervals_ticks"][phase] for value in timings]
            phase_sum = sum(values)
            sum_phases += phase_sum
            entry["phases"][phase] = {"duration": native_observed(values, period),
                "share_of_collector_ticks": share(phase_sum, total),
                "share_of_whole_call_ticks": share(phase_sum, call_ticks)}
        result["collectors"][name] = entry
    require(sum_phases + outside_ticks == call_ticks, "aggregate ten-phase and outside accounting differs")
    result["accounting"] = {"whole_call_ticks": call_ticks, "sum_of_all_ten_phase_ticks": sum_phases,
                            "outside_collectors_ticks": outside_ticks, "exact_equality": True}
    return result


def decomposition(timing, period):
    result = {"native_capture": timing, "whole_call_ns_floor": ns_floor(timing["call_ticks"], period),
        "outside_collectors_ns_floor": ns_floor(timing["outside_collectors_ticks"], period), "collectors": {}}
    for name in ("owner", "metadata"):
        span = timing[name]
        result["collectors"][name] = {"total_ns_floor": ns_floor(span["total_ticks"], period),
            "phase_ns_floor": {phase: ns_floor(ticks, period) for phase, ticks in span["intervals_ticks"].items()}}
    return result


def collection_calls(run):
    result, previous = [], None
    for row in run[1:-1]:
        value = row["collection"]
        if value is not None:
            require(previous is not None and row["phase"] in ("after", "repeat"), "invalid measured checkpoint")
            call = {"height": row["identity"]["height"], "invocation": "first" if row["phase"] == "after" else "repeat",
                "source_phase": row["phase"], "measurement": {key: child for key, child in value.items() if key != "phase_timing"},
                "indexes_before": previous["indexes"], "indexes_after": row["indexes"],
                "vfs_before": previous["vfs_current_logical_extents"], "vfs_after": row["vfs_current_logical_extents"],
                "process_lifetime_peak_rss_bytes_before": previous["process_lifetime_peak_rss_bytes"],
                "process_lifetime_peak_rss_bytes_after": row["process_lifetime_peak_rss_bytes"]}
            if "phase_timing" in value:
                call["phase_timing"] = value["phase_timing"]
            result.append(call)
        previous = row
    return result


def resource_summary(calls, base):
    values = [call["measurement"] for call in calls]
    result = {"cpp": {key: observed([value[key] for value in values]) for key in CPP_KEYS},
        "sqlite": {key: observed([value[key] for value in values]) for triple in base.SQLITE_COUNTERS for key in triple},
        "process_lifetime_peak_rss_bytes_after_call": observed([value["process_lifetime_peak_rss_bytes_after_call"] for value in values]),
        "vfs_logical_extents": {}, "connection_cache_bytes_after_samples": {}}
    for name in base.EXTENTS:
        result["vfs_logical_extents"][name] = {key: observed([value["vfs_logical_extents"][name][key] for value in values])
                                                for key in ("before_bytes", "after_bytes", "peak_bytes")}
    for name in ("owner", "metadata"):
        result["connection_cache_bytes_after_samples"][name] = observed([
            call["indexes_after"][name]["connection_cache_bytes_current"] for call in calls])
    return result


def replay_summary(run):
    return {"checkpoints": [{"height": row["identity"]["height"], "phase": row["phase"],
        "indexes": row["indexes"], "vfs_current_logical_extents": row["vfs_current_logical_extents"],
        "since_previous_checkpoint": row["since_previous_checkpoint"],
        "process_lifetime_peak_rss_bytes": row["process_lifetime_peak_rss_bytes"]} for row in run[1:-1]],
        "complete": run[-1]}


def start_context(row):
    names = ("compiler", "build_type", "sanitizers_enabled", "openssl", "sqlite", "network", "genesis",
             "coinbase_maturity", "halving_interval", "fee_atomic_units", "selected_coins_after_height_two",
             "interval", "limits", "vfs_observer", "measurement_limits")
    return {name: row[name] for name in names}


def retained_context(archive, base, benchmark_revision):
    result = {}
    measurement = archive / "measurement-run.json"
    require(measurement.is_file(), "retained measurement-run.json is required for environment provenance")
    value = base.parse_json(measurement.read_text(encoding="utf-8"), str(measurement))
    expected = {f"{variant}-vfs-self-check" for variant in ("control", "phases")} | {
        f"{case}-{variant}-{mode}" for case in (256, 1024) for variant in ("control", "phases") for mode in ("off", "collect")}
    require(type(value) is dict and value.get("schema") == "cupid.private-index-phase-measurement.v1" and
            value.get("status") == "passed" and value.get("benchmark_revision") == benchmark_revision,
            "retained measurement run did not pass at the qualified revision")
    commands = value.get("commands")
    require(type(commands) is list and len(commands) == 10 and all(type(item) is dict for item in commands) and
            {item.get("name") for item in commands} == expected and
            all(type(item.get("exit_code")) is int and item["exit_code"] == 0 for item in commands),
            "retained measurement command set is incomplete")
    result["measurement_run"] = {"path": "measurement-run.json", "sha256": digest(measurement), "record": value}
    result["qualification"] = {}
    for compiler in ("gcc", "clang"):
        directory = archive / "qualification" / compiler
        proof = directory / "build-identity.json"
        if not proof.is_file():
            continue
        record = base.parse_json(proof.read_text(encoding="utf-8"), str(proof))
        entry = {"build_identity_path": proof.relative_to(archive).as_posix(), "build_identity_sha256": digest(proof),
                 "configuration": record["configuration"], "tools": record["tools"], "limitations": record["limitations"]}
        cpu = directory / "cpu.txt"
        if cpu.is_file():
            entry["cpu_record"] = {"path": cpu.relative_to(archive).as_posix(), "sha256": digest(cpu),
                                   "text": cpu.read_text(encoding="utf-8")}
        result["qualification"][compiler] = entry
    return result


def derive(archive, verified, verifier, base, verifier_path):
    comparison = {"schema": COMPARISON_SCHEMA, "benchmark_revision": verifier.BENCHMARK_REVISION,
        "derivation_scope": {"initial_assembly_allowance": verified["incomplete_manifests_allowed"],
            "qualification_scope": verified["qualification_scope"], "external_artifact_checks": verified["external_artifact_checks"],
            "manifest_results_before_derivation": verified["manifest_results"],
            "final_publication_gate": "Refresh SHA256SUMS after derivation, then run the strict verifier with source/binary/dependency mappings."},
        "methodology": {"collection_interval_blocks": 64, "variants": ["control", "phases"],
            "modes": ["off", "collect"], "timing_adjustments": "none", "limitations": LIMITATIONS}, "cases": {}}
    environment = {"schema": ENVIRONMENT_SCHEMA, "benchmark_revision": verifier.BENCHMARK_REVISION,
        "scope": "Recorded producer and qualification context; this derivation performs no new host measurements.",
        "derivation_script_sha256": digest(Path(__file__)), "supplemental_verifier_sha256": digest(verifier_path),
        "base_verifier_sha256": verifier.BASE_SHA256, "processes": [], "probe_overhead_processes": [],
        "initial_assembly_allowance": verified["incomplete_manifests_allowed"], "limitations": LIMITATIONS}
    all_phase_calls, common_period = [], None
    for case, evidence in verified["cases"].items():
        entry = {"blocks": case, "input_sha256": evidence["source"]["sha256"], "input_bytes": evidence["source"]["bytes"],
            "frame_commitment": evidence["source"]["commitment"], "common_checkpoints": evidence["shared_checkpoints"],
            "final_identity": evidence["recorded"][0]["identity"], "variants": {}}
        for variant, runs in evidence["runs"].items():
            collected = runs["collect"]
            calls = collection_calls(collected)
            mode_result = {"off": replay_summary(runs["off"]), "collect": replay_summary(collected), "calls": calls, "groups": {}}
            entry["variants"][variant] = mode_result
            period = None
            if variant == "phases":
                clock = collected[0]["phase_timing"]
                period = Fraction(clock["clock_period_numerator"] * 1_000_000_000, clock["clock_period_denominator"])
                require(common_period is None or period == common_period, "native period differs across cases")
                common_period = period
                all_phase_calls.extend(calls)
            for label in ("first", "repeat"):
                group = [call for call in calls if call["invocation"] == label]
                require(len(group) == evidence["shared_checkpoints"], "first/repeat count differs from completed checkpoints")
                result = {"count": len(group), "heights": [call["height"] for call in group],
                    "whole_call_pause_ns": observed([call["measurement"]["combined_pause_ns"] for call in group]),
                    "resources": resource_summary(group, base), "final_height": group[-1]["height"],
                    "final_collection_reports": {name: group[-1]["measurement"][name] for name in ("owner", "metadata")}}
                if period is not None:
                    result["native_phases"] = native_totals(group, period, verifier.PHASES)
                    result["final_decomposition"] = decomposition(group[-1]["phase_timing"], period)
                mode_result["groups"][label] = result
            for mode, run in runs.items():
                label = f"{case}-{variant}-{mode}"
                environment["processes"].append({"run": label, "path": f"runs/{label}.jsonl",
                    "sha256": digest(archive / "runs" / f"{label}.jsonl"), "context": start_context(run[0])})
                if variant == "phases":
                    descriptor = run[0]["phase_timing"]
                    environment["probe_overhead_processes"].append({"run": label,
                        "clock": {key: value for key, value in descriptor.items() if key != "probe_overhead"},
                        "probe_overhead": descriptor["probe_overhead"]})
        comparison["cases"][str(case)] = entry
    require(len(all_phase_calls) == 44 and len(environment["probe_overhead_processes"]) == 4,
            "expected all 44 profiled calls and four profiling process descriptors")
    comparison["all_profiled_calls"] = native_totals(all_phase_calls, common_period, verifier.PHASES)
    comparison["native_clock"] = {"nanoseconds_per_tick": rational(common_period),
        "seconds_per_tick": rational(common_period / 1_000_000_000), "epoch": "unspecified",
        "cross_process_epoch_comparison": False}
    environment["native_clock"] = comparison["native_clock"]
    # This context is read only after verify_archive has accepted every retained run.
    environment["retained_context"] = retained_context(archive, base, verifier.BENCHMARK_REVISION)
    return comparison, environment


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--verifier", type=Path)
    parser.add_argument("--base-verifier", type=Path)
    parser.add_argument("--source-root", action="append", default=[], metavar="MANIFEST=ROOT")
    parser.add_argument("--binary-root", action="append", default=[], metavar="MANIFEST=ROOT")
    parser.add_argument("--check-dependencies", action="store_true")
    parser.add_argument("--allow-incomplete-manifests", action="store_true",
                        help="Use only for initial assembly; outputs retain this explicit limitation")
    args = parser.parse_args()
    archive = args.archive.resolve()
    outputs = [archive / name for name in ("comparison.json", "environment.json")]
    require(archive.is_dir() and all(not path.exists() for path in outputs), "archive must exist and both derived outputs must be absent")
    verifier_path = args.verifier or archive / "verify.py"
    verifier = load_verifier(verifier_path)
    base = verifier.load_base(args.base_verifier or archive / "base_verify.py")
    verified = verifier.verify_archive(archive, base_verifier=args.base_verifier,
        source_roots=args.source_root, binary_roots=args.binary_root,
        check_dependencies=args.check_dependencies, allow_incomplete_manifests=args.allow_incomplete_manifests)
    records = derive(archive, verified, verifier, base, verifier_path)
    encoded = [json.dumps(record, indent=2, sort_keys=True, allow_nan=False) + "\n" for record in records]
    for path, text in zip(outputs, encoded):
        with path.open("x", encoding="utf-8", newline="\n") as destination:
            destination.write(text)
    print(json.dumps({"comparison": str(outputs[0]), "environment": str(outputs[1]),
        "profiled_calls": records[0]["all_profiled_calls"]["calls"],
        "initial_assembly_allowance": verified["incomplete_manifests_allowed"],
        "publication_verification": "Refresh SHA256SUMS and rerun strict mapped verification."}, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise SystemExit(f"Phase derivation failed: {error}") from error
