#!/usr/bin/env python3
"""Check startup attribution on fresh copies of a retained signed fixture.

This finite check verifies observation boundaries, workspace identity and failure
handling. It is not a performance comparison. Commands, outputs and input clones
remain available after success or failure.
"""

import argparse
import copy
from fractions import Fraction
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import traceback


# Reuse the current source tree's bounded fixture and SQLite parsers. Retain both
# sources with every run; provenance copies and archived code are never executed.
COMMON_PATH = Path(__file__).resolve().with_name("check-metadata-shadow-bench.py")
SPEC = importlib.util.spec_from_file_location("cupid_startup_fixture_checks", COMMON_PATH)
if SPEC is None or SPEC.loader is None:
    raise RuntimeError("cannot load the current fixture checker")
common = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(common)
require, save, sha256 = common.require, common.save, common.sha256

PHASES = ["primary_checks", "history_verification", "root_authority_build", "metadata_records",
          "metadata_active", "selected_state", "owner_build", "load_other"]
WORKSPACES = ["root_authority", "metadata", "owner"]
FULL_ANCHOR, HALF_ANCHOR = "benchmark-full-anchor.txt", "benchmark-half-anchor.txt"


def signed(value):
    return type(value) is int and -(1 << 63) <= value < 1 << 63


def fixture_suffix(directory, anchor_choice):
    """Recompute the fixture anchor and payload totals without running Node."""
    connection = common.closed_connection(directory)
    try:
        metadata = dict(connection.execute("SELECT key,value FROM metadata"))
        records = connection.execute(
            "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival").fetchall()
        roots = dict(connection.execute("SELECT block_id,root FROM branch_roots"))
    finally:
        connection.close()
    count = 0
    if anchor_choice != "none":
        path = directory / (HALF_ANCHOR if anchor_choice == "half" else FULL_ANCHOR)
        token = path.read_text(encoding="ascii")
        require(len(token) <= 128 and token.count(":") == 1, "invalid retained benchmark anchor")
        count_text, digest = token.split(":")
        require(count_text.isascii() and count_text.isdigit() and len(digest) == 96,
                "retained anchor encoding differs")
        count = int(count_text)
        require(0 < count <= len(records) and token == common.anchor(metadata, records[:count], roots),
                "retained benchmark anchor does not bind its complete prefix")
        expected = len(records) if anchor_choice == "full" else 2 + (len(records) - 2 + 1) // 2
        require(count == expected, "anchor selects the wrong fixture prefix")
    suffix = records[count:]
    return {"anchored_blocks": count, "block_records": len(suffix), "branch_roots_verified": len(suffix),
            "body_bytes": sum(len(row[2]) for row in suffix), "undo_bytes": sum(len(row[5]) for row in suffix),
            "largest_record_payload_bytes": max((len(row[2]) + len(row[5]) for row in suffix), default=0)}


def check_timing(value, constructor, disk_selected):
    require(value["status"] == "succeeded" and value["constructor_returned"] is True and
            type(value["errors"]) is int and value["errors"] == 0, "startup timing did not succeed")
    stamps = [value[key] for key in ("call_begin", "load_begin", "load_end", "call_end")]
    require(all(signed(stamp) for stamp in stamps) and stamps == sorted(stamps), "startup envelopes are not nested")
    require(value["call_begin"] == constructor["begin"] and value["call_end"] == constructor["end"],
            "startup recorder does not use the measured constructor envelope")
    for key in ("call_ticks", "load_ticks", "phase_ticks", "outside_load_ticks", "maximum_depth", "event_count"):
        require(common.unsigned(value[key]), f"invalid startup timing counter: {key}")
    require(value["call_ticks"] == value["call_end"] - value["call_begin"] == constructor["ticks"] and
            value["load_ticks"] == value["load_end"] - value["load_begin"] and
            value["outside_load_ticks"] + value["load_ticks"] == value["call_ticks"],
            "constructor and load intervals do not reconcile")
    phases = value["phases"]
    require(type(phases) is list and [phase["name"] for phase in phases] == PHASES,
            "startup phase names, order or cardinality differs")
    for phase in phases:
        require(set(phase) == {"name", "exclusive_ticks", "inclusive_ticks", "calls", "unwound_calls"} and
                all(common.unsigned(phase[key]) for key in ("exclusive_ticks", "inclusive_ticks", "calls", "unwound_calls")),
                "invalid phase observation")
        require(phase["inclusive_ticks"] >= phase["exclusive_ticks"] and phase["unwound_calls"] == 0,
                "phase span or unwind accounting differs")
        if phase["name"] == "owner_build" and not disk_selected:
            require(phase["calls"] == phase["exclusive_ticks"] == phase["inclusive_ticks"] == 0,
                    "resident restoration built an owner workspace")
        else:
            require(phase["calls"] > 0, "a required startup phase was not observed")
    require(phases[-1]["calls"] == 1 and phases[-1]["inclusive_ticks"] == value["load_ticks"],
            "load envelope count or inclusive span differs")
    require(value["event_count"] == 2 * sum(phase["calls"] for phase in phases),
            "successful phase invocations do not reconcile with entry and exit events")
    require(sum(phase["exclusive_ticks"] for phase in phases) == value["phase_ticks"] == value["load_ticks"],
            "exclusive startup phases do not exactly partition the load envelope")
    require((3 if disk_selected else 2) <= value["maximum_depth"] <= 16,
            "startup nesting exceeds its fixed stack or misses expected nesting")


