#!/usr/bin/env python3
"""Verify supplemental collection phase evidence without executing a node."""
import argparse
import copy
import hashlib
import math
from pathlib import Path
import re
import struct
import sys
import types

BASE_SHA256 = "c3735e8e6e371acce170855b42b623cb545a5206e6f2115b1e37a28076448dd8"
BENCHMARK_REVISION = "79ae68aba52f55627a6b0408ea1fb8f3ff667e2b"
SOURCE_ARCHIVE = "docs/research/data/private-index-collection-2026-12-03"
SOURCE_ARCHIVE_REVISION = "c2c44c66c783cb6d52f8e47a6c6dd0e67d222e72"
SOURCE_BENCHMARK = "40916c19b984c8654da11f1278bba14a51fc35f1"
INPUTS = {
    256: ("c150d889a14aec36d8f9b7799d70081bc9724721ace9ab36978e188a8dc7286a", 2799082,
          "892a8afac994f5be390d19c147d101ea0a930c8fe152950b27cb55b8da55d85a"),
    1024: ("346fa27b05e4421aa97fb37143298a6639b58db3318cfcc440745b364c683e27", 11244010,
           "f276a21dba7d19eb6d7dc853e8b079000975f7578436591e217487cd5cd80f81"),
}
ZERO_EXIT_SHA256 = "9a271f2a916b0b6ee6cecb2426f0b3206ef074578be55d9bc94f6f3fe3ab86aa"
EMPTY_SHA256 = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
SCHEMA = "cupid.private-index-phases.v1"
PHASES = ("setup", "mark", "sweep", "rewalk", "finalization")
U64, I64_MIN, I64_MAX = (1 << 64) - 1, -(1 << 63), (1 << 63) - 1
VARIANTS, MODES = ("control", "phases"), ("off", "collect")
SAMPLE_SCOPE = ("Two empty collector scopes execute every source boundary. Capture construction "
                "and result validation are outside the timed interval.")
PHASE_LIMITS = [
    "Native ticks measure complete source phases, including C++ checks and source probes. They are not SQL-only trace intervals.",
    "The remaining call interval includes owning-store work outside both collector spans. The five phase intervals and collector totals do not replace the whole-call pause.",
    "Bounded empty-probe observations run before replay and are not a latency bound. Their measured cost is reported without subtracting it from collection.",
    "The dedicated profiling build changes instrumentation. Ordinary benchmark builds omit these probes and phase fields.",
]
REPORT_KEYS = {"roots_verified", "nodes_retained", "nodes_removed", "file_bytes_before",
               "file_bytes_after", "reusable_bytes_before", "reusable_bytes_after"}
INDEX_KEYS = {"nodes", "page_count", "page_size", "freelist_count", "logical_file_bytes",
              "reusable_bytes", "auto_vacuum", "main_cache_size_setting",
              "connection_cache_bytes_current", "connection_cache_writes_cumulative"}
VFS_DESCRIPTOR_KEYS = {"enabled", "underlying_name", "underlying_version", "max_tracked_files",
                       "max_path_bytes", "fixed_observer_bytes", "sqlite_counter_probe_verified",
                       "mapped_fetches_allowed", "named_delete_on_close_allowed"}
DESCRIPTOR_KEYS = {"schema", "enabled", "clock", "clock_is_steady", "clock_period_numerator",
                  "clock_period_denominator", "clock_epoch", "phase_names",
                  "boundaries_per_collector", "probe_overhead", "measurement_limits"}
RESULT_KEYS = {"schema", "enabled", "valid", "successful", "errors", "call_begin_tick",
              "call_end_tick", "call_ticks", "collector_ticks", "outside_collectors_ticks",
              "owner", "metadata"}
OVERHEAD_KEYS = {"warmup_samples", "measured_samples", "collectors_per_sample",
                 "complete_sample", "collector_spans", "outside_collectors",
                 "cpp_allocation_calls", "cpp_requested_bytes", "peak_live_requested_cpp_bytes",
                 "own_cpp_bytes_live_at_return", "subtracted_from_collection", "sample_scope"}
START_KEYS = {"schema", "kind", "mode", "blocks", "interval", "input_sha256", "input_bytes",
              "network", "genesis", "coinbase_maturity", "halving_interval", "fee_atomic_units",
              "selected_coins_after_height_two", "compiler", "build_type", "sanitizers_enabled",
              "openssl", "sqlite", "vfs_observer", "limits", "measurement_limits"}
CHECKPOINT_KEYS = {"schema", "kind", "mode", "phase", "input_sha256", "consumed_frame_commitment",
                   "identity", "expected_current_owner_nodes", "expected_current_metadata_nodes",
                   "indexes", "collection", "vfs_current_logical_extents",
                   "process_lifetime_peak_rss_bytes", "since_previous_checkpoint",
                   "independent_state_verified"}
COMPLETE_KEYS = {"schema", "kind", "mode", "input_sha256", "input_bytes", "frame_commitment",
                 "blocks", "checkpoints", "collections", "identity",
                 "process_lifetime_peak_rss_bytes", "independent_state_verified",
                 "reopened_state_verified"}
RECORDED_KEYS = {"schema", "kind", "blocks", "input_sha256", "input_bytes", "frame_commitment",
                 "identity", "independent_state_verified"}
COMMON_START_KEYS = ("interval", "compiler", "build_type", "sanitizers_enabled", "openssl",
                     "sqlite", "vfs_observer", "measurement_limits", "limits")
FINAL_CATALOGS = tuple(f"{compiler}-{family}-sha256.txt" for compiler in ("gcc", "clang")
                       for family in ("source", "binary", "dependency")) + ("source-archive-sha256.txt",)
IDENTITY_HELPER = "commands/check-phase-build-identity.py"
CORE_TARGETS = ("cupid_core", "cupid_core_phase_timing")
BENCH_TARGETS = ("private_index_collection_bench", "private_index_collection_phase_bench")
TARGET_FILENAMES = dict(zip(CORE_TARGETS + BENCH_TARGETS,
    ("libcupid_core.a", "libcupid_core_phase_timing.a") + BENCH_TARGETS))


class InvalidEvidence(ValueError):
    pass


def require(condition, reason):
    if not condition:
        raise InvalidEvidence(reason)


def fields(value, expected, context):
    require(type(value) is dict, f"{context}: expected an object")
    require(set(value) == set(expected),
            f"{context}: missing {sorted(set(expected) - set(value))}; unexpected {sorted(set(value) - set(expected))}")


def unsigned(value, context):
    require(type(value) is int and 0 <= value <= U64, f"{context}: expected uint64")
    return value


def signed(value, context):
    require(type(value) is int and I64_MIN <= value <= I64_MAX, f"{context}: expected int64")
    return value


def checked_sum(values, context):
    total = 0
    for value in values:
        total += unsigned(value, context)
        require(total <= U64, f"{context}: unsigned sum overflow")
    return total


def load_base(path):
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == BASE_SHA256, "base verifier source SHA-256 differs")
    module = types.ModuleType("private_index_collection_base")
    module.__file__ = str(path.resolve())
    # Execute the bytes just hashed, without consulting or writing a .pyc file.
    exec(compile(data, str(path), "exec"), module.__dict__)
    return module


