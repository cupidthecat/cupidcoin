#!/usr/bin/env python3
"""Inspect the prepared historical bundle without running any historical control."""
import ast
from collections import Counter
import gzip
import hashlib
import json
from pathlib import Path
import re
import tarfile


def sha(data):
    return hashlib.sha256(data).hexdigest()


def main():
    root = Path(__file__).resolve().parent
    data = root / "data"
    manifest = json.loads((data / "manifest.json").read_bytes())
    names = set()
    for entry in manifest["files"]:
        relative = Path(entry["path"])
        assert not relative.is_absolute() and ".." not in relative.parts
        path = data / relative
        assert path.is_file() and not path.is_symlink()
        payload = path.read_bytes()
        assert len(payload) == entry["bytes"] and sha(payload) == entry["sha256"], entry["path"]
        names.add(relative.as_posix())
    assert names == {p.relative_to(data).as_posix() for p in data.rglob("*")
                     if p.is_file() and p.name != "manifest.json"}
    provenance = json.loads((data / "provenance.json").read_bytes())
    for entry in provenance["artifacts"]:
        payload = (data / entry["public_path"]).read_bytes()
        assert len(payload) == entry["public_bytes"] and sha(payload) == entry["public_sha256"]
        decoded = gzip.decompress(payload) if entry["public_path"].endswith(".gz") else payload
        assert len(decoded) == entry["decoded_public_bytes"] and sha(decoded) == entry["decoded_public_sha256"]
        text = decoded.decode()
        assert not re.search(r"/home/(?!LOCAL_USER(?:/|['\"\\]))[^/\s'\"\\]+", text), entry["public_path"]
        assert not re.search(r"/mnt/[a-z]/Users/(?!LOCAL_USER(?:/|['\"\\]))[^/\s'\"\\]+", text), entry["public_path"]

    catalog = json.loads(gzip.decompress((data / "focused/original-run-catalog.json.gz").read_bytes()))
    raw_files = {row["path"]: row for row in catalog["files"]}
    logs = {row["member"]: row for row in provenance["command_logs"]}
    assert len(raw_files) == 919 and len(logs) == 902
    with tarfile.open(data / "run/command-logs.tar.gz", "r:gz") as archive:
        members = archive.getmembers()
        assert len(members) == len(logs) and {m.name for m in members} == set(logs)
        for member in members:
            assert member.isfile() and "/" not in member.name and "\\" not in member.name
            assert member.mtime == member.uid == member.gid == 0 and member.mode == 0o644
            payload = archive.extractfile(member).read()
            row = logs[member.name]
            assert len(payload) == row["public_bytes"] and sha(payload) == row["public_sha256"]
            assert raw_files[member.name]["sha256"] == row["original_sha256"]
            assert raw_files[member.name]["bytes"] == row["original_bytes"]

    result = json.loads(gzip.decompress((data / "run/result.json.gz").read_bytes()))
    summary = json.loads((data / "focused/evidence-summary.json").read_bytes())
    supervisor = json.loads((data / "focused/supervision-result.json").read_bytes())
    events = [json.loads(line) for line in gzip.decompress((data / "run/events.jsonl.gz").read_bytes()).splitlines()]
    probes = [event for event in events if event["kind"] == "probe"]
    failures = [event for event in probes if event["error"] or event["seconds"] > 2]
    assert dict(Counter(event["probe"] for event in probes)) == summary["probe_counts"] == {"rpc": 1027, "headers": 533}
    assert failures == summary["probe_failures"] and len(failures) == 2
    assert sum(event["kind"] == "resource" for event in events) == summary["resource_samples"] == 600
    commands = [event for event in events if event["kind"] == "command_end"]
    stops = [event for event in events if event["kind"] == "service_stop"]
    assert len(commands) == 451 and all(event["returncode"] == 0 for event in commands)
    assert len(stops) == 3 and all(event["returncode"] == 0 for event in stops)
    assert result["completed"] and not result["passed"]
    assert supervisor["returncode"] == 1 and not supervisor["passed"]
    assert not supervisor["timed_out"] and not supervisor["leftover_process_group"]
    assert result["platform"]["node"] == "LOCAL_HOST"
    profile = json.loads(gzip.decompress((data / "run/profile-records.json.gz").read_bytes()))
    stderr_records = [json.loads(line) for line in (data / "run/profile-receiver.stderr").read_text().splitlines()
                      if line.startswith("{")]
    records = [item for item in stderr_records if "sequence" in item]
    sessions = [item for item in stderr_records if item.get("type") == profile["session"]["type"]]
    assert records == profile["records"] and sessions == [profile["session"]]
    assert profile["session"]["records"] == profile["session"]["attempts"] == len(records) == 30
    assert profile["session"]["errors"] == profile["session"]["dropped"] == 0
    above = 0
    for record in records:
        wall = record["end_monotonic_ns"] - record["begin_monotonic_ns"]
        cpu = record["end_thread_cpu_ns"] - record["begin_thread_cpu_ns"]
        assert sum(p["exclusive_wall_ns"] for p in record["phases"]) == wall
        assert sum(p["exclusive_cpu_ns"] for p in record["phases"]) == cpu
        above += cpu > wall
    assert above == 23
    winner = next(record for record in records if record["sequence"] == profile["winner_sequence"])
    assert winner["disconnected"] == 510 and winner["connected_with_candidate"] == 511
    assert winner["validation_attempts"] == 2050
    callers = winner["undo_by_caller_phase"]
    assert len(callers) == 5 and all(p["reads"] == 1020 and p["replay_completed"] == 410 for p in callers)
    lineages = json.loads((data / "lineages/repair-lineage-summary.json").read_bytes())
    assert lineages["all_post_omission_ids_match_derived"]
    assert sum(row["recorded_replayed_blocks"] for row in lineages["lineages"]) == 463
    assert lineages["derived_previously_validated_omitted_fork_undo"] == 405
    assert lineages["final_fork_actual_omitted_undo"] == 410
    for source in (root / "prepare_publication.py", root / "verify_publication.py"):
        ast.parse(source.read_text())
    helper = ast.parse((data / "run/qualify_extended_recovery.py").read_text())
    passwords = [node.value.value for node in helper.body if isinstance(node, ast.Assign)
                 and isinstance(node.value, ast.Constant)
                 and any(isinstance(target, ast.Name) and target.id == "PASSWORD" for target in node.targets)]
    assert passwords == ["PUBLIC_DISPOSABLE_FIXTURE_PASSWORD\n"]
    print(json.dumps({"public_files_checked": len(names), "command_streams_checked": len(logs),
                      "profile_records_checked": len(records), "replayed_validations": 2050,
                      "lineages": 6, "qualification_passed": False, "dataset": "failed baseline"}))


if __name__ == "__main__":
    main()
