#!/usr/bin/env python3
"""Check the retained records without running nodes, miners or recovery tools."""

from collections import Counter
from datetime import datetime
import gzip
import hashlib
import io
import json
from pathlib import Path
import tarfile


ROOT = Path(__file__).resolve().parent


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def payload(relative):
    data = (ROOT / relative).read_bytes()
    return gzip.decompress(data) if relative.endswith(".gz") else data


def read_json(relative):
    return json.loads(payload(relative))


def events(relative):
    return [json.loads(line) for line in payload(relative).splitlines() if line]


def utc_span(result):
    return (datetime.fromisoformat(result["finished_utc"]) -
            datetime.fromisoformat(result["started_utc"])).total_seconds()


def check_failed_debug_second(provenance, streams):
    result = read_json("attempt-2/result.json.gz")
    outer = read_json("attempt-2/supervision-result.json")
    summary = read_json("attempt-2/evidence-summary.json")
    funding = read_json("attempt-2/funding-review-independent.json")
    records = events("attempt-2/events.jsonl.gz")
    by_kind = {}
    for record in records:
        by_kind.setdefault(record["kind"], []).append(record)
    require({kind: len(rows) for kind, rows in by_kind.items()} == summary["event_counts"],
            "Second-attempt event counts differ")
    require(result["preparation_complete"] and not result["completed"] and not result["passed"] and
            len(result["cycles"]) == 1 and result["cycles"][0]["cycle"] == 1,
            "Second attempt was not the retained interrupted Debug failure")
    require(not outer["passed"] and outer["returncode"] == 1 and not outer["timed_out"] and
            not outer["leftover_process_group"], "Second supervisory result differs")
    require(summary["raw_evidence_reconciled"] and not summary["findings"],
            "Author's closed evidence reconciliation differs")
    require(result["failures"] == funding["preserved_debug_outcome"]["inner_failures"] ==
            summary["diagnostic_failures"] and len(result["failures"]) == 2,
            "Separate Debug response-time and funding failures were not preserved")
    for name, expected in provenance["attempt_2_frozen_sha256"].items():
        key = {"PLAN.md": "plan_sha256", "qualify_extended_recovery.py": "harness_sha256"}.get(name)
        if key:
            require(result[key] == outer[key] == expected, "Executed frozen control identity differs")

    commands = by_kind["command_end"]
    failures = [record for record in commands if record["returncode"] != 0]
    require(len(commands) == 4369 and len(failures) == 1 and
            failures[0]["label"] == "command-04369" and failures[0]["returncode"] == 1,
            "Second-attempt command outcomes differ")
    require(streams["command-04369.stderr"] == b"cupidcoin: Local RPC request rejected by node\n" and
            streams["command-04369.stdout"] == b"", "Payment rejection output differs")
    services = by_kind["service_stop"]
    require(len(services) == len(by_kind["service_start"]) == 13 and
            all(record["returncode"] == 0 and record["seconds"] <= 10 for record in services),
            "Second-attempt service cleanup differs")
    require(max(record["seconds"] for record in services) ==
            funding["preserved_debug_outcome"]["maximum_service_stop_seconds"],
            "Longest service stop differs")

    probes = by_kind["probe"]
    require(Counter(record["probe"] for record in probes) == {"rpc": 10181, "headers": 5294},
            "Second-attempt probe counts differ")
    require(all(record["error"] is None for record in probes), "Unexpected probe error")
    slow = [record for record in probes if record["seconds"] > result["criteria"]["probe_seconds"]]
    require(len(slow) == 2 and {record["probe"] for record in slow} == {"rpc", "headers"} and
            all(record["phase"] == "initial-winning-recovery" for record in slow),
            "Recorded response-time failures differ")
    require(max(record["started"] for record in slow) < min(record["t"] for record in slow),
            "Initial slow requests no longer overlap")
    require(all(record["request_seconds"] > 3.28 for record in slow),
            "Slow request duration was replaced by reference-validation time")
    observed = funding["preserved_debug_outcome"]
    for name in ("rpc", "headers"):
        maximum = max(record["seconds"] for record in probes if record["probe"] == name)
        key = "maximum_rpc_seconds" if name == "rpc" else "maximum_header_seconds"
        require(maximum == observed[key], "Probe maximum differs")

    resources = by_kind["resource"]
    require(len(resources) == 5533 and max(row["VmHWM"] for row in resources) == 26116096 and
            max(row["source"]["VmHWM"] for row in resources if row["source"]) == 26882048,
            "Resource counts or observed high-water values differ")
    require(all(row["io"]["read_bytes"] == 0 for row in resources),
            "Receiver physical-read observation differs")
    require(max(row["bytes"] for row in by_kind["disposable_bytes"]) == 185698460,
            "Observed disposable-directory maximum differs")

    active = [row for row in by_kind["signed_batch"] if row["label"].startswith("cycle-")]
    require(len(active) == 33 and len(by_kind["signed_batch"]) == len(result["signed_batches"]) == 248 and
            all(row["confirmed"]["status"] == "confirmed" and row["blocks"] == 64 for row in active),
            "Active signed confirmation counts differ")
    require(sum(row["label"].startswith("cycle-1-") for row in active) == 20 and
            sum(row["label"].startswith("cycle-2-") for row in active) == 13 and
            active[-1]["after"]["tip_height"] == 5113, "Interrupted growth coverage differs")
    windows = by_kind["active_window_complete"]
    require(len(by_kind["active_window_start"]) == 2 and len(windows) == 1 and
            windows[0]["cycle"] == "cycle-1" and windows[0]["seconds"] == 300.0001614269995 and
            windows[0]["counts"]["blocks"] == 4794,
            "Completed active-window evidence differs")
    repairs = by_kind["cold_repair_complete"]
    require(len(repairs) == 5 and
            [(row["cycle"], row["parent_height"]) for row in repairs] ==
            [("cycle-1", 2175), ("cycle-1", 2303), ("cycle-1", 2431),
             ("cycle-2", 2175), ("cycle-2", 2303)] and
            all(row["body_retrieval"]["count"] == 127 and row["seconds"] < 180 and
                row["replies"][0] == "rejected" and row["replies"][-1] == "accepted" and
                row["before"]["tip"] == row["after"]["tip"] for row in repairs),
            "Omitted-parent repair outcomes differ")
    initial = by_kind["initial_recovery_complete"]
    require(len(initial) == 1 and initial[0]["seconds"] == 54.52515336400029 and
            initial[0]["tip"]["tip_height"] == 3001 and
            initial[0]["after"]["blocks"] == 3511, "Initial winning recovery differs")
    initial_bodies = by_kind["known_body_retrieval_verified"][0]
    require(len(initial_bodies["restored"]) == 468 and
            sum(row["transactions"] > 1 for row in initial_bodies["restored"]) == 30,
            "Initial body retrieval counts differ")
    live = by_kind["live_state_verified"]
    require(len(live) == 2 and max(row["t"] for row in live) <
            min(row["t"] for row in services if row["label"].startswith("cycle-1")),
            "Live state proof occurred after service stop")
    require(len(by_kind["retained_trees_verified"]) == len(by_kind["cycle_complete"]) == 1 and
            not any(set(row.get("argv", [])) & {"reindex", "--reindex"}
                    for row in by_kind["command_start"]),
            "Unexpected completed-cycle or final replay claim")

    b = funding["wallet_b_arithmetic"]
    balance = (b["setup_receipts_atoms"] + b["mined_subsidy_atoms_heights2491_through5113"] +
               b["setup_transaction_fees_received_atoms"] + b["active_transaction_fees_received_atoms"] -
               b["active_payments_plus_fees_spent_atoms"])
    require(balance == b["expected_remaining_atoms"] == b["measured_reference_remaining_atoms"] ==
            b["measured_receiver_remaining_atoms"] == 15977337 <
            funding["rejection"]["requested_atoms_including_fee"], "Funding arithmetic differs")
    a = funding["proposed_wallet_a_budget"]
    require(a["mature_atoms"] == 1491684021013 and
            a["full60_payment_and_fee_budget_atoms"] == 6000060000 and
            a["mature_atoms"] - a["full60_payment_and_fee_budget_atoms"] ==
            a["mature_surplus_after_full60_budget_atoms"], "Revised funding budget differs")
    for label, item, key in (("inner", result, "inner"), ("supervisor", outer, "outer")):
        clock = funding["clocks"][key]
        require(item["elapsed_seconds"] == clock["monotonic_seconds"] ==
                summary[label + "_monotonic_seconds"] and utc_span(item) ==
                clock["utc_seconds"] == summary[label + "_utc_span_seconds"],
                "Second-attempt clock spans differ")

    catalog = read_json("attempt-2/original-evidence-catalog.json.gz")["files"]
    members = read_json("attempt-2/command-log-members.json.gz")
    original_hashes = {row["name"]: row["original_sha256"] for row in members}
    for row in provenance["files"]:
        if row["published"].startswith("attempt-2/"):
            original_hashes.setdefault(Path(row["source"]).name, row["original_sha256"])
    require(len(catalog) == 8771 and all(original_hashes.get(row["path"]) == row["sha256"]
                                       for row in catalog), "Original second-attempt catalog binding differs")