def duration_range(value, samples, context):
    fields(value, {"minimum_ticks", "maximum_ticks", "total_ticks"}, context)
    low, high, total = (unsigned(value[key], context + "/" + key)
                        for key in ("minimum_ticks", "maximum_ticks", "total_ticks"))
    require(samples >= 2 and low <= high and
            low * (samples - 1) + high <= total <= high * (samples - 1) + low,
            f"{context}: extrema and sum cannot describe the declared sample count")
    return low, high, total


def descriptor(value, context):
    fields(value, DESCRIPTOR_KEYS, context)
    require(value["schema"] == SCHEMA and value["enabled"] is True and
            value["clock"] == "std::chrono::steady_clock" and value["clock_is_steady"] is True and
            value["clock_epoch"] == "unspecified", f"{context}: wrong instrumentation or clock")
    numerator = signed(value["clock_period_numerator"], context + "/period numerator")
    denominator = signed(value["clock_period_denominator"], context + "/period denominator")
    require(numerator > 0 and denominator > 0 and math.gcd(numerator, denominator) == 1,
            f"{context}: clock period must be a positive reduced ratio")
    require(value["phase_names"] == list(PHASES) and type(value["phase_names"]) is list and
            unsigned(value["boundaries_per_collector"], context) == 6,
            f"{context}: phase names or boundary count differ")
    require(value["measurement_limits"] == PHASE_LIMITS, f"{context}: phase measurement scope differs")
    overhead = value["probe_overhead"]
    fields(overhead, OVERHEAD_KEYS, context + "/overhead")
    for key, expected in (("warmup_samples", 32), ("measured_samples", 1024), ("collectors_per_sample", 2)):
        require(unsigned(overhead[key], context + "/" + key) == expected,
                f"{context}: probe sample plan differs")
    for key in ("cpp_allocation_calls", "cpp_requested_bytes", "peak_live_requested_cpp_bytes",
                "own_cpp_bytes_live_at_return"):
        require(unsigned(overhead[key], context + "/" + key) == 0,
                f"{context}: probe overhead allocated C++ storage")
    require(overhead["subtracted_from_collection"] is False and overhead["sample_scope"] == SAMPLE_SCOPE,
            f"{context}: probe timing was subtracted or its measured scope differs")
    complete, collectors, outside = (duration_range(overhead[key], 1024, context + "/" + key)
                                     for key in ("complete_sample", "collector_spans", "outside_collectors"))
    require(complete[2] == checked_sum((collectors[2], outside[2]), context + "/overhead total"),
            f"{context}: probe interval sums differ")
    require(collectors[0] + outside[0] <= complete[0] <=
            min(collectors[0] + outside[1], collectors[1] + outside[0]) and
            max(collectors[1] + outside[0], collectors[0] + outside[1]) <= complete[1] <=
            collectors[1] + outside[1],
            f"{context}: impossible probe interval extrema")
    fixed = {key: child for key, child in value.items() if key != "probe_overhead"}
    return (numerator, denominator), fixed


def phase_span(value, context):
    fields(value, {"status", "boundary_count", "boundaries", "intervals_ticks", "total_ticks"}, context)
    require(value["status"] == "succeeded" and unsigned(value["boundary_count"], context) == 6,
            f"{context}: collector did not complete all boundaries")
    points = value["boundaries"]
    require(type(points) is list and len(points) == 6, f"{context}: expected six boundary slots")
    for point in points:
        signed(point, context + "/boundary")
    require(all(left <= right for left, right in zip(points, points[1:])),
            f"{context}: boundaries run backward")
    fields(value["intervals_ticks"], PHASES, context + "/intervals")
    intervals = [unsigned(value["intervals_ticks"][phase], context + "/" + phase) for phase in PHASES]
    require(intervals == [right - left for left, right in zip(points, points[1:])],
            f"{context}: phase durations differ from boundaries")
    total = unsigned(value["total_ticks"], context + "/total")
    require(total == points[-1] - points[0] == checked_sum(intervals, context + "/phase sum"),
            f"{context}: collector total differs")
    return points, total


def phase_result(value, period, pause_ns, context):
    fields(value, RESULT_KEYS, context)
    require(value["schema"] == SCHEMA and value["enabled"] is True and
            value["valid"] is True and value["successful"] is True and
            unsigned(value["errors"], context + "/errors") == 0,
            f"{context}: recording is not a valid successful capture")
    begin = signed(value["call_begin_tick"], context + "/begin")
    end = signed(value["call_end_tick"], context + "/end")
    call = unsigned(value["call_ticks"], context + "/call")
    require(begin <= end and call == end - begin, f"{context}: call interval differs")
    owner, owner_total = phase_span(value["owner"], context + "/owner")
    metadata, metadata_total = phase_span(value["metadata"], context + "/metadata")
    require(begin <= owner[0] <= owner[-1] <= metadata[0] <= metadata[-1] <= end,
            f"{context}: collector order or call envelope differs")
    combined = checked_sum((owner_total, metadata_total), context + "/collector sum")
    require(unsigned(value["collector_ticks"], context) == combined and combined <= call and
            unsigned(value["outside_collectors_ticks"], context) == call - combined,
            f"{context}: collector spans and remaining call time differ")
    # Python integers preserve the exact product even when only the quotient fits.
    converted = (call * period[0] * 1_000_000_000) // period[1]
    require(converted <= U64 and unsigned(pause_ns, context + "/pause_ns") == converted,
            f"{context}: native tick conversion overflows or differs from whole-call nanoseconds")


def proof_structure(value, helper_sha256, helper_bytes, artifact_hashes, context):
    require(type(value) is dict and value.get("schema") == "cupid.private-index-phase-build-identity.v1" and
            value.get("status") == "passed" and "error" not in value, f"{context}: build identity proof did not pass")
    helper = value.get("helper")
    fields(helper, {"path", "bytes", "sha256"}, context + "/helper")
    require(type(helper["path"]) is str and helper["path"] and
            unsigned(helper["bytes"], context) == helper_bytes and helper["sha256"] == helper_sha256,
            f"{context}: proof is not bound to the retained helper bytes")
    checks = value.get("checks")
    require(type(checks) is list and checks, f"{context}: missing performed checks")
    for check in checks:
        fields(check, {"name", "passed"}, context + "/check")
        require(type(check["name"]) is str and check["name"] and check["passed"] is True,
                f"{context}: a retained check did not pass")
    required = {"ordinary and dedicated core translation-unit sets match exactly",
                "both benchmark targets compile the same single source"} | {
                f"{target} archive members match the complete observed object bytes" for target in CORE_TARGETS}
    require(required <= {check["name"] for check in checks}, f"{context}: missing strengthened object/input checks")
    counts = value.get("source_counts")
    fields(counts, CORE_TARGETS + BENCH_TARGETS, context + "/source counts")
    for name, count in counts.items():
        require(unsigned(count, context + "/" + name) > 0, f"{context}: missing target compilation entries")
    require(counts[CORE_TARGETS[0]] == counts[CORE_TARGETS[1]] and
            all(counts[name] == 1 for name in BENCH_TARGETS), f"{context}: target source counts differ")
    artifacts = value.get("artifacts")
    fields(artifacts, CORE_TARGETS + BENCH_TARGETS, context + "/artifacts")
    require(set(TARGET_FILENAMES.values()) <= set(artifact_hashes),
            f"{context}: binary catalog omits a required core or benchmark")
    for target, filename in TARGET_FILENAMES.items():
        artifact = artifacts[target]
        fields(artifact, {"path", "bytes", "sha256"}, context + "/artifact/" + target)
        require(type(artifact["path"]) is str and Path(artifact["path"]).name == filename and
                unsigned(artifact["bytes"], context) > 0 and
                type(artifact["sha256"]) is str and re.fullmatch(r"[0-9a-f]{64}", artifact["sha256"]) and
                artifact["sha256"] == artifact_hashes.get(filename),
                f"{context}: artifact does not match this compiler's retained binary catalog: {target}")
    bindings = value.get("archive_object_bindings")
    fields(bindings, CORE_TARGETS, context + "/archive bindings")
    require(all(type(bindings[name]) is list and len(bindings[name]) == counts[name] for name in CORE_TARGETS),
            f"{context}: archive binding counts differ")
    commands = value.get("commands")
    require(type(commands) is list and commands, f"{context}: no retained inspection commands")
    for command in commands:
        require(type(command) is dict and unsigned(command.get("exit_code"), context) == 0,
                f"{context}: inspection command did not exit successfully")
    return {"status": "passed", "checks": len(checks), "commands": len(commands),
            "helper_sha256": helper_sha256, "source_counts": counts}


