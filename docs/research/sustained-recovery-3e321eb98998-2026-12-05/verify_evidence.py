#!/usr/bin/env python3
"""Inspect published closed evidence. This never runs a node or verifies a signature."""
import argparse
from collections import Counter, defaultdict
from datetime import datetime
import gzip
import io
from pathlib import Path
import statistics
import tarfile

from publication_common import (
    BINARIES, CONTROLS, CRITERIA, EPOCH, HISTORICAL_FAILURE, PACKAGE_SHA256,
    SOURCE, SPEC_SHA256, SUBJECTS, TREE, encoded, finite, parse_json, regular,
    relative, require, require_closed_binding, sha, source_references,
)


class Publication:
    def __init__(self, root):
        self.root = root.resolve()
        checksums = {}
        for line in regular(self.root, "SHA256SUMS").read_text(encoding="ascii").splitlines():
            digest, name = line.split("  ", 1)
            require(name not in checksums and sha(regular(self.root, name).read_bytes()) == digest,
                    "published checksum differs: " + name)
            checksums[name] = digest
        observed = set()
        for path in self.root.rglob("*"):
            require(not path.is_symlink(), "symlink in publication")
            if path.is_file() and path != self.root / "SHA256SUMS" and "__pycache__" not in path.parts:
                observed.add(path.relative_to(self.root).as_posix())
        require(observed == set(checksums), "published inventory differs")
        require(regular(self.root, ".gitattributes").read_bytes() == b"* -text\n" and
                ".gitattributes" in checksums, "byte-preserving Git attributes are missing")
        self.manifest_count = len(checksums)
        self.provenance = parse_json(regular(self.root, "provenance.json").read_bytes())
        self.binding = parse_json(regular(self.root, "closed-inputs.json").read_bytes())
        require_closed_binding(self.binding)
        require(self.provenance["candidate"] == SOURCE and
                sha(regular(self.root, "closed-inputs.json").read_bytes()) ==
                self.provenance["closed_binding_public_sha256"], "closed public binding differs")
        self.records = list(self.provenance["files"])
        self.streams = {}
        archive_info = self.provenance["command_archive"]
        members = parse_json(self.decoded(archive_info["members"]))
        require(len(members) == archive_info["member_count"], "stream member count differs")
        expected = {item["storage"]["member"]: item for item in members}
        require(len(expected) == len(members), "duplicate stream member")
        with tarfile.open(fileobj=io.BytesIO(self.decoded(archive_info["archive"])), mode="r:") as archive:
            entries = archive.getmembers()
            require(len(entries) == len(expected) and {entry.name for entry in entries} == set(expected),
                    "stream archive inventory differs")
            require(sum(entry.size for entry in entries) <= 512 * 1024 * 1024,
                    "stream archive exceeds the inspection bound")
            for entry in entries:
                require(entry.isfile() and len(relative(entry.name).parts) == 1 and
                        entry.mode == 0o644 and entry.mtime == entry.uid == entry.gid == 0 and
                        not entry.uname and not entry.gname, "unsafe/noncanonical stream member")
                self.streams[entry.name] = archive.extractfile(entry).read()
        self.records.extend(members)
        self.index = {}
        for row in self.records:
            require(row["source"] not in self.index, "duplicate original source")
            relative(row["source"])
            value = self.payload(row)
            require(len(value) == row["normalized_bytes"] and sha(value) == row["normalized_sha256"],
                    "decoded provenance differs: " + row["source"])
            if not row["replacements"]:
                require(row["original_sha256"] == row["normalized_sha256"] and
                        row["original_bytes"] == row["normalized_bytes"], "unchanged bytes differ")
            self.index[row["source"]] = row
        for row in self.provenance["external_inputs"]:
            require(row["source"] not in self.index and row["reason"] == "package binary excluded",
                    "unexpected excluded input")
            self.index[row["source"]] = row

    def decoded(self, storage):
        value = regular(self.root, storage["path"]).read_bytes()
        return gzip.decompress(value) if storage["encoding"] in ("gzip", "tar-gzip") else value

    def payload(self, row):
        storage = row["storage"]
        return self.streams[storage["member"]] if "member" in storage else self.decoded(storage)

    def read(self, source):
        row = self.index[source]
        require("storage" in row, "excluded binary cannot be read from publication")
        return self.payload(row)

    def json(self, source):
        return parse_json(self.read(source))

    def original(self, source):
        row = self.index[source]
        return {"bytes": row["original_bytes"], "sha256": row["original_sha256"]}