def check_workspaces(values, catalog, disk_selected):
    expected = WORKSPACES if disk_selected else WORKSPACES[:2]
    require(type(values) is list and [item["role"] for item in values] == expected,
            "private workspace roles differ from the selected-state representation")
    for item in values:
        require(all(common.unsigned(value) for key, value in item.items() if key not in ("role", "cache_size_setting")) and
                type(item["cache_size_setting"]) is int and item["cache_size_setting"] == -1024,
                "workspace counters or requested cache setting differ")
        require(item["page_count"] > 0 and item["page_size"] > 0 and item["freelist_count"] <= item["page_count"] and
                item["logical_allocated_bytes"] == item["page_count"] * item["page_size"] and
                item["logical_reusable_bytes"] == item["freelist_count"] * item["page_size"],
                "workspace logical page accounting does not reconcile")
        require(item["connection_cache_writes_cumulative"] == item["connection_cache_writes_after_diagnostics"],
                "workspace diagnostics changed pager-write accounting")
        require(item["rows"] > 0, "fixture unexpectedly produced an empty workspace")
    require(values[0]["rows"] == catalog["records"], "root authority omitted a stored arrival")


def check_report(report, directory, catalog, selected, anchor, profiled, observed, workload=None):
    require(report["benchmark"] == "block_body_residency_v1" and report["mode"] == "startup-open" and
            report["allocation_observation"] is False and report["state_checks_passed"] is True,
            "startup benchmark mode, allocation instrumentation or state validation differs")
    common.check_fixture(report, directory, catalog, workload)
    common.check_phases(report, ["cached_constructor" if anchor == "none" else "anchored_constructor", "close_node"], False)
    expected = {**fixture_suffix(directory, anchor), "tip": catalog["tip"], "selected_coins": catalog["coins"],
                "selected_transaction_ids": catalog["history"]}
    storage = report["startup_storage_report"]
    require({key: value for key, value in storage.items() if key != "limits"} == expected and
            all(type(storage[key]) is type(value) for key, value in expected.items()),
            "startup verification scope differs from the requested prefix and suffix")
    attribution = report["startup_attribution"]
    require(attribution["selected_state"] == selected and attribution["anchor"] == anchor and
            attribution["probes_compiled"] is profiled, "startup attribution settings differ")
    constructor = attribution["constructor"]
    require(constructor["clock"] == "steady_clock" and signed(constructor["begin"]) and signed(constructor["end"]) and
            constructor["begin"] <= constructor["end"] and common.unsigned(constructor["ticks"]) and
            constructor["ticks"] == constructor["end"] - constructor["begin"], "invalid constructor timing")
    numerator, denominator = constructor["period_numerator"], constructor["period_denominator"]
    require(common.unsigned(numerator) and numerator > 0 and common.unsigned(denominator) and denominator > 0,
            "invalid startup clock period")
    milliseconds = float(Fraction(constructor["ticks"] * numerator * 1000, denominator))
    require(abs(milliseconds - report["phases"][0]["milliseconds"]) <= 0.000501,
            "native constructor ticks differ from rounded milliseconds")
    if profiled:
        require(attribution["workspace_lifetimes_closed"] is True, "captured workspace lifetime escaped Node cleanup")
        check_timing(attribution["timing"], constructor, selected == "disk-selected")
        check_workspaces(attribution["workspaces"], catalog, selected == "disk-selected")
    else:
        require(attribution["timing"] is None and attribution["workspaces"] is None and
                attribution["workspace_lifetimes_closed"] is None, "ordinary core reported compiled-out probes")
    if observed:
        observation = report["startup_observation"]
        require(observation["primary_connections"] == observation["ordered_scans_started"] ==
                observation["ordered_statement_ends"] == 1 and observation["observer_errors"] == 0 and
                observation["queries_pinned_to_read_transaction"] is True and
                observation["ordered_scan_active_at_return"] is False,
                "primary SQL observation did not complete normally")
    else:
        require("startup_observation" not in report, "untraced sample unexpectedly registered primary SQL observation")
    require("metadata_shadow" not in report, "startup attribution unexpectedly entered metadata shadow mode")