def binary_catalog(path):
    result = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.fullmatch(r"([0-9a-fA-F]{64}) [ *](.+)", line)
        require(match is not None and match[2] not in result, f"{path}: malformed or duplicate binary catalog row")
        result[match[2]] = match[1].lower()
    require(result, f"{path}: empty binary catalog")
    return result


def archive_completeness(archive, base, allow_incomplete):
    required = FINAL_CATALOGS + (IDENTITY_HELPER,) + tuple(
        f"qualification/{compiler}/build-identity.json" for compiler in ("gcc", "clang"))
    missing = [name for name in required if not (archive / name).is_file()]
    require(allow_incomplete or not missing, f"final archive is missing required qualification evidence: {missing}")
    helper = archive / IDENTITY_HELPER
    proofs = {}
    for compiler in ("gcc", "clang"):
        path = archive / "qualification" / compiler / "build-identity.json"
        catalog = archive / f"{compiler}-binary-sha256.txt"
        if path.is_file() and helper.is_file() and catalog.is_file():
            value = base.parse_json(path.read_text(encoding="utf-8"), str(path))
            proofs[compiler] = proof_structure(value, base.hash_file(helper), helper.stat().st_size,
                                               binary_catalog(catalog), compiler)
    return {"required_files_present": not missing, "deferred_missing_files": missing,
            "build_identity_proofs": proofs}


