#!/usr/bin/env python3
"""Copy closed profile evidence into this draft; never invoke a node or build."""
import argparse
import ast
import gzip
import hashlib
import io
import json
from pathlib import Path, PurePosixPath
import tarfile

EXPECTED = {
    "focused-profile/evidence-digests.json": "3e9a7b159cc9f749979055e64a7012eb5c2bd2959c9f6ccb1a8f3b97dda996fa",
    "focused-profile/evidence-summary.json": "a6f996b5870d526a7e6383c4a381dccfd1e78b9a1411ce1a93e4c2c0ed8da3bd",
    "focused-profile/repair-lineage-analysis.json": "b1831b4ce05d7a917ef7c63795a27d9dd06fddefcf676b6dc6f4c8ab4239d0df",
    "focused-profile/repair-lineage-summary.json": "8f7da98e2db257481e9390c31970e857fe204b3eb344e50f662730f66b09d297",
    "focused-profile/supervision-result.json": "a001887e5e1906e46fccdfc76a2f84a4b5c32b3ab254efa033c81480ea76db6f",
    "build/build-record.json": "6fe5ae0be3cbf3ecfaaf78a7c22532ee780ed9144301847430beec3d64952441",
    "build/instrumentation.patch": "ef7fc1005b90539a4bce9d44d48b484dbaec11a34d82ad293d2fd8943b65c801",
    "build/source-manifest.json": "2b9e8fad716eb20ed5ef8f2a6277fb11b2c663d1d74e1ceb49d2991d91f9a263",
}
RUN = "cupid-focused-recovery-profile-hsi6qwei"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def json_bytes(value):
    return (json.dumps(value, indent=2) + "\n").encode()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--evidence-root", required=True, type=Path)
    args = parser.parse_args()
    root = args.evidence_root.resolve()
    focused = root / "extended-recovery-worker" / "focused-profile"
    build = root / "winning-reorg-profile-build"
    run = focused / RUN
    destination = Path(__file__).resolve().parent / "data"
    catalog = json.loads((focused / "evidence-digests.json").read_bytes())
    assert len(catalog["files"]) == 919
    expected_names = set()
    for item in catalog["files"]:
        relative = Path(item["path"])
        assert not relative.is_absolute() and ".." not in relative.parts
        path = run / relative
        assert path.is_file() and not path.is_symlink()
        payload = path.read_bytes()
        assert len(payload) == item["bytes"] and sha(payload) == item["sha256"], str(relative)
        expected_names.add(relative.as_posix())
    assert expected_names == {p.relative_to(run).as_posix() for p in run.rglob("*") if p.is_file()}
    for name, digest in EXPECTED.items():
        prefix, relative = name.split("/", 1)
        path = (build if prefix == "build" else focused) / relative
        assert path.is_file() and not path.is_symlink()
        assert sha(path.read_bytes()) == digest, name

    result = json.loads((run / "result.json").read_bytes())
    summary = json.loads((focused / "evidence-summary.json").read_bytes())
    lineages = json.loads((focused / "repair-lineage-summary.json").read_bytes())
    profile = json.loads((run / "profile-records.json").read_bytes())
    assert result["completed"] and not result["passed"]
    assert summary["raw_evidence_reconciled"] and not summary["findings"]
    assert summary["probe_counts"] == {"rpc": 1027, "headers": 533}
    assert len(summary["probe_failures"]) == 2 and summary["resource_samples"] == 600
    assert summary["command_completions"] == 451 and not summary["failed_commands"]
    assert profile["session"]["errors"] == profile["session"]["dropped"] == 0
    assert profile["session"]["records"] == profile["session"]["attempts"] == len(profile["records"]) == 30
    assert lineages["all_post_omission_ids_match_derived"] and lineages["repair_count"] == 6
    for record in profile["records"]:
        assert sum(p["exclusive_wall_ns"] for p in record["phases"]) == record["end_monotonic_ns"] - record["begin_monotonic_ns"]
        assert sum(p["exclusive_cpu_ns"] for p in record["phases"]) == record["end_thread_cpu_ns"] - record["begin_thread_cpu_ns"]

    local_home = PurePosixPath(result["workdir"]).parent
    assert local_home.parent == PurePosixPath("/home")
    mounted_parts = PurePosixPath(catalog["evidence"]).parts
    user_index = mounted_parts.index("Users")
    assert mounted_parts[1] == "mnt" and user_index == 3
    mounted_home = PurePosixPath(*mounted_parts[:user_index + 2]).as_posix()
    windows_home = mounted_parts[2].upper() + ":\\Users\\" + mounted_parts[user_index + 1]
    public_windows_home = mounted_parts[2].upper() + ":\\Users\\LOCAL_USER"
    replacements = [
        ("local_home_prefix", str(local_home).encode(), b"/home/LOCAL_USER"),
        ("mounted_home_prefix", mounted_home.encode(), ("/mnt/" + mounted_parts[2] + "/Users/LOCAL_USER").encode()),
        ("windows_home_json", windows_home.replace("\\", "\\\\").encode(),
         public_windows_home.replace("\\", "\\\\").encode()),
        ("windows_home_prefix", windows_home.encode(), public_windows_home.encode()),
    ]
    hostname = result.get("platform", {}).get("node")
    if hostname:
        replacements.append(("workstation_hostname", hostname.encode(), b"LOCAL_HOST"))
    source_literals = []
    helper_source = (run / "qualify_extended_recovery.py").read_text()
    for node in ast.walk(ast.parse(helper_source)):
        if isinstance(node, ast.Assign) and isinstance(node.value, ast.Constant):
            if any(isinstance(target, ast.Name) and target.id == "PASSWORD" for target in node.targets):
                value = node.value.value
                assert isinstance(value, str) and value
                literal = ast.get_source_segment(helper_source, node.value)
                assert literal and ast.literal_eval(literal) == value
                source_literals.append(("disposable_fixture_password", literal.encode(),
                                        repr("PUBLIC_DISPOSABLE_FIXTURE_PASSWORD\n").encode()))
    replacements.extend(source_literals)
    records = []

    def normalize(payload):
        changes = {}
        for label, old, new in replacements:
            count = payload.count(old)
            if count:
                payload = payload.replace(old, new)
                changes[label] = count
        payload.decode("utf-8")
        return payload, changes

    def retain(source, target, source_name):
        assert source.is_file() and not source.is_symlink()
        original = source.read_bytes()
        normalized, changes = normalize(original)
        stored = gzip.compress(normalized, compresslevel=6, mtime=0) if target.endswith(".gz") else normalized
        path = destination / target
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("xb") as stream:
            stream.write(stored)
        records.append({
            "source": source_name,
            "original_bytes": len(original), "original_sha256": sha(original),
            "public_path": target, "public_bytes": len(stored), "public_sha256": sha(stored),
            "decoded_public_bytes": len(normalized), "decoded_public_sha256": sha(normalized),
            "replacements": changes,
        })

    destination.mkdir(exist_ok=False)
    for name in (
        "evidence-summary.json", "supervision-result.json", "supervised.stdout", "supervised.stderr",
        "input-manifest.json", "execution-spec.json", "PLAN.md", "profile_winning_recovery.py",
        "supervise_focused_profile.py", "prepare_profile_inputs.py", "freeze_execution_spec.py",
        "analyze_focused_profile.py",
    ):
        retain(focused / name, "focused/" + name, "focused-profile/" + name)
    retain(focused / "evidence-digests.json", "focused/original-run-catalog.json.gz", "focused-profile/evidence-digests.json")
    for name in ("repair-lineage-summary.json", "repair-lineage-analysis.json",
                 "analyze_repair_lineages.py", "summarize_repair_lineages.py"):
        target = "lineages/" + name + (".gz" if name == "repair-lineage-analysis.json" else "")
        retain(focused / name, target, "focused-profile/" + name)
    for name in ("result.json", "events.jsonl", "profile-records.json", "profile-receiver.stderr",
                 "profile-receiver.stdout", "profile-reference.stderr", "profile-reference.stdout",
                 "reconstruction-provider.stderr", "reconstruction-provider.stdout",
                 "qualify_extended_recovery.py"):
        target = "run/" + name + (".gz" if name in ("result.json", "events.jsonl", "profile-records.json") else "")
        retain(run / name, target, "focused-profile/" + RUN + "/" + name)
    for name in ("build-record.json", "source-manifest.json", "instrumentation.patch", "configure.log",
                 "build.log", "compile_commands.json"):
        target = "build/" + name + (".gz" if name in ("source-manifest.json", "compile_commands.json") else "")
        retain(build / name, target, "winning-reorg-profile-build/" + name)

    log_records = []
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.USTAR_FORMAT) as archive:
        for source in sorted(run.glob("command-*")):
            assert source.is_file() and not source.is_symlink()
            assert source.suffix in (".stdout", ".stderr")
            original = source.read_bytes()
            normalized, changes = normalize(original)
            info = tarfile.TarInfo(source.name)
            info.size, info.mode, info.mtime = len(normalized), 0o644, 0
            info.uid = info.gid = 0
            info.uname = info.gname = ""
            archive.addfile(info, io.BytesIO(normalized))
            log_records.append({
                "member": source.name, "original_bytes": len(original), "original_sha256": sha(original),
                "public_bytes": len(normalized), "public_sha256": sha(normalized), "replacements": changes,
            })
    assert len(log_records) == 902
    payload = gzip.compress(buffer.getvalue(), compresslevel=6, mtime=0)
    (destination / "run" / "command-logs.tar.gz").write_bytes(payload)
    provenance = {
        "status": "failed baseline dataset; any corrected result is retained separately",
        "source_revision": result["source_revision"], "original_run_files_verified": 919,
        "normalization": "Only listed byte replacements; gzip mtime 0; tar members regular with fixed metadata.",
        "historical_controls": "Normalized inspection copies. Embedded original hashes remain original identities; these are not a ready-to-run portable harness.",
        "artifacts": records, "command_logs": log_records,
        "excluded": ["wallet directories and credentials", "full source archives", "executables", "stopped live databases"],
    }
    (destination / "provenance.json").write_bytes(json_bytes(provenance))
    facts = {
        "status": "failed baseline; completed workload",
        "source_revision": result["source_revision"],
        "inner_passed": False, "supervisor_passed": False,
        "probes": summary["probe_counts"], "probe_failures": summary["probe_failures"],
        "resource_samples": summary["resource_samples"], "command_completions": summary["command_completions"],
        "service_stops": summary["service_stops"], "winner": summary["profile"]["winner_timing"],
        "winner_phases": summary["profile"]["winner_phases"],
        "winner_undo_by_caller_phase": summary["profile"]["winner_undo_by_caller_phase"],
        "clock_spans": {key: summary[key] for key in (
            "inner_monotonic_seconds", "inner_utc_span_seconds",
            "supervisor_monotonic_seconds", "supervisor_utc_span_seconds")},
        "records_with_thread_cpu_above_monotonic": sum(t["thread_cpu_seconds"] > t["wall_seconds"] for t in summary["profile"]["timings"]),
        "derived_lineages": lineages,
    }
    normalized_facts, _ = normalize(json_bytes(facts))
    (destination / "baseline-facts.json").write_bytes(normalized_facts)
    manifest = {
        "files": [{"path": path.relative_to(destination).as_posix(), "bytes": path.stat().st_size,
                   "sha256": sha(path.read_bytes())}
                  for path in sorted(destination.rglob("*")) if path.is_file()]
    }
    (destination / "manifest.json").write_bytes(json_bytes(manifest))
    print(json.dumps({"original_run_files_verified": 919, "public_files": len(manifest["files"]),
                      "command_log_members": len(log_records), "dataset": "failed baseline"}))


if __name__ == "__main__":
    main()
