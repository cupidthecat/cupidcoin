#!/usr/bin/env python3
"""Check retained evidence without executing packages or verifying signatures."""

import argparse
import base64
import hashlib
import json
from pathlib import Path


REVISION = "4d3ed9ecc194ddd6a1c82a69c311ee5115038c70"
PARENT = "3c3df9dfc4aee1f981278a643dd8a3fcf9360441"
ROOT = Path(__file__).resolve().parent


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read_json(relative):
    return json.loads((ROOT / relative).read_text(encoding="utf-8"))


def check_run(run, revision, count):
    require((run["headSha"], run["status"], run["conclusion"]) ==
            (revision, "completed", "success"), "Workflow identity or result differs")
    require(len(run["jobs"]) == count, "Unexpected workflow job count")
    require(all((job["status"], job["conclusion"]) == ("completed", "success")
                for job in run["jobs"]), "A workflow job did not pass")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-dir", type=Path,
                        help="optionally hash the recorded candidate scripts and workflows")
    args = parser.parse_args()
    manifest = {}
    for line in (ROOT / "SHA256SUMS").read_text(encoding="ascii").splitlines():
        digest, name = line.split("  ", 1)
        path = (ROOT / name).resolve()
        require(path.is_relative_to(ROOT) and path.is_file(), "Invalid evidence path")
        require(name not in manifest and sha256(path) == digest, "Evidence checksum differs: " + name)
        manifest[name] = digest
    files = {p.relative_to(ROOT).as_posix() for p in ROOT.rglob("*") if p.is_file()
             and p != ROOT / "SHA256SUMS" and "__pycache__" not in p.parts}
    require(files == set(manifest), "Evidence inventory differs")

    provenance = read_json("provenance.json")
    require(provenance["source_revision"] == REVISION, "Provenance revision differs")
    for record in provenance["copied_files"]:
        require(sha256(ROOT / record["published"]) == record["published_sha256"],
                "Published provenance digest differs")
        if record["transformation"] == "none":
            require(record["original_sha256"] == record["published_sha256"],
                    "An unchanged copy has differing hashes")
        elif record["transformation"] == "CRLF to LF":
            original = (ROOT / record["published"]).read_bytes().replace(b"\n", b"\r\n")
            require(hashlib.sha256(original).hexdigest() == record["original_sha256"],
                    "Original newline-normalized digest differs")
    for record in provenance["collected_workflow_results"]:
        require(sha256(ROOT / record["file"]) == record["sha256"], "Collected result digest differs")

    source = read_json("source-identities.json")
    require(sha256(ROOT / "source-identities.json") == provenance["source_identities_sha256"],
            "Source identity digest differs")
    require(source["source_revision"] == REVISION and source["source_date_epoch"] == 1796524149,
            "Source identity differs")
    for comparison in source["comparisons"]:
        require(comparison["candidate_revision"] == REVISION and
                comparison["all_other_tracked_paths_identical"] and
                len(comparison["changed_paths"]) == 7 and
                all(p.startswith("docs/") for p in comparison["changed_paths"]),
                "Source comparison differs")
    if args.source_dir:
        for record in source["files"]:
            require(sha256(args.source_dir / record["path"]) == record["sha256"],
                    "Source file differs: " + record["path"])

    receipt = read_json("verified-packages.json")
    require((receipt["source_revision"], receipt["source_ref"], receipt["deny_self_hosted_runners"]) ==
            (REVISION, "refs/heads/main", True), "Package verification constraints differ")
    subjects = receipt["subjects"]
    require(len(subjects) == 4 and len({s["sha256"] for s in subjects}) == 4,
            "Expected four distinct package subjects")
    environment = read_json("verification-environment.json")
    bundles = {b["file"]: b["sha256"] for b in environment["downloaded_attestation_bundles"]}
    retained = read_json("retained-bundle-verification.json")
    require((retained["source_revision"], retained["source_ref"], retained["deny_self_hosted_runners"]) ==
            (REVISION, "refs/heads/main", True), "Retained-bundle verification constraints differ")
    require([{key: item[key] for key in ("file", "sha256", "signer_workflow")}
             for item in retained["subjects"]] == subjects, "Retained-bundle receipt subjects differ")
    for item in retained["subjects"]:
        require(bundles[item["bundle"]] == item["bundle_sha256"], "Retained-bundle receipt hash differs")
    verifier = next(r for r in source["files"] if r["path"] == "contrib/verify-testnet-release.py")
    require(environment["verifier_sha256"] == verifier["sha256"], "Verifier source differs")
    for subject in subjects:
        bundle_name = "sha256-" + subject["sha256"] + ".jsonl"
        bundle_path = ROOT / "attestations" / bundle_name
        require(sha256(bundle_path) == bundles[bundle_name], "Signed bundle bytes differ")
        rows = [json.loads(line) for line in bundle_path.read_text().splitlines() if line]
        require(len(rows) == 1, "Expected one retained statement per bundle")
        statement = json.loads(base64.b64decode(rows[0]["dsseEnvelope"]["payload"], validate=True))
        require(any(s["name"] == subject["file"] and s["digest"]["sha256"] == subject["sha256"]
                    for s in statement["subject"]), "Bundle subject differs")
        build = statement["predicate"]["buildDefinition"]
        workflow = build["externalParameters"]["workflow"]
        require(workflow["ref"] == "refs/heads/main" and
                workflow["repository"] == "https://github.com/cupidthecat/cupidcoin" and
                subject["signer_workflow"] == "cupidthecat/cupidcoin/" + workflow["path"],
                "Bundle workflow identity differs")
        require(build["internalParameters"]["github"]["runner_environment"] == "github-hosted" and
                any(d["digest"].get("gitCommit") == REVISION for d in build["resolvedDependencies"]),
                "Bundle source or runner differs")

    package_runs = read_json("package-workflows.json")
    check_run(package_runs["node"], REVISION, 3)
    check_run(package_runs["wallet"], REVISION, 5)
    check_run(read_json("workflows/core.json"), REVISION, 3)
    check_run(read_json("workflows/windows-wallet.json"), PARENT, 1)
    check_run(read_json("workflows/macos-wallet.json"), PARENT, 2)

    reports = [read_json(path) for path in (
        "local-x86-package-qualification.json", "node/linux-x86_64/qualification.json",
        "node/linux-aarch64/qualification.json", "wallet/wallet-install-amd64/qualification.json",
        "wallet/wallet-install-arm64/qualification.json")]
    flags = ("verified_without_commitment", "verified_with_commitment", "rejected_wrong_commitment",
             "restored_and_node_verified", "disk_verified_without_commitment", "disk_verified_with_commitment",
             "disk_rejected_wrong_commitment", "disk_scratch_clean", "disk_location_matches",
             "rejected_wrong_body_checksum", "recovered_source_body")
    for report in reports:
        require(report["source_revision"] == REVISION and report["package_layout"] == 2,
                "Qualification revision or layout differs")
        require(report["verified_genesis"] == reports[0]["verified_genesis"], "Genesis identities differ")
        history = report["history_archive"]
        require(history["profile"] == "regtest" and history["block_records"] == 3 and
                all(history[flag] is True for flag in flags), "History qualification did not pass")
    identities = read_json("package-internal-identities.json")
    for machine, report in (("x86_64", reports[1]), ("aarch64", reports[2])):
        require(identities[machine]["source_revision"] == REVISION, "Internal package revision differs")
        require(all(identities[machine]["sha256"][name] == digest
                    for name, digest in report["binary_sha256"].items()), "Hosted binary identity differs")
    execution = read_json("local-execution.json")
    require(execution["source_revision"] == REVISION and execution["probe_exit_code"] == 0 and
            execution["independent_operators"] is False, "Local execution result differs")
    require(execution["binary_sha256"] == reports[0]["binary_sha256"] == reports[1]["binary_sha256"],
            "Executed binary identities differ")
    probe = read_json("public-peer-probe.json")
    require(probe["network"] == "testnet-v1" and probe["status"] == "agreement" and
            probe["distinct_verified_tips"] == 1 and len(probe["peers"]) == 2,
            "Public observation differs")
    require({p["endpoint"] for p in probe["peers"]} == {"45.56.117.237:39454", "3.144.252.148:39454"},
            "Observed endpoints differ")
    for peer in probe["peers"]:
        require(peer["status"] == "complete" and peer["verified"]["height"] == 14 and
                int(peer["verified"]["chainwork"], 16) == 0x329dd and
                [p["new_blocks"] for p in peer["passes"]] == [4, 4, 4, 2], "Peer completion differs")
    require(probe["peers"][0]["verified"] == probe["peers"][1]["verified"] and
            probe["ancestry"]["status"] == "agreement" and
            len(probe["ancestry"]["pairs"]) == 1 and probe["ancestry"]["pairs"][0]["relation"] == "identical",
            "Observed ancestry differs")
    require((ROOT / "public-peer-probe.stderr").read_bytes() == b"", "Probe stderr was not empty")
    print(f"Checked {len(manifest)} file hashes, four package subject payloads, five qualification reports, "
          "five successful workflows and two matching peer observations.")
    print("No package execution or cryptographic signature verification was performed by this checker.")


if __name__ == "__main__":
    main()