def check_retained_controls(source, directory, catalog, output):
    """Reject changed observations using an actual successful disk-selected report."""
    output.mkdir()
    original_hash = sha256(source)
    base = common.read_json(source)
    timing = ("startup_attribution", "timing")
    controls = [
        ("unmodified", None, None, None),
        ("depth-exceeds-capacity", (*timing, "maximum_depth"), 17, "startup nesting exceeds its fixed stack"),
        ("load-inclusive-span", (*timing, "phases", 7, "inclusive_ticks"),
         base["startup_attribution"]["timing"]["load_ticks"] + 1, "load envelope count or inclusive span differs"),
        ("exclusive-partition", (*timing, "phase_ticks"),
         base["startup_attribution"]["timing"]["phase_ticks"] + 1, "exclusive startup phases do not exactly partition"),
        ("constructor-failed", (*timing, "constructor_returned"), False, "startup timing did not succeed"),
        ("workspace-still-live", ("startup_attribution", "workspace_lifetimes_closed"), False,
         "captured workspace lifetime escaped Node cleanup"),
        ("constructor-residual", (*timing, "outside_load_ticks"),
         base["startup_attribution"]["timing"]["outside_load_ticks"] + 1, "constructor and load intervals do not reconcile"),
        ("entry-exit-events", (*timing, "event_count"),
         base["startup_attribution"]["timing"]["event_count"] + 1, "successful phase invocations do not reconcile"),
        ("missing-root-row", ("startup_attribution", "workspaces", 0, "rows"), catalog["records"] - 1,
         "root authority omitted a stored arrival"),
        ("diagnostic-write", ("startup_attribution", "workspaces", 0, "connection_cache_writes_after_diagnostics"),
         base["startup_attribution"]["workspaces"][0]["connection_cache_writes_cumulative"] + 1,
         "workspace diagnostics changed pager-write accounting"),
        ("missing-owner-role", ("startup_attribution", "workspaces"),
         base["startup_attribution"]["workspaces"][:2], "private workspace roles differ"),
    ]
    results = []
    for name, path, replacement, expected_error in controls:
        report = copy.deepcopy(base)
        if path is not None:
            field = report
            for key in path[:-1]:
                field = field[key]
            field[path[-1]] = replacement
        input_path = output / (name + ".json")
        save(input_path, report)
        observed_error = None
        try:
            check_report(common.read_json(input_path), directory, catalog, "disk-selected", "none", True, True)
        except ValueError as error:
            observed_error = str(error)
        result = {"name": name, "input": input_path.name, "sha256": sha256(input_path),
                  "expected_error_substring": expected_error, "observed_error": observed_error,
                  "passed": observed_error is None if expected_error is None else
                            observed_error is not None and expected_error in observed_error}
        results.append(result)
        save(output / (name + "-result.json"), result)
        require(result["passed"], f"retained observation control failed: {name}")
    require(sha256(source) == original_hash and common.database_catalog(directory) == catalog,
            "retained observation controls changed their source report or fixture")
    summary = {"source": str(source), "source_sha256": original_hash, "fixture_directory": str(directory),
               "status": "passed", "positive_controls": 1, "expected_rejections": 10, "controls": results,
               "limits": ["Mutations affect retained JSON observations only; no additional Node processes run.",
                          "These checks exercise the Python evidence parser, not storage corruption or consensus validation."]}
    save(output / "summary.json", summary)
    return summary