class Verifier:
    def __init__(self, base):
        self.base = base
        self.identity_keys = set(base.HASH_FIELDS) | {"tip", "work", "height", "entry_count",
            "arrival_count", "active_count", "selected_coins", "selected_history"}
        self.collection_keys = {"owner", "metadata", "combined_pause_ns", "peak_live_requested_cpp_bytes",
            "cpp_allocation_calls", "cpp_requested_bytes", "own_cpp_bytes_live_at_return",
            "process_lifetime_peak_rss_bytes_after_call", "temp_file_peak_bytes",
            "journal_peak_bytes", "vfs_logical_extents"} | {key for triple in base.SQLITE_COUNTERS for key in triple}

    def identity_shape(self, value, context):
        fields(value, self.identity_keys, context)

    def row_shapes(self, run, profiling, context):
        require(type(run) is list and len(run) >= 3, f"{context}: missing replay rows")
        require(all(type(row) is dict for row in run) and run[0].get("kind") == "start" and
                run[-1].get("kind") == "complete" and
                all(row.get("kind") == "checkpoint" for row in run[1:-1]),
                f"{context}: expected start, checkpoint rows and one final completion")
        for row in run:
            require(type(row) is dict, f"{context}: row is not an object")
            kind = row.get("kind")
            expected = {"start": START_KEYS, "checkpoint": CHECKPOINT_KEYS, "complete": COMPLETE_KEYS}.get(kind)
            require(expected is not None, f"{context}: unexpected row kind")
            fields(row, expected | ({"phase_timing"} if profiling and kind == "start" else set()), context + "/" + kind)
            if kind == "start":
                for key in ("network", "blocks", "input_bytes", "interval", "coinbase_maturity",
                            "halving_interval", "fee_atomic_units", "selected_coins_after_height_two"):
                    unsigned(row[key], context + "/" + key)
                fields(row["vfs_observer"], VFS_DESCRIPTOR_KEYS, context + "/VFS descriptor")
                fields(row["limits"], {"max_blocks", "max_frame_bytes", "max_input_bytes"}, context + "/limits")
                for key, expected_limit in (("max_blocks", self.base.MAX_BLOCKS),
                        ("max_frame_bytes", self.base.MAX_FRAME_BYTES), ("max_input_bytes", self.base.MAX_INPUT_BYTES)):
                    require(unsigned(row["limits"][key], context) == expected_limit, f"{context}: fixture limits differ")
                require(type(row["measurement_limits"]) is list and row["measurement_limits"] and
                        all(type(item) is str and item for item in row["measurement_limits"]),
                        f"{context}: missing textual measurement scope")
                continue
            self.identity_shape(row["identity"], context + "/identity")
            if kind == "complete":
                for key in ("blocks", "input_bytes"):
                    unsigned(row[key], context + "/" + key)
                continue
            for key in ("expected_current_owner_nodes", "expected_current_metadata_nodes"):
                unsigned(row[key], context + "/" + key)
            fields(row["indexes"], {"owner", "metadata"}, context + "/indexes")
            for name in ("owner", "metadata"):
                fields(row["indexes"][name], INDEX_KEYS, context + "/" + name)
            fields(row["vfs_current_logical_extents"], self.base.EXTENTS, context + "/VFS current")
            growth = row["since_previous_checkpoint"]
            if growth is not None:
                fields(growth, {"owner", "metadata"}, context + "/growth")
                for value in growth.values():
                    fields(value, {"page_count_change", "freelist_count_change", "reusable_pages_decrease"}, context + "/growth")
                    signed(value["page_count_change"], context + "/growth/page_count_change")
                    signed(value["freelist_count_change"], context + "/growth/freelist_count_change")
                    unsigned(value["reusable_pages_decrease"], context + "/growth/reusable_pages_decrease")
            measured = row["collection"]
            if measured is None:
                continue
            fields(measured, self.collection_keys | ({"phase_timing"} if profiling else set()), context + "/collection")
            for name in ("owner", "metadata"):
                fields(measured[name], REPORT_KEYS, context + "/report/" + name)
            extents = measured["vfs_logical_extents"]
            fields(extents, set(self.base.EXTENTS) | {"observer_size_queries", "tracked_files_before",
                "tracked_files_after", "persisted_closed_files_before", "persisted_closed_files_after"}, context + "/VFS")
            for name in self.base.EXTENTS:
                fields(extents[name], {"before_bytes", "after_bytes", "peak_bytes"}, context + "/VFS/" + name)

    def variant(self, payload, recorded, runs, profiling, context):
        fields(runs, MODES, context)
        fixed_descriptors = []
        normalized = {}
        for mode in MODES:
            run = runs[mode]
            self.row_shapes(run, profiling, context + "/" + mode)
            if profiling:
                period, fixed = descriptor(run[0]["phase_timing"], context + "/" + mode)
                fixed_descriptors.append(fixed)
                previous_end = None
                for row in run[1:-1]:
                    if row["collection"] is not None:
                        timing = row["collection"]["phase_timing"]
                        phase_result(timing, period,
                                     row["collection"]["combined_pause_ns"], context + "/" + mode)
                        require(previous_end is None or timing["call_begin_tick"] >= previous_end,
                                f"{context}/{mode}: serial collection envelopes overlap or run backward")
                        previous_end = timing["call_end_tick"]
            normalized[mode] = copy.deepcopy(run)
            if profiling:
                normalized[mode][0].pop("phase_timing")
                for row in normalized[mode][1:-1]:
                    if row["collection"] is not None:
                        row["collection"].pop("phase_timing")
        if profiling:
            require(fixed_descriptors[0] == fixed_descriptors[1],
                    f"{context}: fixed phase descriptor differs between off and collect")
        return self.base.verify_case(payload, recorded, normalized["off"], normalized["collect"], require_observed=True)

    def bundle(self, payload, recorded, runs):
        fields(runs, VARIANTS, "variants")
        require(type(recorded) is list and len(recorded) == 1, "expected one copied recording result")
        fields(recorded[0], RECORDED_KEYS, "recorded")
        for key in ("blocks", "input_bytes"):
            unsigned(recorded[0][key], "recorded/" + key)
        self.identity_shape(recorded[0]["identity"], "recorded/identity")
        source, shared = self.variant(payload, recorded, runs["control"], False, "control")
        other, other_shared = self.variant(payload, recorded, runs["phases"], True, "phases")
        require(source == other and shared == other_shared, "control/profile fixture or checkpoint set differs")
        for mode in MODES:
            left, right = runs["control"][mode], runs["phases"][mode]
            for key in COMMON_START_KEYS:
                require(left[0][key] == right[0][key], f"{mode}: control/profile start context differs for {key}")
            require(len(left) == len(right), f"{mode}: control/profile row count differs")
            for old, new in zip(left[1:], right[1:]):
                require(old["kind"] == new["kind"] and old.get("phase") == new.get("phase") and
                        old["identity"] == new["identity"], f"{mode}: control/profile complete identity differs")
                if old["kind"] == "complete":
                    continue
                require(old["consumed_frame_commitment"] == new["consumed_frame_commitment"],
                        f"{mode}: control/profile consumed input differs")
                for name in ("owner", "metadata"):
                    require(all(old["indexes"][name][key] == new["indexes"][name][key]
                                for key in ("nodes", *self.base.INDEX_SETTINGS)),
                            f"{mode}: control/profile node counts or index settings differ")
                    if old["collection"] is not None:
                        require(old["collection"][name] == new["collection"][name],
                                f"{mode}: control/profile {name} collection reports differ")
        return source, shared

    def archive_context(self, runs):
        result = {}
        for variant in VARIANTS:
            for mode in MODES:
                start = runs[variant][mode][0]
                context = {key: start[key] for key in COMMON_START_KEYS}
                if variant == "phases":
                    context["phase_timing"] = descriptor(start["phase_timing"], "archive context")[1]
                result[variant, mode] = context
        return result

    def vfs_self_check(self, results):
        require(type(results) is list and len(results) == 1, "VFS self-check: expected one result")
        fields(results[0], {"schema", "kind", "overlap_peak_bytes", "closed_journal_bytes",
            "reset_baseline_bytes", "separate_maxima_sum_bytes", "simultaneous_peak_bytes",
            "unlink_recreate_peak_bytes", "size_hint_extent_bytes", "chunk_rounded_extent_bytes",
            "sql_persist_journal_bytes_after_close", "cpp_allocations_in_observed_raw_operations",
            "observation_failures_rejected_with_original_return_codes", "sqlite_heap_probe"}, "VFS self-check")
        fields(results[0]["sqlite_heap_probe"], {"before_bytes", "allocated_bytes", "after_free_bytes",
            "allocation_size_bytes"}, "VFS self-check/SQLite probe")
        self.base.verify_vfs_self_check(results)

    def provenance(self, archive, sources):
        path = archive / "fixture-manifest.json"
        manifest = self.base.parse_json(path.read_text(encoding="utf-8"), str(path))
        require(type(manifest) is dict and manifest.get("benchmark_revision") == BENCHMARK_REVISION and
                manifest.get("source_archive") == SOURCE_ARCHIVE and
                manifest.get("source_archive_git_revision") == SOURCE_ARCHIVE_REVISION and
                manifest.get("source_benchmark_revision") == SOURCE_BENCHMARK,
                "fixture manifest: copied recording provenance differs")
        require(type(manifest.get("fixtures")) is list, "fixture manifest: missing fixture rows")
        self.base.fixture_manifest(archive, sources)
        for case, source in sources.items():
            expected_input, expected_bytes, expected_record = INPUTS[case]
            require(source["sha256"] == expected_input and source["bytes"] == expected_bytes,
                    f"{case}: input is not the pinned original signed fixture")
            matches = [row for row in manifest["fixtures"] if type(row) is dict and row.get("blocks") == case]
            require(len(matches) == 1, f"{case}: missing or duplicate fixture provenance")
            row = matches[0]
            require(row.get("name") == f"{case}.bin" and row.get("record_path") == f"runs/{case}-record.jsonl" and
                    row.get("record_sha256") == expected_record and
                    self.base.hash_file(archive / row["record_path"]) == expected_record,
                    f"{case}: recording differs from its original retained bytes")
            compressed = archive / "fixtures" / f"{case}.bin.gz"
            self.base.hex_value(row.get("gzip_sha256"), 32, f"{case}/gzip SHA-256")
            require(compressed.is_file() and row["gzip_sha256"] == self.base.hash_file(compressed) and
                    unsigned(row.get("gzip_bytes"), f"{case}/gzip bytes") == compressed.stat().st_size,
                    f"{case}: compressed fixture digest or size differs")
            for suffix, expected in (("exit.txt", ZERO_EXIT_SHA256), ("stderr.txt", EMPTY_SHA256)):
                require(self.base.hash_file(archive / "runs" / f"{case}-record.{suffix}") == expected,
                        f"{case}: copied recording process evidence differs")