def check_failed_release(provenance, streams):
    result = read_json("release/result.json.gz")
    outer = read_json("release/supervision-result.json")
    summary = read_json("release/evidence-summary.json")
    identity = read_json("release/release-package-identity.json")
    binding = read_json("source-binding.json")
    records = events("release/events.jsonl.gz")
    by_kind = {}
    for record in records:
        by_kind.setdefault(record["kind"], []).append(record)
    require(len(records) == 56295 and
            {kind: len(rows) for kind, rows in by_kind.items()} == summary["event_counts"],
            "Release event inventory differs")
    require(result["completed"] and result["preparation_complete"] and not result["passed"] and
            result["failures"] == summary["diagnostic_failures"] ==
            ["cycle-1: 2 probe diagnostic failures"], "Failed Release qualification was not preserved")
    require(not outer["passed"] and outer["returncode"] == 1 and not outer["timed_out"] and
            not outer["leftover_process_group"], "Release supervisory outcome differs")
    require(summary["raw_evidence_reconciled"] and not summary["findings"],
            "Closed Release record reconciliation differs")
    require(result["criteria"] == read_json("attempt-2/result.json.gz")["criteria"],
            "Release criteria differ from the fixed Debug criteria")
    require(result["configuration"] == "attested-release-funded-a-to-b" and
            result["build_configuration"] == "Release" and
            result["candidate"] == result["implementation"] == binding["release_candidate"] and
            result["equivalent_debug_implementation"] == binding["debug_implementation_revision"] and
            result["binaries"] == identity["binaries"] and
            result["release_package_identity_sha256"] ==
            provenance["release_frozen_sha256"]["release-package-identity.json"],
            "Release binary, source or revised-fixture identity differs")
    for name, expected in provenance["release_frozen_sha256"].items():
        original = next(row for row in provenance["files"]
                        if row["source"] == "release-comparison/" + name)
        require(original["original_sha256"] == expected, "Release frozen control identity differs")
        key = {"PLAN.md": "plan_sha256", "qualify_extended_recovery.py": "harness_sha256"}.get(name)
        if key:
            require(result[key] == outer[key] == expected, "Executed Release control differs")

    commands = by_kind["command_end"]
    services = by_kind["service_stop"]
    require(len(commands) == len(by_kind["command_start"]) == 6343 and
            all(row["returncode"] == 0 for row in commands) and not summary["failed_commands"],
            "Release command completion differs")
    require(len(services) == len(by_kind["service_start"]) == 15 and
            all(row["returncode"] == 0 and row["seconds"] <= 10 for row in services) and
            max(row["seconds"] for row in services) == 0.015619687001162674,
            "Release service cleanup differs")
    expected_streams = {row["label"] + suffix for row in commands + services
                        for suffix in (".stdout", ".stderr")}
    require(set(streams) == expected_streams, "Release command/service stream coverage differs")

    probes = by_kind["probe"]
    require(Counter(row["probe"] for row in probes) == {"rpc": 17660, "headers": 9261} and
            all(row["error"] is None for row in probes), "Release probe counts or errors differ")
    slow = [row for row in probes if row["seconds"] > result["criteria"]["probe_seconds"]]
    require(len(slow) == 2 and {row["probe"] for row in slow} == {"rpc", "headers"} and
            all(row["phase"] == "initial-winning-recovery" for row in slow) and
            max(row["started"] for row in slow) < min(row["t"] for row in slow),
            "Initial Release response-time failures differ")
    require({row["probe"]: row["seconds"] for row in slow} ==
            {"rpc": 2.1366651080006704, "headers": 2.0926650009987497} and
            all(row["request_seconds"] > 2 for row in slow),
            "Release request pause was replaced by reference-validation time")
    samples = by_kind["resource"]
    require(len(samples) == 9525 and max(row["VmHWM"] for row in samples) == 25038848 and
            max(row["source"]["VmHWM"] for row in samples if row["source"]) == 26914816 and
            all(row["io"]["read_bytes"] == 0 for row in samples), "Release resource observations differ")
    require(max(row["bytes"] for row in by_kind["disposable_bytes"]) ==
            summary["peak_disposable_bytes"] == 216499421, "Release disposable-tree maximum differs")
    resolutions = by_kind["process_memory_exit_resolved"]
    missing = by_kind["process_memory_missing"]
    require(len(resolutions) == len(missing) == 4 and
            {row["pid"] for row in resolutions} == {row["pid"] for row in missing} and
            all(row["returncode"] == 0 and row["seconds"] <= 0.1 for row in resolutions) and
            all("State:\tR (running)\n" in row["status"] for row in missing),
            "Recorded transient exit observations differ")

    active = [row for row in by_kind["signed_batch"] if row["label"].startswith("cycle-")]
    windows = by_kind["active_window_complete"]
    require(len(by_kind["signed_batch"]) == len(result["signed_batches"]) == 275 and
            len(active) == 60 and all(row["confirmed"]["status"] == "confirmed" and
                                     row["blocks"] == 64 for row in active),
            "Release signed confirmation coverage differs")
    require(len(windows) == len(by_kind["active_window_start"]) == len(result["cycles"]) == 3 and
            [row["seconds"] for row in windows] ==
            [300.0000507249988, 300.00011685699974, 300.00006115199903] and
            sum(row["seconds"] for row in windows) == result["active_seconds"] ==
            summary["total_active_monotonic_seconds"] == 900.0002287339976,
            "Release active-window durations differ")
    live = by_kind["live_state_verified"]
    trees = by_kind["retained_trees_verified"]
    require(len(live) == 4 and len(trees) == len(by_kind["cycle_complete"]) == 3,
            "Release live-state or collector proof count differs")
    for index, cycle in enumerate(result["cycles"]):
        label = "cycle-" + str(index + 1)
        selected = [row for row in active if row["label"].startswith(label + "-")]
        require(len(selected) == 20 and cycle["cycle"] == index + 1 and
                cycle["cutoff"] == [2700, 3981, 5261][index] and
                selected[-1]["after"]["tip_height"] == cycle["reopened"]["height"] ==
                [4281, 5561, 6841][index] and cycle["after"]["blocks"] ==
                windows[index]["counts"]["blocks"] == [4794, 6077, 7360][index],
                "Release growth or cutoff sequence differs")
        proof = next(row for row in live if row["cycle"] == label)
        collector = next(row for row in trees if row["cycle"] == label)
        stops = [row for row in services if row["label"] in (label, label + "-reference")]
        require(len(stops) == 2 and proof["checks"] == cycle["live_state_before_stop"] and
                proof["t"] < min(row["t"] for row in stops) <= max(row["t"] for row in stops) < collector["t"] and
                collector["authenticated_collection"] == cycle["trees_before_next_maintenance"]["authenticated_collection"] and
                collector["materialized_nodes"] == cycle["trees_before_next_maintenance"]["materialized_nodes"],
                "State proof moved after shutdown or maintenance")
        resources = [row for row in samples if row["cycle"] == label]
        require(len(resources) == cycle["resource_samples"] == [3505, 3012, 3008][index] and
                max(row["VmHWM"] for row in resources) == cycle["peak_rss_bytes"] and
                max(row["source"]["VmHWM"] for row in resources if row["source"]) == cycle["source_peak_rss_bytes"] and
                not cycle["monitor_errors"], "Release per-cycle resources differ")

    repairs = by_kind["cold_repair_complete"]
    require([(row["cycle"], row["parent_height"], row["ancestor_height"], row["body_retrieval"]["count"])
             for row in repairs] ==
            [("cycle-1", 2175, 2048, 127), ("cycle-1", 2303, 2176, 127), ("cycle-1", 2431, 2304, 127),
             ("cycle-2", 2175, 2048, 127), ("cycle-2", 2303, 2176, 127), ("cycle-2", 3000, 2944, 56),
             ("cycle-3", 2175, 2048, 127), ("cycle-3", 2303, 2176, 127), ("cycle-3", 4281, 4224, 57)] and
            all(row["seconds"] < 180 and row["replies"][0] == "rejected" and
                row["replies"][-1] == "accepted" and row["before"]["tip"] == row["after"]["tip"]
                for row in repairs), "Release omitted-parent repairs differ")
    initial = by_kind["initial_recovery_complete"]
    bodies = by_kind["known_body_retrieval_verified"]
    require(len(initial) == 1 and initial[0]["seconds"] == 50.67155087100036 and
            initial[0]["tip"]["tip_height"] == 3001 and initial[0]["after"]["blocks"] == 3511 and
            len(bodies) == 10 and len(bodies[0]["restored"]) == 468 and
            sum(row["transactions"] > 1 for row in bodies[0]["restored"]) == 30 and
            sum(len(item["restored"]) for item in bodies[1:]) == 1002 and
            sum(row["transactions"] > 1 for item in bodies[1:] for row in item["restored"]) == 55,
            "Release actual body-retrieval coverage differs")
    reindex = [row for row in by_kind["command_start"] if "--reindex" in row["argv"]]
    require(len(reindex) == 1 and reindex[0]["t"] > max(row["t"] for row in trees) and
            reindex[0]["t"] > max(row["t"] for row in live), "Final replay preceded a live-state check")
    final = result["final"]
    require(len(by_kind["final_replay_verified"]) == 1 and final["restore"]["reindexed"] and
            final["restore"]["restored_bodies"] == 5466 and
            final["verified"]["height"] == 6841 and final["verified"]["stored_blocks"] == 7360 and
            final["receiver_counts"]["omitted_bodies"] == final["receiver_counts"]["omitted_trees"] == 0 and
            final["reference_anchor"] == final["restored_anchor"], "Final Release replay result differs")
    archive = payload("release/final-reference.archive.gz")
    require(archive == payload("release/final-recovered.archive.gz") and len(archive) == 3542636 and
            digest(archive) == final["reference_archive_sha256"] == final["restored_archive_sha256"] ==
            "edb67c4027afefafe200a67f9fe4f87e15b0a359ff4c04c9205fe0e6a2285cae",
            "Final public archive bytes differ")
    for label, item, monotonic, utc in (
            ("inner", result, 1277.6206665200007, 1380.818133),
            ("supervisor", outer, 1277.7672589759986, 1380.965183)):
        require(item["elapsed_seconds"] == summary[label + "_monotonic_seconds"] == monotonic and
                utc_span(item) == summary[label + "_utc_span_seconds"] == utc,
                "Release monotonic or UTC span differs")

    catalog = read_json("release/original-evidence-catalog.json.gz")["files"]
    members = read_json("release/command-log-members.json.gz")
    original_hashes = {row["name"]: row["original_sha256"] for row in members}
    for row in provenance["files"]:
        if row["published"].startswith("release/"):
            original_hashes.setdefault(Path(row["source"]).name, row["original_sha256"])
    require(len(catalog) == 12726 and all(original_hashes.get(row["path"]) == row["sha256"]
                                        for row in catalog), "Original Release catalog binding differs")