def span(value):
    return (datetime.fromisoformat(value["finished_utc"]) -
            datetime.fromisoformat(value["started_utc"])).total_seconds()


def verify(root):
    publication = Publication(root)
    binding = publication.binding
    sources = {name: row["source"] for name, row in binding["records"].items()}
    for row in binding["records"].values():
        require(publication.original(row["source"]) ==
                {key: row[key] for key in ("bytes", "sha256")}, "closed receipt binding differs")
    result, outer, summary, catalog = (
        publication.json(sources[key]) for key in ("result", "supervision", "summary", "catalog"))
    require(summary["raw_evidence_reconciled"] and not summary["findings"],
            "author's closed evidence reconciliation is unresolved")
    require(result["candidate"] == result["implementation"] == outer["candidate"] ==
            summary["candidate"] == SOURCE, "candidate identity differs")
    require(result["execution_spec_sha256"] == outer["execution_spec_sha256"] ==
            summary["execution_spec_sha256"] == SPEC_SHA256, "execution-spec identity differs")
    require(result["configuration"] == "corrected-attested-release-funded-a-to-b" and
            result["build_configuration"] == "Release" and result["binaries"] == BINARIES and
            result["criteria"] == summary["criteria"] == CRITERIA, "configuration or criteria differ")
    require(result["previous_release"] == HISTORICAL_FAILURE, "historical failed outcome was replaced")
    require(binding["reviewed_outcome"] == {
        "completed": result["completed"], "inner_passed": result["passed"],
        "supervisor_passed": outer["passed"], "failures": result["failures"]},
        "reviewed outcome differs")
    require(result["failures"] == summary["diagnostic_failures"] and
            result["passed"] == (bool(result["completed"]) and not result["failures"]),
            "inner failure accounting differs")
    require(summary["inner_passed"] == result["passed"] and
            summary["supervisor_passed"] == outer["passed"], "summary outcomes differ")
    require(outer["passed"] == (outer["returncode"] == 0 and not outer["timed_out"] and
            not outer["leftover_process_group"] and outer["elapsed_seconds"] <= 2700),
            "supervisor outcome differs")
    run = binding["run_relative"]
    run_source = lambda name: run + "/" + name
    require(sources["result"] == run_source("result.json"), "run/result selection differs")
    expected_catalog = {}
    for row in catalog["files"]:
        name = relative(row["path"]).as_posix()
        require(name not in expected_catalog, "duplicate original catalog entry")
        expected_catalog[name] = {"bytes": row["bytes"], "sha256": row["sha256"]}
        require(publication.original(run_source(name)) == expected_catalog[name],
                "original catalog coverage differs: " + name)
    require({source[len(run)+1:] for source in publication.index if source.startswith(run+"/")} ==
            set(expected_catalog), "unaccounted original run file")
    require(summary["evidence_file_count"] == len(expected_catalog) and
            summary["evidence_catalog_sha256"] == binding["records"]["catalog"]["sha256"],
            "catalog summary binding differs")
    require(summary["result_identity"] == publication.original(sources["result"]) and
            summary["supervisor_identity"] == publication.original(sources["supervision"]),
            "summary outcome digests differ")
    spec = publication.json(run_source("execution-spec.json"))
    require(publication.original(run_source("execution-spec.json"))["sha256"] == SPEC_SHA256 and
            spec["candidate"]["source_revision"] == SOURCE and
            spec["candidate"]["source_tree"] == TREE and
            spec["candidate"]["source_date_epoch"] == EPOCH and spec["binaries"] == BINARIES and
            spec["controls"] == CONTROLS and
            spec["artifacts"]["package_archive"]["sha256"] == PACKAGE_SHA256, "frozen input differs")
    for name, expected in CONTROLS.items():
        require(publication.original(run_source(name))["sha256"] == expected,
                "executed control differs: " + name)
    require(result["harness_sha256"] == outer["harness_sha256"] ==
            CONTROLS["qualify_extended_recovery.py"] and
            result["plan_sha256"] == outer["plan_sha256"] == CONTROLS["PLAN.md"],
            "result control attribution differs")
    for ref in source_references(spec):
        marker = "/release-evidence-20261205/"
        require(ref["path"].count(marker) == 1, "unknown frozen reference root")
        source = ref["path"].split(marker, 1)[1]
        require(publication.original(source) == {key: ref[key] for key in ("bytes", "sha256")},
                "frozen reference is unbound: " + source)

    candidate = "candidate-3e321eb98998/"
    initial_source = publication.json(candidate + "candidate-source.initial.json")
    corrected_source = publication.json(candidate + "candidate-source.json")
    epoch_correction = publication.json(candidate + "candidate-epoch-correction.json")
    require(publication.original(candidate + "candidate-source.initial.json")["sha256"] ==
            epoch_correction["initial_sha256"] and
            publication.original(candidate + "candidate-source.json")["sha256"] ==
            epoch_correction["corrected_file_sha256"] and
            initial_source["source_revision"] == corrected_source["source_revision"] == SOURCE and
            initial_source["source_tree"] == corrected_source["source_tree"] == TREE and
            initial_source["source_date_epoch"] == epoch_correction["initial_epoch"] == 1796551493 and
            corrected_source["source_date_epoch"] == epoch_correction["corrected_epoch"] == EPOCH and
            epoch_correction["source_revision_unchanged"] is True and
            epoch_correction["package_workflows_use_git_epoch_independently"] is True and
            int(datetime.fromisoformat(epoch_correction["raw_github_committer_date"]).timestamp()) == EPOCH,
            "pre-freeze candidate epoch correction binding differs")
    corrected_fields = dict(corrected_source)
    corrected_fields.pop("epoch_source")
    corrected_fields["source_date_epoch"] = initial_source["source_date_epoch"]
    require(corrected_fields == initial_source, "candidate correction altered other source fields")
    hosted = publication.json(candidate + "exact-source-checks.json")
    require(hosted["source_revision"] == SOURCE and hosted["source_tree"] == TREE and
            hosted["source_date_epoch"] == EPOCH and hosted["applicable_jobs_passed"] == 14 and
            {name: int(row["run_id"]) for name, row in hosted["runs"].items()} ==
            {"core": 47611299687, "windows": 47611299667, "macos": 47611299727,
             "node": 47611337325, "wallet": 47611340253}, "hosted candidate attribution differs")
    for receipt_name in ("verified-packages.json", "retained-bundle-verification.json"):
        receipt = publication.json(candidate + receipt_name)
        subjects = receipt["subjects"]
        require(receipt["source_revision"] == SOURCE and receipt["source_ref"] == "refs/heads/main" and
                receipt["deny_self_hosted_runners"] is True and len(subjects) == 4 and
                {row["file"]: row["sha256"] for row in subjects} == SUBJECTS,
                "four-package receipt differs")
        for row in subjects:
            workflow = "testnet-wallet-packages.yml" if row["file"].endswith(".deb") else "testnet-packages.yml"
            require(row["signer_workflow"] == "cupidthecat/cupidcoin/.github/workflows/" + workflow,
                    "signer workflow differs")
            if "bundle" in row:
                bundle_source = candidate + "attestations/" + row["bundle"]
                bundle = publication.read(bundle_source)
                require(sha(bundle) == row["bundle_sha256"] ==
                        publication.original(bundle_source)["sha256"], "signed bundle bytes changed")

    records = [parse_json(line) for line in publication.read(run_source("events.jsonl")).splitlines() if line]
    by = defaultdict(list)
    for row in records:
        require(finite(row["t"]), "invalid monotonic event time")
        datetime.fromisoformat(row["utc"])
        by[row["kind"]].append(row)
    require({kind: len(rows) for kind, rows in by.items()} == summary["event_counts"],
            "raw event counts differ")
    commands, starts, stops = by["command_end"], by["command_start"], by["service_stop"]
    require(len(commands) == summary["command_completions"] and
            [row for row in commands if row["returncode"]] == summary["failed_commands"],
            "command failures or counts differ")
    require(stops == summary["service_stops"], "service-stop evidence differs")
    require(Counter(row["label"] for row in starts) ==
            Counter(row["label"] for row in by["command_spawn"]) ==
            Counter(row["label"] for row in commands), "closed command lifecycle is incomplete")
    stream_names = {row["label"] + suffix for row in commands + stops for suffix in (".stdout", ".stderr")}
    require(stream_names == set(publication.streams), "command/service stream coverage differs")
    probes, samples = by["probe"], by["resource"]
    probe_failures = [row for row in probes if row["error"] is not None or row["seconds"] > 2]
    runtime_kinds = {"trial_failure", "watchdog_failure", "monitor_failure", "command_timeout",
                     "command_cancelled", "offer_transport_failure", "process_memory_limit",
                     "process_memory_unresolved"}
    runtime_failures = [row for row in records if row["kind"] in runtime_kinds]
    require(runtime_failures == summary["runtime_error_events"], "runtime failures differ")
    signed = [{key: value for key, value in row.items() if key not in ("t", "utc", "kind")}
              for row in by["signed_batch"]]
    require(signed == result["signed_batches"] and len(signed) == summary["signed_batches"] and
            all(row["confirmed"]["status"] == "confirmed" for row in signed),
            "signed payment records differ")
    active = [row for row in signed if "-growth-" in row["label"]]
    require(len(active) == summary["active_payment_count"] and
            dict(Counter(row["label"].split("-growth-")[0] for row in active)) ==
            summary["growth_payments_by_cycle"], "active payment accounting differs")
    live, trees = by["live_state_verified"], by["retained_trees_verified"]
    growth_intervals = []
    dangerous = {"restore-branch", "restore-branch-peer", "prune-history",
                 "prune-branch-state", "collect-branch-garbage", "--reindex", "reindex"}
    for cycle in result["cycles"]:
        number, label = cycle["cycle"], "cycle-" + str(cycle["cycle"])
        require(number in (1, 2, 3) and cycle["cutoff"] == (2700, 3981, 5261)[number-1],
                "cycle retention cutoff differs")
        proof = [row for row in live if row["cycle"] == label]
        collectors = [row for row in trees if row["cycle"] == label]
        window = [row for row in by["active_window_complete"] if row["cycle"] == label]
        window_start = [row for row in by["active_window_start"] if row["cycle"] == label]
        ended = [row for row in stops if row["label"] in (label, label + "-reference")]
        begun = [row for row in by["service_start"] if row["label"] == label]
        require(len(proof) == len(collectors) == len(window) == len(window_start) == len(begun) == 1 and
                len(ended) == 2, "cycle lifecycle coverage differs")
        require(proof[0]["checks"] == cycle["live_state_before_stop"] and
                window_start[0]["t"] < proof[0]["t"] < window[0]["t"] <
                min(row["t"] for row in ended) <= max(row["t"] for row in ended) <
                collectors[0]["t"], "live proof moved after shutdown or maintenance")
        require(collectors[0]["authenticated_collection"] ==
                cycle["trees_before_next_maintenance"]["authenticated_collection"] and
                collectors[0]["materialized_nodes"] ==
                cycle["trees_before_next_maintenance"]["materialized_nodes"],
                "tree collector proof differs")
        require(not any(begun[0]["t"] <= row["t"] <= max(item["t"] for item in ended) and
                        set(row["argv"]) & dangerous for row in starts),
                "offline maintenance occurred during a measured service interval")
        require(window[0]["seconds"] == cycle["active_seconds"] and
                300 <= cycle["active_seconds"] <= 450 and
                len(cycle["growth_batches"]) == 20 and
                cycle["reopened"]["height"] == 3001 + number * 1280,
                "completed active window differs from the frozen workload")
        require([row["batch"] for row in cycle["growth_batches"]] == list(range(1, 21)),
                "growth batch sequence differs")
        for growth in cycle["growth_batches"]:
            growth_label = label + "-growth-" + str(growth["batch"])
            convergence = [row for row in by["converged"] if row["phase"] == growth_label]
            signed_growth = [row for row in signed if row["label"] == growth_label]
            require(len(convergence) == len(signed_growth) == 1 and
                    convergence[0]["info"] == growth["after"] and
                    signed_growth[0]["after"]["tip"] == growth["after"]["tip"] and
                    signed_growth[0]["after"]["tip_height"] == growth["after"]["tip_height"] and
                    signed_growth[0]["blocks"] == 64,
                    "raw growth completion/signing/result reconciliation differs")
            elapsed = convergence[0]["t"] - growth["started_t"]
            require(finite(elapsed) and elapsed >= 0, "invalid recorded growth interval")
            growth_intervals.append({"label": growth_label, "recorded_seconds": elapsed})
            if result["passed"]:
                require(elapsed <= CRITERIA["batch_convergence_seconds"],
                        "pass ignored the frozen batch-convergence bound")
        matching = [row for row in probes if row["cycle"] == label]
        observed_failures = [row for row in matching if row["error"] is not None or row["seconds"] > 2]
        probe_key = lambda row: (row["t"], row["probe"], row["started"])
        require(sorted(observed_failures, key=probe_key) ==
                sorted(cycle["probe_failures"], key=probe_key), "per-cycle failed probes were lost")
        for kind in ("rpc", "headers"):
            chosen = [row for row in matching if row["probe"] == kind]
            require(len(chosen) == cycle["probe_counts"][kind] and
                    max(row["seconds"] for row in chosen) == cycle["max_probe_seconds"][kind],
                    "probe distribution differs")
            for phase in cycle["required_phases"]:
                require(any(row["phase"] == phase for row in chosen), "required probe phase missing")
        resource = [row for row in samples if row["cycle"] == label]
        require(len(resource) == cycle["resource_samples"] and
                max(row["VmHWM"] for row in resource) == cycle["peak_rss_bytes"] and
                max(row["source"]["VmHWM"] for row in resource if row["source"]) ==
                cycle["source_peak_rss_bytes"], "cycle resource accounting differs")
        require(max(row["named_directory_bytes"] for row in resource) ==
                cycle["peak_named_directory_bytes"] and
                max(row["open_unlinked_regular_bytes"] for row in resource) ==
                cycle["peak_open_unlinked_regular_bytes"] and
                max(b["t"] - a["t"] for a, b in zip(resource, resource[1:])) ==
                cycle["max_sampling_gap_seconds"], "sampled storage or gap accounting differs")
        steady = [row for row in resource if row["phase"].startswith("steady-")]
        require(steady, "steady resource observations are missing")
        quarter = max(1, len(steady) // 4)
        for key, group in (("steady_first_quarter", steady[:quarter]),
                           ("steady_last_quarter", steady[-quarter:])):
            require(cycle[key] == {
                "samples": len(group), "first_t": group[0]["t"], "last_t": group[-1]["t"],
                "median_rss_bytes": statistics.median(row["VmRSS"] for row in group),
                "max_rss_bytes": max(row["VmRSS"] for row in group),
                "first_io": group[0]["io"], "last_io": group[-1]["io"]},
                "steady-quarter resource evidence differs")
        for phase in cycle["required_phases"]:
            require(any(row["phase"] == phase for row in resource), "required sampled phase missing")
        repairs = [row for row in by["cold_repair_complete"] if row["cycle"] == label]
        expected_parents = (2175, 2303, (2431, 3000, 4281)[number-1])
        require(tuple(row["parent_height"] for row in repairs) == expected_parents,
                "omitted-parent repair coverage differs")
        for repair in repairs:
            count = repair["parent_height"] % 128
            require(repair["replies"][0] == "rejected" and repair["replies"][-1] == "accepted" and
                    repair["before"]["tip"] == repair["after"]["tip"] and
                    repair["after"]["blocks"] == repair["before"]["blocks"] + 1 and
                    repair["body_retrieval"]["count"] == count ==
                    repair["before"]["omitted_trees"] - repair["after"]["omitted_trees"] and
                    repair["seconds"] <= 180, "repair state/body/deadline proof differs")
    reindex = [row for row in starts if "--reindex" in row["argv"] or "reindex" in row["argv"]]
    if "final" in result:
        final = result["final"]
        require(len(reindex) == 1 and live and trees and
                reindex[0]["t"] > max(row["t"] for row in live + trees),
                "full reindex preceded a live or retained-tree proof")
        archives = [publication.read(run_source(name)) for name in
                    ("final-reference.archive", "final-recovered.archive")]
        require(archives[0] == archives[1] and sha(archives[0]) ==
                final["reference_archive_sha256"] == final["restored_archive_sha256"] and
                final["reference_anchor"] == final["restored_anchor"],
                "final archives or restart anchors differ")
    if result["completed"]:
        require(result["preparation_complete"] and len(result["cycles"]) == 3 and
                len(active) == 60 and len(by["cold_repair_complete"]) == 9 and
                len(by["active_window_complete"]) == 3 and "final" in result and
                result["active_seconds"] == sum(row["active_seconds"] for row in result["cycles"]) and
                result["final"]["verified"]["height"] == 6841 and
                result["final"]["receiver_counts"]["blocks"] == 7360,
                "completed result lacks the frozen workload")
        require(result["fixture"]["common_height"] == 2490 and
                result["fixture"]["disconnect"] == 510 and result["fixture"]["connect"] == 511,
                "initial winning reorganization shape differs")
        initial = by["initial_recovery_complete"]
        require(len(initial) == 1 and initial[0]["tip"]["tip_height"] == 3001 and
                initial[0]["after"]["blocks"] == 3511 and initial[0]["seconds"] <= 300 and
                initial[0]["body_retrieval"]["count"] == 468 and
                initial[0]["body_retrieval"]["signed_blocks"] == 30,
                "initial winning/body-recovery workload differs")
        for repair in initial + by["cold_repair_complete"]:
            proof = repair["body_retrieval"]
            bodies = proof["records"]
            require(len(bodies) == proof["count"] and
                    sum(row["transactions"] > 1 for row in bodies) == proof["signed_blocks"] and
                    sum(row["bytes"] for row in bodies) == proof["bytes"] and
                    len({row["id"] for row in bodies}) == len(bodies),
                    "actual body-retrieval inventory differs")
    if result["passed"]:
        require(not probe_failures and not runtime_failures and
                all(row["returncode"] == 0 for row in commands + stops) and
                all(row["seconds"] <= 10 for row in stops), "pass ignored an observed failure")
        require(all(row["VmRSS"] <= 512*1024**2 and row["VmHWM"] <= 512*1024**2 and
                    (not row["source"] or (row["source"]["VmRSS"] <= 512*1024**2 and
                                          row["source"]["VmHWM"] <= 512*1024**2)) for row in samples),
                "pass ignored a sampled memory breach")
        require(all(row["bytes"] <= 4*1024**3 for row in by["disposable_bytes"]) and
                result["preparation_seconds"] <= 900 and result["elapsed_seconds"] <= 2700,
                "pass ignored a preparation/resource/whole-run bound")
    clocks = {}
    for label, value in (("inner", result), ("supervisor", outer)):
        require(finite(value["elapsed_seconds"]) and value["elapsed_seconds"] >= 0,
                "invalid monotonic duration")
        utc = span(value)
        require(value["elapsed_seconds"] == summary[label + "_monotonic_seconds"] and
                utc == summary[label + "_utc_span_seconds"], "paired clock record differs")
        clocks[label] = {"monotonic_seconds": value["elapsed_seconds"], "utc_span_seconds": utc,
                         "utc_minus_monotonic_seconds": utc - value["elapsed_seconds"]}
    return {"evidence_consistent": True, "candidate": SOURCE,
            "qualification_passed": bool(result["passed"] and outer["passed"]),
            "inner_completed": result["completed"], "inner_passed": result["passed"],
            "supervisor_passed": outer["passed"], "failures": result["failures"],
            "probe_failures": probe_failures, "runtime_failures": runtime_failures,
            "published_files": publication.manifest_count, "original_run_files": len(expected_catalog),
            "command_completions": len(commands), "service_stops": len(stops),
            "probe_counts": dict(Counter(row["probe"] for row in probes)),
            "resource_samples": len(samples), "active_payments": len(active),
            "completed_windows": len(by["active_window_complete"]),
            "repairs": len(by["cold_repair_complete"]), "clocks": clocks,
            "growth_intervals": growth_intervals,
            "scope": "Offline evidence consistency; no signature, node, independent-operator or mainnet qualification."}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent)
    args = parser.parse_args()
    print(encoded(verify(args.root)).decode(), end="")


if __name__ == "__main__":
    main()