def synthetic_phase_case(verifier):
    """Independent timing numbers over the base verifier's non-consensus fixture."""
    base = verifier.base
    payload, recorded, off, collected = base.synthetic_case()
    endpoints = dict(zip(base.EXTENTS, (100, 20, 0, 1000, 120, 1120)))
    peaks = dict(zip(base.EXTENTS, (110, 50, 0, 1000, 130, 1130)))
    for run in (off, collected):
        run[0]["limits"] = {"max_blocks": base.MAX_BLOCKS, "max_frame_bytes": base.MAX_FRAME_BYTES,
                            "max_input_bytes": base.MAX_INPUT_BYTES}
        run[0]["vfs_observer"] = {"enabled": True, "underlying_name": "synthetic", "underlying_version": 3,
            "max_tracked_files": 256, "max_path_bytes": 4096, "fixed_observer_bytes": 1057192,
            "sqlite_counter_probe_verified": True, "mapped_fetches_allowed": False,
            "named_delete_on_close_allowed": False}
        for row in run[1:-1]:
            row["vfs_current_logical_extents"] = endpoints.copy()
            measured = row["collection"]
            if measured is None:
                continue
            measured["temp_file_peak_bytes"], measured["journal_peak_bytes"] = 110, 50
            measured["vfs_logical_extents"] = {name: {"before_bytes": endpoints[name],
                "after_bytes": endpoints[name], "peak_bytes": peaks[name]} for name in base.EXTENTS}
            measured["vfs_logical_extents"].update(observer_size_queries=4, tracked_files_before=3,
                tracked_files_after=3, persisted_closed_files_before=0, persisted_closed_files_after=0)
            for first, last, peak in base.SQLITE_COUNTERS:
                measured[first], measured[last], measured[peak] = 10, 20, 30
    # These literal extrema/sums describe a four-sample pattern repeated 256 times:
    # collector/outside pairs (80,20), (120,30), (90,35), (110,15).
    overhead = {"warmup_samples": 32, "measured_samples": 1024, "collectors_per_sample": 2,
        "complete_sample": {"minimum_ticks": 100, "maximum_ticks": 150, "total_ticks": 128000},
        "collector_spans": {"minimum_ticks": 80, "maximum_ticks": 120, "total_ticks": 102400},
        "outside_collectors": {"minimum_ticks": 15, "maximum_ticks": 35, "total_ticks": 25600},
        "cpp_allocation_calls": 0, "cpp_requested_bytes": 0, "peak_live_requested_cpp_bytes": 0,
        "own_cpp_bytes_live_at_return": 0, "subtracted_from_collection": False, "sample_scope": SAMPLE_SCOPE}
    description = {"schema": SCHEMA, "enabled": True, "clock": "std::chrono::steady_clock",
        "clock_is_steady": True, "clock_period_numerator": 1, "clock_period_denominator": 1_000_000_000,
        "clock_epoch": "unspecified", "phase_names": list(PHASES), "boundaries_per_collector": 6,
        "probe_overhead": overhead, "measurement_limits": PHASE_LIMITS.copy()}
    timing = {"schema": SCHEMA, "enabled": True, "valid": True, "successful": True, "errors": 0,
        "call_begin_tick": -55, "call_end_tick": 20, "call_ticks": 75,
        "collector_ticks": 60, "outside_collectors_ticks": 15,
        "owner": {"status": "succeeded", "boundary_count": 6, "boundaries": [-50, -50, -47, -40, -34, -25],
            "intervals_ticks": dict(zip(PHASES, (0, 3, 7, 6, 9))), "total_ticks": 25},
        "metadata": {"status": "succeeded", "boundary_count": 6, "boundaries": [-20, -17, -11, -2, 4, 15],
            "intervals_ticks": dict(zip(PHASES, (3, 6, 9, 6, 11))), "total_ticks": 35}}
    runs = {"control": {"off": off, "collect": collected},
            "phases": {"off": copy.deepcopy(off), "collect": copy.deepcopy(collected)}}
    for run in runs["phases"].values():
        run[0]["phase_timing"] = copy.deepcopy(description)
        offset = 0
        for row in run[1:-1]:
            if row["collection"] is not None:
                row["collection"]["phase_timing"] = copy.deepcopy(timing)
                measured = row["collection"]["phase_timing"]
                measured["call_begin_tick"] += offset
                measured["call_end_tick"] += offset
                for name in ("owner", "metadata"):
                    measured[name]["boundaries"] = [point + offset for point in measured[name]["boundaries"]]
                offset += 100
                row["collection"]["combined_pause_ns"] = 75
    return payload, recorded, runs


