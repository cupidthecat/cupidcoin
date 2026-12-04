#!/usr/bin/env python3
"""Compare fresh-process startup on identical authenticated signed histories."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--blocks", nargs="+", type=int, default=[256, 1024])
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--spends", type=int, default=8)
    parser.add_argument("--revision", help="source revision for cross-host worktree builds")
    parser.add_argument("--disk-selected", action="store_true", help="include experimental disk-selected startup")
    parser.add_argument("--indexed-metadata", action="store_true",
                        help="include indexed entry, arrival and active metadata with disk-selected state and controls")
    parser.add_argument("--grow-state", action="store_true", help="retain one extra output per signed spend")
    args = parser.parse_args()
    if args.repeats < 1 or not 1 <= args.spends <= 16 or any(not 1 <= n <= 16384 for n in args.blocks):
        parser.error("invalid repeat count or fixture size")
    repo = Path(__file__).resolve().parent.parent
    revision = args.revision or subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, text=True).strip()
    source = hashlib.sha256((repo / "benchmarks/block_body_bench.cpp").read_bytes()).hexdigest()
    binary = args.binary.resolve(strict=True)
    binary_hash = hashlib.file_digest(binary.open("rb"), "sha256").hexdigest()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    samples = []
    with tempfile.TemporaryDirectory(prefix="cupid-restart-bench-") as temporary:
        for count in args.blocks:
            directory = Path(temporary) / str(count)

            def run(mode, extra=()):
                command = [str(binary), "--mode", mode, "--directory", str(directory),
                           "--source-revision", revision, "--source-sha256", source, *extra]
                result = json.loads(subprocess.check_output(command, text=True))
                samples.append(result)
                print(f"{count} blocks: {mode}", flush=True)

            run("prepare-authenticated", ("--blocks", str(count), "--spends", str(args.spends),
                                         "--grow-state", "1" if args.grow_state else "0"))
            modes = ["open", "open-half-anchor", "open-anchored"]
            if args.disk_selected or args.indexed_metadata:
                modes += ["open-disk-selected", "open-disk-selected-anchor"]
            if args.indexed_metadata:
                modes += ["open-indexed-metadata", "open-indexed-metadata-anchor"]
            for _ in range(args.repeats):
                for mode in modes:
                    run(mode)
    with args.output.open("x", encoding="utf-8") as out:
        json.dump({"binary_sha256": binary_hash, "samples": samples}, out, indent=2)
        out.write("\n")


if __name__ == "__main__":
    main()
