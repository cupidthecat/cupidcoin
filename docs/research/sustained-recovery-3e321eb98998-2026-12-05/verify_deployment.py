#!/usr/bin/env python3
"""Inspect the separate post-qualification deployment observations offline."""
import gzip
from pathlib import Path
import sys
sys.dont_write_bytecode = True
from publication_common import BINARIES, PACKAGE_SHA256, SOURCE, encoded, parse_json, regular, require, sha


ORIGINALS = {
    "seed-upgrade-3e321eb98998.json": "67ceb2596c5b1607f8bd68452df9950c938ba252e169bbd1ca4f6b5223dfe14a",
    "post-upgrade-peer-check-3e321eb98998/result.json": "716b6234c25f1c5131bd805f14666011922ff59c8cff9b47d60b7150b6bf98f4",
    "post-upgrade-peer-check-3e321eb98998/public-peer-probe.json": "cda97225773f217bba1ee4e2f56489afb1245917bd77c5f19e1d56e5130a5c8a",
    "post-upgrade-peer-check-3e321eb98998/public-peer-probe.stderr": "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
}


def verify(root):
    root = root.resolve()
    checksums = {}
    for line in regular(root, "SHA256SUMS").read_text(encoding="ascii").splitlines():
        digest, name = line.split("  ", 1)
        require(name not in checksums and sha(regular(root, name).read_bytes()) == digest,
                "publication checksum differs: " + name)
        checksums[name] = digest
    observed = set()
    for path in root.rglob("*"):
        require(not path.is_symlink(), "symlink in publication")
        if path.is_file() and path.name != "SHA256SUMS" and "__pycache__" not in path.parts:
            observed.add(path.relative_to(root).as_posix())
    require(observed == set(checksums), "publication inventory differs")
    require(regular(root, ".gitattributes").read_bytes() == b"* -text\n",
            "byte-preserving attributes missing")
    provenance = parse_json(regular(root, "deployment/provenance.json").read_bytes())
    require(provenance["candidate"] == SOURCE and provenance["scope"] == "post-qualification",
            "deployment scope differs")
    base = regular(root, "deployment/qualification-SHA256SUMS.original").read_bytes()
    require(sha(base) == provenance["base_publication_inventory_sha256"],
            "base publication inventory identity differs")
    for line in base.decode("ascii").splitlines():
        digest, name = line.split("  ", 1)
        require(checksums.get(name) == digest, "qualification artifact changed: " + name)
    require({row["source"]: row["original_sha256"] for row in provenance["files"]} == ORIGINALS,
            "original deployment identities differ")
    values = {}
    for row in provenance["files"]:
        raw = regular(root, row["public_path"]).read_bytes()
        require(len(raw) == row["public_bytes"] and sha(raw) == row["public_sha256"],
                "deployment public identity differs")
        payload = gzip.decompress(raw) if row["encoding"] == "gzip" else raw
        require(len(payload) == row["normalized_bytes"] and sha(payload) == row["normalized_sha256"],
                "deployment decoded identity differs")
        if not row["replacements"]:
            require(row["original_sha256"] == row["normalized_sha256"] and
                    row["original_bytes"] == row["normalized_bytes"], "unchanged deployment bytes differ")
        values[row["source"]] = payload
    upgrade = parse_json(values["seed-upgrade-3e321eb98998.json"])
    peer = parse_json(values["post-upgrade-peer-check-3e321eb98998/result.json"])
    probe = parse_json(values["post-upgrade-peer-check-3e321eb98998/public-peer-probe.json"])
    require(not values["post-upgrade-peer-check-3e321eb98998/public-peer-probe.stderr"], "peer stderr is nonempty")
    require(upgrade["source_revision"] == peer["candidate"] == SOURCE and upgrade["network"] == "testnet-v1",
            "deployment source/network differs")
    require(upgrade["passed"] and upgrade["preflight_passed"] and upgrade["backup_complete"],
            "upgrade did not pass")
    require(upgrade["archive_sha256"] == PACKAGE_SHA256 and
            upgrade["candidate_build_info"]["sha256"]["bin/cupidcoin"] == BINARIES["cupidcoin"]["sha256"],
            "deployed package/binary differs")
    require(len(upgrade["commands"]) == 42 and all(row["exit_code"] == 0 for row in upgrade["commands"]),
            "upgrade command outcome differs")
    fields = ("network", "height", "tip", "chainwork", "utxos", "stored_blocks", "mempool", "recovered_tail")
    for key in fields:
        require(upgrade["old_verification"][key] == upgrade["new_verification"][key] ==
                upgrade["verified_state"][key], "clone verification differs: " + key)
    observations = upgrade["observations"]
    require(len(observations) == 5 and all(
        row["properties"]["MainPID"] == upgrade["candidate_pid"] and
        row["properties"]["ActiveState"] == "active" and row["properties"]["SubState"] == "running" and
        row["properties"]["Result"] == "success" and row["properties"]["NRestarts"] == "0"
        for row in observations), "stable service observations differ")
    span = observations[-1]["monotonic_seconds"] - observations[0]["monotonic_seconds"]
    require(240 <= span < 241, "observation span differs")
    require(peer["passed"] and not peer["failures"] and not peer["timed_out"] and
            peer["checker_returncode"] == 0 and peer["report"] == probe, "peer outcome differs")
    require(peer["inputs_before"] == peer["inputs_after"], "peer input binding changed")
    cleanup = peer["process_cleanup"]
    require(not cleanup["actions"] and not cleanup["initial_members"] and not cleanup["members"] and
            not cleanup["errors"] and not peer["scratch_residue_before_removal"] and peer["scratch_removed"],
            "peer cleanup is incomplete")
    require(probe["network"] == "testnet-v1" and probe["status"] == "agreement" and
            probe["distinct_verified_tips"] == 1 and probe["ancestry"]["status"] == "agreement",
            "peer agreement differs")
    require([row["endpoint"] for row in probe["peers"]] ==
            ["45.56.117.237:39454", "3.144.252.148:39454"], "peer endpoint scope differs")
    for row in probe["peers"]:
        require(row["status"] == "complete" and [p["new_blocks"] for p in row["passes"]] == [4, 4, 4, 2],
                "bounded peer transfer differs")
        for key in ("height", "tip", "chainwork"):
            require(row["verified"][key] == upgrade["verified_state"][key], "peer state differs")
    require(all(row["relation"] == "identical" and row["comparison_height"] == 14
                for row in probe["ancestry"]["pairs"]), "ancestry relation differs")
    return {"evidence_consistent": True, "candidate": SOURCE, "scope": "post-qualification",
            "upgrade_commands": 42, "observations": 5, "observation_span_seconds": span,
            "peer_checker_seconds": peer["checker_monotonic_seconds"], "height": 14,
            "limit": "One operator and two IPv4 endpoints; no sustained, independent-operator or IPv6 claim."}


if __name__ == "__main__":
    print(encoded(verify(Path(__file__).resolve().parent)).decode(), end="")

