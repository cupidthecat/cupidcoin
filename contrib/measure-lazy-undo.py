#!/usr/bin/env python3
"""Compare lazy undo with a baseline using disposable, identical signed histories."""
import argparse
import csv
import hashlib
import io
import json
import pathlib
import shutil
import subprocess
import tempfile


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def run(binary, *args):
    return subprocess.check_output([str(binary), *map(str, args)], text=True)


def disk_bytes(directory):
    return sum(path.stat().st_size for path in directory.rglob("*") if path.is_file())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--baseline-build", type=pathlib.Path, required=True)
    parser.add_argument("--candidate-build", type=pathlib.Path, required=True)
    parser.add_argument("--baseline-source", type=pathlib.Path, required=True)
    parser.add_argument("--candidate-source", type=pathlib.Path, required=True)
    parser.add_argument("--baseline-revision", help="Revision label for externally managed worktrees")
    parser.add_argument("--candidate-revision", help="Revision label for externally managed worktrees")
    parser.add_argument("--blocks", type=int, nargs="+", default=[256, 1024, 2048])
    parser.add_argument("--output", type=pathlib.Path, required=True)
    options = parser.parse_args()
    builds = {"baseline": options.baseline_build.resolve(),
              "candidate": options.candidate_build.resolve()}
    sources = {"baseline": options.baseline_source.resolve(),
               "candidate": options.candidate_source.resolve()}
    revisions = {"baseline": options.baseline_revision, "candidate": options.candidate_revision}
    binary_names = ["block_body_bench", "block_body_alloc_bench", "staged_fork_bench"]
    result = {
        "method": "One sample per phase in a fresh process; copied fixtures, uncontrolled OS cache.",
        "sources": {},
        "binaries_sha256": {},
        "histories": [],
        "fork_imports": {},
    }
    for label, build in builds.items():
        source = sources[label]
        result["sources"][label] = {
            "head": revisions[label] or run("git", "-C", source, "rev-parse", "HEAD").strip(),
            "files_sha256": {
                file: digest(source / file)
                for file in ["src/chain.cpp", "src/chainstate.cpp", "include/cupid/chain.hpp",
                             "src/persistent_undo.cpp", "src/persistent_undo.hpp",
                             "benchmarks/block_body_bench.cpp", "benchmarks/staged_fork_bench.cpp"]
                if (source / file).exists()
            },
        }
        result["binaries_sha256"][label] = {name: digest(build / name) for name in binary_names}
    with tempfile.TemporaryDirectory(prefix="cupid-lazy-undo-") as temporary:
        root = pathlib.Path(temporary)
        for blocks in options.blocks:
            fixture = root / f"fixture-{blocks}"
            prepare = json.loads(run(builds["baseline"] / "block_body_bench",
                                     "--mode", "prepare", "--directory", fixture,
                                     "--blocks", blocks, "--spends", 8))
            row = {"fixture": prepare["fixture"], "fixture_disk_bytes": disk_bytes(fixture), "runs": []}
            for label, build in builds.items():
                for name, modes in [("block_body_bench", ["open"]),
                                    ("block_body_alloc_bench", ["open", "verify", "reindex"])]:
                    for mode in modes:
                        copied = root / f"{blocks}-{label}-{name}-{mode}"
                        shutil.copytree(fixture, copied)
                        metadata = result["sources"][label]
                        measured = json.loads(run(build / name, "--mode", mode,
                                                  "--directory", copied,
                                                  "--source-revision", metadata["head"],
                                                  "--source-sha256",
                                                  metadata["files_sha256"]["benchmarks/block_body_bench.cpp"]))
                        if not measured["state_checks_passed"] or measured["fixture"] != prepare["fixture"]:
                            raise RuntimeError("benchmark changed fixture identity")
                        row["runs"].append({"variant": label, "binary": name, "mode": mode,
                                            "disk_bytes_after": disk_bytes(copied), "report": measured})
                        shutil.rmtree(copied)  # Only the fresh temporary copy created above.
            result["histories"].append(row)
            print(f"Compared {blocks} signed blocks", flush=True)
        for label, build in builds.items():
            rows = list(csv.DictReader(io.StringIO(run(build / "staged_fork_bench"))))
            result["fork_imports"][label] = rows
    with options.output.open("x", encoding="utf-8") as output:
        json.dump(result, output, indent=2)
        output.write("\n")


if __name__ == "__main__":
    main()
