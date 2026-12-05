#!/usr/bin/env python3
"""Check a stopped-node indexed archive round trip on explicitly selected testnet peers."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def run(*args, raw=False):
    result = subprocess.run([str(arg) for arg in args], check=True, text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
    return result.stdout.strip() if raw else json.loads(result.stdout)


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            sha.update(chunk)
    return sha.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("source_peer")
    parser.add_argument("comparison_peer")
    args = parser.parse_args()
    core = args.build.resolve() / "cupidcoin"
    history = args.build.resolve() / "cupidcoin-history"
    profile = "testnet-v1"
    if args.source_peer == args.comparison_peer:
        parser.error("select distinct peer endpoints")

    with tempfile.TemporaryDirectory(prefix="cupid-testnet-archive-") as tmp:
        root = Path(tmp)
        scratch = root / "scratch"
        scratch.mkdir(mode=0o700)
        source, comparison, restored = (root / name for name in ("source", "comparison", "restored"))

        def node(directory, *command):
            return run(core, "--network", profile, "--datadir", directory, *command)

        def sync(directory, peer):
            return node(directory, "sync", peer, "--max-blocks", 256,
                        "--max-bytes", 8388608, "--max-time-ms", 15000)

        source_sync = sync(source, args.source_peer)
        comparison_sync = sync(comparison, args.comparison_peer)
        selected = node(source, "verify")
        compared = node(comparison, "verify")
        if selected["height"] == 0 or selected["tip"] != compared["tip"]:
            raise RuntimeError("bounded sync did not obtain a nonempty common selected tip")
        node(source, "enable-branch-state")
        indexed = root / "indexed.bin"
        resident = root / "resident.bin"
        exported = run(history, "export-disk", profile, source, indexed, scratch)
        reference = run(history, "export", profile, source, resident)
        if (exported != reference or digest(indexed) != digest(resident) or
                any(scratch.iterdir())):
            raise RuntimeError("indexed export disagrees with resident export or left scratch data")
        recovered = run(history, "restore-disk", profile, indexed, restored, exported["commitment"])
        restored_report = node(restored, "verify")
        source_anchor = run(core, "--network", profile, "--datadir", source, "restart-anchor", raw=True)
        restored_anchor = run(core, "--network", profile, "--datadir", restored, "restart-anchor", raw=True)
        if recovered != exported or source_anchor != restored_anchor or any(
                restored_report[field] != selected[field] for field in
                ("network", "height", "tip", "chainwork", "utxos", "stored_blocks")):
            raise RuntimeError("indexed restore disagrees with source")
        print(json.dumps({"network": profile, "source_peer": args.source_peer,
                          "comparison_peer": args.comparison_peer, "source_sync": source_sync,
                          "comparison_sync": comparison_sync, "source_verified": selected,
                          "comparison_verified": compared, "export": exported, "restore": recovered,
                          "restored_verified": restored_report, "restart_anchor": source_anchor,
                          "archive_sha256": digest(indexed), "resident_archive_sha256": digest(resident),
                          "binary_sha256": {"cupidcoin": digest(core), "cupidcoin-history": digest(history)},
                          "scratch_empty": True}, indent=2))


if __name__ == "__main__":
    main()