def self_test(verifier):
    base = verifier.base
    # Run the exact retained verifier's controls too; this does not read runtime evidence.
    base.self_test()
    original = synthetic_phase_case(verifier)
    verifier.bundle(*original)
    negative_count = 0

    def reject(label, operation):
        nonlocal negative_count
        try:
            operation()
        except (InvalidEvidence, base.InvalidEvidence):
            negative_count += 1
            return
        raise InvalidEvidence(f"self-test accepted {label}")

    def profile_result(value):
        return value[2]["phases"]["collect"][2]["collection"]["phase_timing"]

    def profile_descriptor(value):
        return value[2]["phases"]["collect"][0]["phase_timing"]

    desc = copy.deepcopy(profile_descriptor(original))
    description_mutations = [
        ("missing descriptor field", lambda v: v.pop("clock")),
        ("unexpected descriptor field", lambda v: v.update(extra=0)),
        ("wrong schema", lambda v: v.update(schema="other")),
        ("disabled profiling", lambda v: v.update(enabled=False)),
        ("numeric enabled flag", lambda v: v.update(enabled=1)),
        ("wrong clock", lambda v: v.update(clock="system_clock")),
        ("nonsteady clock", lambda v: v.update(clock_is_steady=False)),
        ("claimed absolute epoch", lambda v: v.update(clock_epoch="unix")),
        ("zero period numerator", lambda v: v.update(clock_period_numerator=0)),
        ("zero period denominator", lambda v: v.update(clock_period_denominator=0)),
        ("negative period", lambda v: v.update(clock_period_numerator=-1)),
        ("boolean period", lambda v: v.update(clock_period_numerator=True)),
        ("fractional period integer", lambda v: v.update(clock_period_denominator=1.5)),
        ("period beyond intmax", lambda v: v.update(clock_period_denominator=1 << 63)),
        ("unreduced period", lambda v: v.update(clock_period_numerator=2)),
        ("missing phase name", lambda v: v["phase_names"].pop()),
        ("duplicate phase name", lambda v: v["phase_names"].__setitem__(1, "setup")),
        ("reordered phases", lambda v: v["phase_names"].reverse()),
        ("boolean boundary count", lambda v: v.update(boundaries_per_collector=True)),
        ("wrong boundary count", lambda v: v.update(boundaries_per_collector=5)),
        ("changed phase scope", lambda v: v["measurement_limits"].append("different")),
        ("missing overhead field", lambda v: v["probe_overhead"].pop("sample_scope")),
        ("unexpected overhead field", lambda v: v["probe_overhead"].update(extra=0)),
        ("wrong warmup plan", lambda v: v["probe_overhead"].update(warmup_samples=0)),
        ("wrong sample count", lambda v: v["probe_overhead"].update(measured_samples=1023)),
        ("boolean sample count", lambda v: v["probe_overhead"].update(measured_samples=True)),
        ("wrong collector count", lambda v: v["probe_overhead"].update(collectors_per_sample=1)),
        ("subtracted probe cost", lambda v: v["probe_overhead"].update(subtracted_from_collection=True)),
        ("changed probe scope", lambda v: v["probe_overhead"].update(sample_scope="SQL trace")),
        ("invalid range extrema", lambda v: v["probe_overhead"]["complete_sample"].update(minimum_ticks=151)),
        ("impossible range sum", lambda v: v["probe_overhead"]["complete_sample"].update(total_ticks=1)),
        ("range sum outside uint64", lambda v: v["probe_overhead"]["complete_sample"].update(total_ticks=1 << 64)),
        ("unexpected range field", lambda v: v["probe_overhead"]["complete_sample"].update(extra=0)),
        ("inconsistent probe accounting", lambda v: v["probe_overhead"]["complete_sample"].update(total_ticks=128001)),
    ]
    for key in ("cpp_allocation_calls", "cpp_requested_bytes", "peak_live_requested_cpp_bytes", "own_cpp_bytes_live_at_return"):
        description_mutations.append(("probe allocated " + key, lambda v, key=key: v["probe_overhead"].update({key: 1})))
    description_mutations.append(("boolean zero allocation", lambda v: v["probe_overhead"].update(cpp_allocation_calls=False)))
    for label, mutate in description_mutations:
        value = copy.deepcopy(desc)
        mutate(value)
        reject(label, lambda value=value: descriptor(value, "synthetic descriptor"))
    huge = copy.deepcopy(desc)
    for key, total in (("complete_sample", U64), ("collector_spans", U64), ("outside_collectors", 1)):
        huge["probe_overhead"][key] = {"minimum_ticks": 0, "maximum_ticks": total, "total_ticks": total}
    reject("probe sum overflow", lambda: descriptor(huge, "synthetic overflow"))
    reject("unattained declared maximum", lambda: duration_range(
        {"minimum_ticks": 10, "maximum_ticks": 20, "total_ticks": 10240}, 1024, "unattained maximum"))
    reject("unattained declared minimum", lambda: duration_range(
        {"minimum_ticks": 10, "maximum_ticks": 20, "total_ticks": 20480}, 1024, "unattained minimum"))
    false_minimum = copy.deepcopy(desc)
    false_minimum["probe_overhead"]["complete_sample"]["minimum_ticks"] = 116
    reject("impossible combined minimum", lambda: descriptor(false_minimum, "combined minimum"))
    false_maximum = copy.deepcopy(desc)
    false_maximum["probe_overhead"]["complete_sample"]["maximum_ticks"] = 130
    reject("impossible combined maximum", lambda: descriptor(false_maximum, "combined maximum"))

    timing = copy.deepcopy(profile_result(original))
    timing_mutations = [
        ("missing result field", lambda v: v.pop("valid")),
        ("unexpected result field", lambda v: v.update(extra=0)),
        ("false validity", lambda v: v.update(valid=False)),
        ("false success", lambda v: v.update(successful=False)),
        ("numeric success flag", lambda v: v.update(successful=1)),
        ("recorded error", lambda v: v.update(errors=1)),
        ("boolean error count", lambda v: v.update(errors=False)),
        ("unsigned begin outside int64", lambda v: v.update(call_begin_tick=1 << 63)),
        ("begin below int64", lambda v: v.update(call_begin_tick=I64_MIN - 1)),
        ("boolean begin", lambda v: v.update(call_begin_tick=False)),
        ("wrong call duration", lambda v: v.update(call_ticks=74)),
        ("negative duration", lambda v: v.update(call_ticks=-1)),
        ("duration outside uint64", lambda v: v.update(call_ticks=1 << 64)),
        ("wrong collector sum", lambda v: v.update(collector_ticks=59)),
        ("wrong outside interval", lambda v: v.update(outside_collectors_ticks=14)),
        ("missing collector", lambda v: v.pop("metadata")),
        ("missing span field", lambda v: v["owner"].pop("status")),
        ("unexpected span field", lambda v: v["owner"].update(extra=0)),
        ("unwound span reported successful", lambda v: v["owner"].update(status="unwound")),
        ("missing boundary", lambda v: v["owner"]["boundaries"].pop()),
        ("duplicate boundary slot", lambda v: v["owner"]["boundaries"].append(-25)),
        ("wrong reached count", lambda v: v["owner"].update(boundary_count=5)),
        ("boundary is boolean", lambda v: v["owner"]["boundaries"].__setitem__(0, False)),
        ("boundary is float", lambda v: v["owner"]["boundaries"].__setitem__(0, -50.0)),
        ("boundary is string", lambda v: v["owner"]["boundaries"].__setitem__(0, "-50")),
        ("boundary outside int64", lambda v: v["owner"]["boundaries"].__setitem__(0, I64_MIN - 1)),
        ("backward boundary", lambda v: v["owner"]["boundaries"].__setitem__(2, -51)),
        ("wrong phase difference", lambda v: v["owner"]["intervals_ticks"].update(mark=4)),
        ("missing phase interval", lambda v: v["owner"]["intervals_ticks"].pop("mark")),
        ("unexpected phase interval", lambda v: v["owner"]["intervals_ticks"].update(extra=0)),
        ("boolean phase interval", lambda v: v["owner"]["intervals_ticks"].update(setup=False)),
        ("wrong collector total", lambda v: v["owner"].update(total_ticks=24)),
        ("overlapping collectors", lambda v: v["metadata"].update(boundaries=[point - 6 for point in v["metadata"]["boundaries"]])),
        ("reversed collectors", lambda v: v.update(owner=v["metadata"], metadata=v["owner"])),
    ]
    for label, mutate in timing_mutations:
        value = copy.deepcopy(timing)
        mutate(value)
        reject(label, lambda value=value: phase_result(value, (1, 1_000_000_000), 75, "synthetic result"))
    reject("wrong nanosecond conversion", lambda: phase_result(timing, (1, 1_000_000_000), 74, "conversion"))
    reject("boolean nanosecond count", lambda: phase_result(timing, (1, 1_000_000_000), True, "conversion"))
    reject("checked sum overflow", lambda: checked_sum((U64, 1), "synthetic sum"))

    # Negative epochs and an exactly zero setup interval above are valid. The
    # extreme case also proves that a huge intermediate product is not rejected.
    extreme = copy.deepcopy(timing)
    extreme.update(call_begin_tick=I64_MIN, call_end_tick=I64_MAX, call_ticks=U64,
                   collector_ticks=U64, outside_collectors_ticks=0)
    extreme["owner"].update(boundaries=[I64_MIN] * 5 + [I64_MAX],
                           intervals_ticks=dict(zip(PHASES, (0, 0, 0, 0, U64))), total_ticks=U64)
    extreme["metadata"].update(boundaries=[I64_MAX] * 6, intervals_ticks=dict.fromkeys(PHASES, 0), total_ticks=0)
    phase_result(extreme, (1, 3_000_000_000), U64 // 3, "representable huge quotient")
    reject("unrepresentable rational result", lambda: phase_result(extreme, (1, 1), U64, "scaling overflow"))
    phase_result(timing, (1, 3_000_000_000), 25, "rational conversion")
    reject("rounded-up rational conversion", lambda: phase_result(timing, (1, 7_000_000_000), 11, "floor conversion"))

    changed_overhead = copy.deepcopy(original)
    for span in ("complete_sample", "collector_spans", "outside_collectors"):
        value = changed_overhead[2]["phases"]["off"][0]["phase_timing"]["probe_overhead"][span]
        for key in value:
            value[key] *= 2
    verifier.bundle(*changed_overhead)
    require(verifier.archive_context(original[2]) == verifier.archive_context(changed_overhead[2]),
            "per-process probe observations must not change fixed context")
    equal_boundaries = copy.deepcopy(original)
    next_begin = -55
    for row in equal_boundaries[2]["phases"]["collect"][1:-1]:
        if row["collection"] is None:
            continue
        measured = row["collection"]["phase_timing"]
        offset = next_begin - measured["call_begin_tick"]
        measured["call_begin_tick"] += offset
        measured["call_end_tick"] += offset
        for name in ("owner", "metadata"):
            measured[name]["boundaries"] = [point + offset for point in measured[name]["boundaries"]]
        next_begin += 75
    verifier.bundle(*equal_boundaries)
    bundle_mutations = [
        ("missing profile descriptor", lambda v: v[2]["phases"]["off"][0].pop("phase_timing")),
        ("phase descriptor in control", lambda v: v[2]["control"]["off"][0].update(phase_timing=copy.deepcopy(desc))),
        ("phase result in control", lambda v: v[2]["control"]["collect"][2]["collection"].update(phase_timing=copy.deepcopy(timing))),
        ("phase result absent in profile", lambda v: v[2]["phases"]["collect"][2]["collection"].pop("phase_timing")),
        ("stale prior successful result", lambda v: v[2]["phases"]["collect"][3]["collection"].update(
            phase_timing=copy.deepcopy(v[2]["phases"]["collect"][2]["collection"]["phase_timing"]))),
        ("unexpected complete phase field", lambda v: v[2]["phases"]["collect"][-1].update(phase_timing={})),
        ("unexpected checkpoint phase field", lambda v: v[2]["phases"]["collect"][1].update(phase_timing={})),
        ("unexpected identity field", lambda v: v[2]["phases"]["collect"][1]["identity"].update(extra=0)),
        ("unexpected recorded field", lambda v: v[1][0].update(extra=0)),
        ("unexpected report field", lambda v: v[2]["phases"]["collect"][2]["collection"]["owner"].update(extra=0)),
        ("unexpected measurement field", lambda v: v[2]["phases"]["collect"][2]["collection"].update(extra=0)),
        ("missing complete", lambda v: v[2]["phases"]["collect"].pop()),
        ("start inside checkpoint stream", lambda v: v[2]["phases"]["collect"].insert(2, copy.deepcopy(v[2]["phases"]["collect"][0]))),
    ]
    for label, mutate in bundle_mutations:
        value = copy.deepcopy(original)
        mutate(value)
        reject(label, lambda value=value: verifier.bundle(*value))

    def all_starts(value, key, replacement):
        for variant in value[2].values():
            for run in variant.values():
                run[0][key] = replacement

    numeric_mutations = [
        ("boolean maturity in all variants", lambda v: all_starts(v, "coinbase_maturity", True)),
        ("float maturity in all variants", lambda v: all_starts(v, "coinbase_maturity", 1.0)),
        ("float block count in all variants", lambda v: all_starts(v, "blocks", 4.0)),
        ("float network in all variants", lambda v: all_starts(v, "network", float(v[2]["control"]["off"][0]["network"]))),
        ("float recorded byte count", lambda v: v[1][0].update(input_bytes=float(len(v[0])))),
        ("float complete block count", lambda v: v[2]["phases"]["off"][-1].update(blocks=4.0)),
        ("float expected owner nodes", lambda v: v[2]["phases"]["collect"][4].update(expected_current_owner_nodes=3.0)),
        ("boolean expected owner nodes", lambda v: v[2]["phases"]["collect"][1].update(expected_current_owner_nodes=True)),
        ("float growth page change", lambda v: v[2]["phases"]["off"][2]["since_previous_checkpoint"]["owner"].update(page_count_change=0.0)),
        ("boolean growth freelist change", lambda v: v[2]["phases"]["off"][2]["since_previous_checkpoint"]["owner"].update(freelist_count_change=False)),
        ("boolean reusable page count", lambda v: v[2]["phases"]["off"][2]["since_previous_checkpoint"]["owner"].update(reusable_pages_decrease=False)),
    ]
    for label, mutate in numeric_mutations:
        value = copy.deepcopy(original)
        mutate(value)
        reject(label, lambda value=value: verifier.bundle(*value))

    def different_identity(value):
        for run in value[2]["phases"].values():
            for row in run[1:-1]:
                if row["identity"]["height"] == 2:
                    row["identity"]["work"] = "02" * 64

    def different_reports(value):
        for run in value[2]["phases"].values():
            for row in run[1:-1]:
                row["indexes"]["owner"]["page_count"] += 1
                row["indexes"]["owner"]["logical_file_bytes"] += 4096
                if row["collection"] is not None:
                    for suffix in ("before", "after"):
                        row["collection"]["owner"]["file_bytes_" + suffix] += 4096

    def different_setting(value):
        for run in value[2]["phases"].values():
            for row in run[1:-1]:
                row["indexes"]["metadata"]["main_cache_size_setting"] = -2048

    def different_build(value):
        for run in value[2]["phases"].values():
            run[0]["compiler"] = "different compiler"

    for label, mutate in (("independently valid identity mismatch", different_identity),
                          ("independently valid report mismatch", different_reports),
                          ("independently valid cache mismatch", different_setting),
                          ("independently valid build mismatch", different_build)):
        value = copy.deepcopy(original)
        mutate(value)
        verifier.variant(value[0], value[1], value[2]["phases"], True, "valid changed profile")
        reject(label, lambda value=value: verifier.bundle(*value))

    changed_clock = copy.deepcopy(original)
    for run in changed_clock[2]["phases"].values():
        run[0]["phase_timing"]["clock_period_denominator"] = 3_000_000_000
        for row in run[1:-1]:
            if row["collection"] is not None:
                row["collection"]["combined_pause_ns"] = 25
    verifier.bundle(*changed_clock)
    reject("different fixed clock across fixtures", lambda: require(
        verifier.archive_context(original[2]) == verifier.archive_context(changed_clock[2]), "clock context differs"))
    reject("duplicate JSON boundary key", lambda: base.parse_json('{"boundaries":[],"boundaries":[]}', "duplicate"))
    reject("nonfinite JSON tick", lambda: base.parse_json('{"call_ticks":NaN}', "nonfinite"))
    proof = {"schema": "cupid.private-index-phase-build-identity.v1", "status": "passed",
        "helper": {"path": "/synthetic/helper.py", "bytes": 8, "sha256": "ab" * 32},
        "checks": [{"name": name, "passed": True} for name in (
            "ordinary and dedicated core translation-unit sets match exactly",
            "both benchmark targets compile the same single source",
            "cupid_core archive members match the complete observed object bytes",
            "cupid_core_phase_timing archive members match the complete observed object bytes")],
        "source_counts": dict.fromkeys(CORE_TARGETS + BENCH_TARGETS, 1),
        "artifacts": {target: {"path": "/synthetic/" + filename, "bytes": 12, "sha256": "cd" * 32}
                      for target, filename in TARGET_FILENAMES.items()},
        "archive_object_bindings": {name: [{}] for name in CORE_TARGETS},
        "commands": [{"exit_code": 0}]}
    catalog = dict.fromkeys(TARGET_FILENAMES.values(), "cd" * 32)
    proof_structure(proof, "ab" * 32, 8, catalog, "synthetic proof")
    proof_mutations = [
        ("failed proof", lambda v: v.update(status="failed")),
        ("proof error despite passed status", lambda v: v.update(error={})),
        ("proof helper digest mismatch", lambda v: v["helper"].update(sha256="00" * 32)),
        ("proof helper size mismatch", lambda v: v["helper"].update(bytes=7)),
        ("proof from another binary catalog", lambda v: v["artifacts"]["cupid_core"].update(sha256="00" * 32)),
        ("proof wrong artifact basename", lambda v: v["artifacts"]["cupid_core"].update(path="/synthetic/wrong.a")),
        ("proof without performed checks", lambda v: v.update(checks=[])),
        ("proof numeric true status", lambda v: v["checks"][0].update(passed=1)),
        ("proof missing archive-byte check", lambda v: v["checks"].pop()),
        ("proof missing archive bindings", lambda v: v["archive_object_bindings"]["cupid_core"].clear()),
        ("proof failed inspection command", lambda v: v["commands"][0].update(exit_code=1)),
        ("proof boolean command status", lambda v: v["commands"][0].update(exit_code=False)),
    ]
    for label, mutate in proof_mutations:
        value = copy.deepcopy(proof)
        mutate(value)
        reject(label, lambda value=value: proof_structure(value, "ab" * 32, 8, catalog, "synthetic proof"))
    reject("binary catalog omits a required artifact", lambda: proof_structure(
        proof, "ab" * 32, 8, {name: digest for name, digest in catalog.items() if name != "libcupid_core.a"},
        "incomplete binary catalog"))
    print(f"Supplemental self-test passed: valid independent timing cases and {negative_count} rejected negative controls.")


def verify_archive(archive, *, base_verifier=None, cases=(256, 1024), source_roots=(),
                   binary_roots=(), check_dependencies=False, allow_incomplete_manifests=False):
    """Return validated source/record/run objects after the same gate used by the CLI.

    ``result['cases'][height]['runs'][variant][mode]`` contains the original
    parsed rows, including phase fields. This function does not print or mutate
    the archive. An explicitly incomplete result is unsuitable for final claims.
    """
    archive = Path(archive).resolve()
    base = load_base(Path(base_verifier) if base_verifier is not None else archive / "base_verify.py")
    verifier = Verifier(base)
    require(archive.is_dir() and cases and len(set(cases)) == len(cases) and
            all(type(case) is int and case in INPUTS for case in cases),
            "expected a retained archive and distinct pinned cases")
    require(allow_incomplete_manifests or set(cases) == set(INPUTS),
            "final archive qualification requires both pinned cases; use explicit incomplete mode for a subset")
    require((archive / "fixture-manifest.json").is_file(), "fixture provenance manifest is required")
    if not allow_incomplete_manifests:
        require((archive / "SHA256SUMS").is_file(), "final archive requires SHA256SUMS")
        require(base.hash_file(archive / "base_verify.py") == BASE_SHA256, "final archive must retain the exact base verifier")
    scope = archive_completeness(archive, base, allow_incomplete_manifests)
    summaries = base.manifests(archive, source_roots, binary_roots, check_dependencies)
    vfs_results = {}
    for variant in VARIANTS:
        label = f"{variant}-vfs-self-check"
        base.process_status(archive, label)
        rows = base.rows(archive / "runs" / f"{label}.jsonl")
        verifier.vfs_self_check(rows)
        vfs_results[variant] = rows
    sources = {}
    verified = {}
    common_context = None
    for case in cases:
        path = archive / "fixtures" / f"{case}.bin.gz"
        require(path.is_file(), f"{case}: missing compressed signed fixture")
        payload = base.read_payload(path)
        raw = path.with_suffix("")
        if raw.exists():
            require(payload == base.read_payload(raw), f"{case}: compressed and raw fixture differ")
        base.process_status(archive, f"{case}-record")
        recorded = base.rows(archive / "runs" / f"{case}-record.jsonl")
        runs = {}
        for variant in VARIANTS:
            runs[variant] = {}
            for mode in MODES:
                label = f"{case}-{variant}-{mode}"
                base.process_status(archive, label)
                runs[variant][mode] = base.rows(archive / "runs" / f"{label}.jsonl")
        source, shared = verifier.bundle(payload, recorded, runs)
        context = verifier.archive_context(runs)
        require(common_context is None or context == common_context,
                f"{case}: fixed build, clock or observation context differs across fixtures")
        common_context = context
        require(source["blocks"] == case and all(runs[variant][mode][0]["interval"] == 64
                for variant in VARIANTS for mode in MODES), f"{case}: filename or collection interval differs")
        sources[case] = source
        verified[case] = {"source": source, "shared_checkpoints": shared, "recorded": recorded, "runs": runs}
    verifier.provenance(archive, sources)
    return {"cases": verified, "vfs_self_checks": vfs_results, "manifest_results": summaries,
            "qualification_scope": scope, "incomplete_manifests_allowed": allow_incomplete_manifests,
            "external_artifact_checks": {"source_roots": list(source_roots), "binary_roots": list(binary_roots),
                                         "dependencies_requested": check_dependencies}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", nargs="?", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--base-verifier", type=Path,
                        help="Use this exact frozen base source; normally ARCHIVE/base_verify.py")
    parser.add_argument("--cases", nargs="+", type=int, default=[256, 1024])
    parser.add_argument("--source-root", action="append", default=[], metavar="MANIFEST=ROOT")
    parser.add_argument("--binary-root", action="append", default=[], metavar="MANIFEST=ROOT")
    parser.add_argument("--check-dependencies", action="store_true")
    parser.add_argument("--allow-incomplete-manifests", action="store_true",
                        help="Permit an early archive without SHA256SUMS; provenance is still required")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test(Verifier(load_base(args.base_verifier or args.archive / "base_verify.py")))
        return
    result = verify_archive(args.archive, base_verifier=args.base_verifier, cases=args.cases,
        source_roots=args.source_root, binary_roots=args.binary_root,
        check_dependencies=args.check_dependencies, allow_incomplete_manifests=args.allow_incomplete_manifests)
    for case, value in result["cases"].items():
        print(f"{case} blocks: {value['shared_checkpoints']} common checkpoints; "
              "exact input, identities and reports; complete phase arithmetic.")
    for summary in result["manifest_results"]:
        print(summary)
    if not args.source_root or not args.binary_root or not args.check_dependencies:
        print("External source, binary or dependency artifacts are not all checked; supply each mapping/option to check them.")
    if args.allow_incomplete_manifests:
        print("Incomplete-manifest mode was explicitly enabled; this is not final archive qualification.")
    print("Supplemental verification passed. These checks do not independently execute consensus or signature verification.")


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, KeyError, TypeError, struct.error) as error:
        print(f"Supplemental verification failed: {error}", file=sys.stderr)
        sys.exit(1)