class Smoke:
    def __init__(self, args):
        self.args = args
        self.output = Path(tempfile.mkdtemp(prefix="cupid-startup-")) if args.output is None else args.output.resolve()
        if args.output is not None:
            self.output.mkdir(mode=0o700, parents=False, exist_ok=False)
        self.output = self.output.resolve()
        info = self.output.stat()
        require(info.st_uid == os.geteuid() and info.st_mode & 0o022 == 0,
                "startup check output must be owned by this user and not writable by others")
        for name in ("commands", "fixtures", "clones", "clone-inputs", "provenance"):
            (self.output / name).mkdir()
        self.commands, self.pairs = [], []
        self.binaries = {}
        for name in ("ordinary", "profiled"):
            path = getattr(args, name).resolve(strict=True)
            require(path.is_file() and os.access(path, os.X_OK), f"benchmark is not executable: {path}")
            self.binaries[name] = {"path": str(path), "sha256": sha256(path), "bytes": path.stat().st_size}
        self.sources = {}
        for path in (Path(__file__).resolve(), COMMON_PATH, COMMON_PATH.parent.parent / "benchmarks" / "block_body_bench.cpp"):
            self.sources[str(path)] = sha256(path)
            shutil.copy2(path, self.output / "provenance" / path.name)
        self.cpp_hash = self.sources[str(COMMON_PATH.parent.parent / "benchmarks" / "block_body_bench.cpp")]
        save(self.output / "invocation.json", {"schema": "cupid.startup-attribution-check.v1", "binaries": self.binaries,
             "sources": self.sources, "output": str(self.output), "timeout_seconds": args.timeout_seconds,
             "limits": ["Finite observation checks only; timing values are not performance thresholds.",
                        "The fixture is private, signed regtest history with selected and inactive branches.",
                        "Node validates consensus; Python reconciles retained bytes, logical rows and observation arithmetic.",
                        "The current source-tree helper is imported; retained provenance copies are never executed."]})

    def invoke(self, label, executable, directory, selected=None, anchor=None, observed=True,
               mode="startup-open", extra=(), rejection=None):
        binary = self.binaries[executable]
        require(sha256(Path(binary["path"])) == binary["sha256"], "benchmark changed before invocation")
        run = self.output / "commands" / f"{len(self.commands) + 1:04d}-{label}"
        run.mkdir()
        command = [binary["path"], "--mode", mode, "--directory", str(directory),
                   "--source-revision", "startup-attribution-check", "--source-sha256", self.cpp_hash]
        if selected is not None:
            command += ["--selected-state", selected]
        if anchor is not None:
            command += ["--startup-anchor", anchor]
        if mode != "prepare-authenticated":
            command += ["--observe-startup", "1" if observed else "0"]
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
            require((run / "stdout.json").stat().st_size == 0 and
                    rejection in (run / "stderr.txt").read_text(encoding="utf-8"),
                    f"rejection did not reach its intended failure: {label}")
            return None
        require((run / "stderr.txt").stat().st_size == 0, f"successful command wrote stderr: {label}")
        result = common.read_json(run / "stdout.json")
        require(result["benchmark_source_sha256"] == self.cpp_hash and
                result["source_revision"] == "startup-attribution-check", "benchmark provenance labels differ")
        return result

    def clone(self, label):
        directory = self.output / "clones" / label
        shutil.copytree(self.fixture, directory)
        require(common.tree_files(directory) == self.inventory, "clone differs from the frozen signed input")
        save(self.output / "clone-inputs" / (label + ".json"),
             {"source": str(self.fixture), "clone": str(directory), "files": self.inventory})
        return directory

    def success(self, label, executable, selected, anchor, observed=True, directory=None):
        directory = directory or self.clone(label)
        require(common.database_catalog(directory) == self.catalog, "input clone logical rows differ")
        report = self.invoke(label, executable, directory, selected, anchor, observed)
        check_report(report, directory, self.catalog, selected, anchor, executable == "profiled", observed)
        require(common.database_catalog(directory) == self.catalog, "startup changed primary logical rows")
        require(report["checkpointed_database_bytes"] == (directory / "chainstate.sqlite").stat().st_size,
                "reported closed database extent differs")
        return report

    def run(self):
        self.fixture = self.output / "fixtures" / "signed"
        prepared = self.invoke("prepare", "ordinary", self.fixture, mode="prepare-authenticated",
            extra=["--blocks", "8", "--spends", "2", "--grow-state", "1", "--inactive-branches", "2", "--inactive-depth", "2"])
        self.catalog, self.inventory = common.database_catalog(self.fixture), common.tree_files(self.fixture)
        common.check_report(prepared, self.fixture, self.catalog, "prepare-authenticated", None, False)
        save(self.output / "fixture.json", {"directory": str(self.fixture), "catalog": self.catalog, "files": self.inventory})
        control_source = control_directory = None
        for selected in ("resident", "disk-selected"):
            for anchor in ("none", "half", "full"):
                reports = {}
                for executable in ("ordinary", "profiled"):
                    label = f"{selected}-{anchor}-{executable}"
                    reports[executable] = self.success(label, executable, selected, anchor)
                    if selected == "disk-selected" and anchor == "none" and executable == "profiled":
                        control_source = self.output / self.commands[-1]["directory"] / "stdout.json"
                        control_directory = self.output / "clones" / label
                for key in ("fixture", "startup_storage_report", "startup_observation"):
                    require(reports["ordinary"][key] == reports["profiled"][key],
                            "profiling changed fixture, verification or primary-query observations")
                self.pairs.append({"selected_state": selected, "anchor": anchor, "primary_observed": True})
        for selected, anchor in (("resident", "none"), ("disk-selected", "half")):
            for executable in ("ordinary", "profiled"):
                self.success(f"untraced-{selected}-{executable}", executable, selected, anchor, False)
            self.pairs.append({"selected_state": selected, "anchor": anchor, "primary_observed": False})

        require(control_source is not None and control_directory is not None, "actual profiling report was not retained")
        controls = check_retained_controls(control_source, control_directory, self.catalog, self.output / "controls")

        option_cases = [
            ("missing-selected", None, "none", "startup-open", (), "startup-open requires"),
            ("missing-anchor", "resident", None, "startup-open", (), "startup-open requires"),
            ("invalid-selected", "invalid", "none", "startup-open", (), "invalid shadow selected-state choice"),
            ("invalid-anchor", "resident", "invalid", "startup-open", (), "invalid startup anchor choice"),
            ("duplicate-anchor", "resident", "none", "startup-open", ("--startup-anchor", "half"), "duplicate benchmark option"),
            ("misplaced-anchor", None, "none", "open", (), "--startup-anchor requires startup-open"),
            ("shape-option", "resident", "none", "startup-open", ("--blocks", "8"), "shape options are only valid"),
            ("artifact-option", "resident", "none", "startup-open", ("--shadow-file", "unused.bin"), "artifact options require"),
        ]
        for executable in ("ordinary", "profiled"):
            directory = self.clone("options-" + executable)
            for label, selected, anchor, mode, extra, error in option_cases:
                self.invoke(label + "-" + executable, executable, directory, selected, anchor,
                            mode=mode, extra=extra, rejection=error)
                require(common.tree_files(directory) == self.inventory, "option rejection changed its input clone")
            self.success("options-reopen-" + executable, executable, "resident", "none", directory=directory)
            directory = self.clone("wrong-anchor-" + executable)
            path = directory / FULL_ANCHOR
            original = path.read_bytes()
            changed = original[:-1] + (b"0" if original[-1:] != b"0" else b"1")
            path.write_bytes(changed)
            save(self.output / ("anchor-mutation-" + executable + ".json"),
                 {"path": str(path), "before_hex": original.hex(), "after_hex": changed.hex(),
                  "reason": "Change only the supplied local anchor digest on a disposable clone."})
            self.invoke("wrong-anchor-" + executable, executable, directory, "disk-selected", "full",
                        rejection="local restart anchor does not match the stored history prefix")
            require(path.read_bytes() == changed and common.database_catalog(directory) == self.catalog,
                    "failed anchor verification changed its input")
            path.write_bytes(original)
            self.success("anchor-reopen-" + executable, executable, "disk-selected", "full", directory=directory)

        require(len(self.commands) == 39 and sum(row["returncode"] == 1 for row in self.commands) == 18,
                "finite startup observation coverage differs")
        require(common.tree_files(self.fixture) == self.inventory, "frozen signed fixture changed")
        for binary in self.binaries.values():
            require(sha256(Path(binary["path"])) == binary["sha256"], "benchmark executable changed")
        for path, digest in self.sources.items():
            require(sha256(Path(path)) == digest and sha256(self.output / "provenance" / Path(path).name) == digest,
                    "checker or benchmark source changed")
        summary = {"schema": "cupid.startup-attribution-check.v1", "status": "passed", "output": str(self.output),
                   "commands": self.commands, "successful_commands": 21, "expected_rejections": 18,
                   "normal_reopens_after_rejection": 4, "matched_pairs": self.pairs,
                   "retained_observation_controls": {key: value for key, value in controls.items() if key != "controls"}}
        save(self.output / "summary.json", summary)
        print(json.dumps({key: value for key, value in summary.items() if key != "commands"}, sort_keys=True))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ordinary", type=Path, required=True)
    parser.add_argument("--profile", dest="profiled", type=Path, required=True)
    parser.add_argument("--output", type=Path, help="new retained directory; default is a fresh system temporary directory")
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
        print(f"startup attribution check: {error}", file=sys.stderr)
        sys.exit(1)