def main():
    manifest = {}
    for line in (ROOT / "SHA256SUMS").read_text(encoding="ascii").splitlines():
        expected, name = line.split("  ", 1)
        path = (ROOT / name).resolve()
        require(path.is_relative_to(ROOT) and path.is_file(), "Invalid inventory path")
        require(name not in manifest and digest(path.read_bytes()) == expected,
                "Published checksum differs: " + name)
        manifest[name] = expected
    observed = {p.relative_to(ROOT).as_posix() for p in ROOT.rglob("*") if p.is_file()
                and p != ROOT / "SHA256SUMS" and "__pycache__" not in p.parts}
    require(observed == set(manifest), "Published file inventory differs")

    provenance = read_json("provenance.json")
    for record in provenance["files"]:
        require(digest((ROOT / record["published"]).read_bytes()) == record["published_sha256"],
                "Provenance output differs: " + record["published"])
        require(digest(payload(record["published"])) == record["normalized_sha256"],
                "Expanded provenance output differs: " + record["published"])
        if record["normalization"] == "none":
            require(record["original_sha256"] == record["normalized_sha256"],
                    "Unchanged input digest differs")
    for record in provenance.get("portable_files", []) + provenance.get("publication_helpers", []):
        require(digest((ROOT / record["published"]).read_bytes()) == record["published_sha256"],
                "Portable source digest differs")
    for record in provenance.get("publication_eof_normalization", []):
        data = (ROOT / record["published"]).read_bytes()
        require(digest(data) == record["published_sha256"] and
                digest(data + b"\n" * record["removed_final_newline_bytes"]) ==
                record["previous_published_sha256"], "Final-newline normalization is not reversible")

    command_streams = {}
    for record in provenance["command_archives"]:
        require(digest((ROOT / record["archive"]).read_bytes()) == record["archive_sha256"],
                "Command archive digest differs")
        require(digest((ROOT / record["members"]).read_bytes()) == record["members_sha256"] and
                digest(payload(record["members"])) == record["members_uncompressed_sha256"],
                "Command member inventory digest differs")
        catalog = read_json(record["members"])
        require(len(catalog) == record["member_count"], "Command member count differs")
        expected = {member["name"]: member for member in catalog}
        require(len(expected) == len(catalog), "Duplicate command member name")
        streams = {}
        with tarfile.open(fileobj=io.BytesIO(payload(record["archive"])), mode="r:") as archive:
            members = archive.getmembers()
            require({member.name for member in members} == set(expected) and
                    len(members) == len(expected), "Command archive inventory differs")
            for member in members:
                require(member.isfile() and Path(member.name).name == member.name and
                        member.mode == 0o644 and member.mtime == member.uid == member.gid == 0,
                        "Unsafe command member or noncanonical archive metadata")
                data = archive.extractfile(member).read()
                item = expected[member.name]
                require(digest(data) == item["published_sha256"] and len(data) == item["published_bytes"],
                        "Command output differs: " + member.name)
                streams[member.name] = data
        command_streams[str(record["attempt"])] = streams

    first = read_json("attempt-1/result.json.gz")
    outer = read_json("attempt-1/supervision-result.json")
    summary = read_json("attempt-1/summary.json")
    records = events("attempt-1/events.jsonl.gz")
    counts = Counter(record["kind"] for record in records)
    require(dict(counts) == summary["event_counts"], "First-attempt event counts differ")
    require(not first["passed"] and not first["completed"] and not first["preparation_complete"] and
            first["cycles"] == [], "First attempt was not the retained failed preparation")
    require(not outer["passed"] and outer["returncode"] == 1 and
            not outer["timed_out"] and not outer["leftover_process_group"],
            "First supervisory result differs")
    commands = [record for record in records if record["kind"] == "command_end"]
    services = [record for record in records if record["kind"] == "service_stop"]
    require(len(commands) == 1225 and all(record["returncode"] == 0 for record in commands),
            "First-attempt command outcomes differ")
    require(len(services) == 5 and all(record["returncode"] == 0 for record in services),
            "First-attempt service outcomes differ")
    require(len(first["signed_batches"]) == counts["signed_batch"] == 173 and
            all(batch["confirmed"]["status"] == "confirmed" for batch in first["signed_batches"]),
            "First-attempt signed confirmations differ")
    watchdog = next(record for record in records if record["kind"] == "watchdog_failure")
    last = next(record for record in commands if record["label"] == "command-01225")
    require(watchdog["t"] == summary["watchdog_event_t"] and
            last["t"] == summary["last_command_end_t"] and
            last["t"] - watchdog["t"] == summary["command_end_minus_watchdog_seconds"],
            "First-attempt failure timing differs")
    mining = [json.loads(line) for line in command_streams["1"]["command-01225.stdout"].splitlines()]
    require([row["height"] for row in mining] == list(range(2859, 2875)) and
            command_streams["1"]["command-01225.stderr"] == b"", "Last mining output differs")
    for name, result in (("inner", first), ("supervisor", outer)):
        require(result["elapsed_seconds"] == summary[name]["elapsed_monotonic_seconds"] and
                utc_span(result) == summary[name]["utc_span_seconds"], "Clock spans differ")
    require(summary["original_failing_process_status_captured"] is False and
            summary["clock_difference_cause"] == "unknown", "Uncertainty statement differs")

    diagnosis = read_json("diagnosis/exit-sampling-diagnosis.json")
    regression = read_json("diagnosis/exit-sampling-verification.json")
    require(diagnosis["reproduced"] and diagnosis["memory_missing"] and
            diagnosis["first_poll"] is None and diagnosis["second_poll"] is None and
            diagnosis["observed_fields"]["State"].startswith("Z") and
            diagnosis["reaped_exit_code"] == 0, "Controlled diagnosis differs")
    require(digest(payload("diagnosis/python-subprocess-internal-poll.txt.gz")) ==
            diagnosis["internal_poll_sha256"], "Inspected Python source digest differs")
    require(regression["passed"] and len(regression["cases"]) == 3 and
            all(case["passed"] for case in regression["cases"]), "Sampler regression evidence differs")
    for name, expected in provenance["attempt_2_frozen_sha256"].items():
        original = next(record for record in provenance["files"] if record["source"] == "attempt-2/" + name)
        require(original["original_sha256"] == expected, "Attempt 2 frozen identity differs")

    check_failed_debug_second(provenance, command_streams["2"])
    check_failed_release(provenance, command_streams["release"])
    print(f"Checked {len(manifest)} published hashes, {sum(map(len, command_streams.values()))} command/service streams, "
          "three failed historical outcomes, six paired clock records and three sampler regression cases.")
    print("Debug attempt 2: 15,475 probes, 5,533 resource samples, five repairs, one completed window, "
          "two response-time misses and the payment-34 funding rejection are preserved.")
    print("Release: 26,921 probes, 9,525 samples, nine repairs, 60 active payments, three complete windows, "
          "matching final archives and the two initial response-time misses are preserved.")
    print("Publication status: " + provenance["publication_status"])
    print("This checker validates retained evidence; it does not execute or qualify a node.")


if __name__ == "__main__":
    main()
