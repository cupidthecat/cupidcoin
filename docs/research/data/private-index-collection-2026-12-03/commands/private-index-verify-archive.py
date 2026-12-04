#!/usr/bin/env python3
"""Verify retained evidence and stabilize the archive's own verification log."""
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import sys

ROOT = next(parent for parent in Path(__file__).resolve().parents
            if (parent / "CMakeLists.txt").is_file() and (parent / "src/chain.cpp").is_file())
ARCHIVE = ROOT / "docs/research/data/private-index-collection-2026-12-03"
VERIFIER = ARCHIVE / "verify.py"
ASSEMBLER = ROOT / "build/private-index-assemble-archive.py"
roots = json.loads((ARCHIVE / "verification-roots.json").read_text())
command = [sys.executable, "-B", str(VERIFIER), "--require-observed-metrics", "--check-dependencies"]
for kind, option in (("source", "--source-root"), ("binary", "--binary-root")):
    for manifest, directory in sorted(roots[kind].items()):
        command.extend((option, f"{manifest}={directory}"))
self_command = [sys.executable, "-B", str(VERIFIER), "--self-test"]
(ARCHIVE / "verification-commands.json").write_text(json.dumps(
    {"self_test_argv": self_command, "archive_argv": command}, indent=2) + "\n")
shutil.copyfile(Path(__file__), ARCHIVE / "commands/private-index-verify-archive.py")


def run(argv, label):
    result = subprocess.run(argv, capture_output=True, text=True, check=False)
    (ROOT / "build" / f"private-index-{label}.log").write_text(result.stdout)
    (ROOT / "build" / f"private-index-{label}.stderr.txt").write_text(result.stderr)
    (ROOT / "build" / f"private-index-{label}.exit.txt").write_text(str(result.returncode) + "\n")
    if result.returncode != 0 or result.stderr:
        print(result.stdout, end="")
        print(result.stderr, end="", file=sys.stderr)
        raise RuntimeError(f"{label}: verifier failed with exit {result.returncode}")
    return result.stdout


self_output = run(self_command, "archive-self-test")
if "52 rejected negative controls." not in self_output:
    raise RuntimeError("Unexpected verifier self-test count")
(ARCHIVE / "archive-self-test.log").write_text(self_output)
(ARCHIVE / "archive-self-test.exit.txt").write_text("0\n")
(ARCHIVE / "archive-self-test.stderr.txt").write_text("")
assembler = runpy.run_path(str(ASSEMBLER), run_name="archive_assembler")

# The first pass verifies the evidence before its own result is added. Later
# passes include that result in SHA256SUMS. The printed file count then settles.
for attempt in range(1, 5):
    assembler["hashes"]()
    output = run(command, f"archive-verifier-{attempt}")
    previous = (ARCHIVE / "archive-verifier.log").read_text() if (ARCHIVE / "archive-verifier.log").exists() else None
    if previous == output:
        print(output, end="")
        print(f"Archive frozen: full verification log and manifest agree after {attempt} passes.")
        break
    (ARCHIVE / "archive-verifier.log").write_text(output)
    (ARCHIVE / "archive-verifier.exit.txt").write_text("0\n")
    (ARCHIVE / "archive-verifier.stderr.txt").write_text("")
    summary = json.loads((ARCHIVE / "validation-summary.json").read_text())
    summary["archive_verification"]["result"] = "passed"
    summary["archive_verification"]["self_test_result"] = "passed"
    summary["archive_verification"]["source_catalogs_verified"] = sorted(roots["source"])
    summary["archive_verification"]["binary_catalogs_verified"] = sorted(roots["binary"])
    summary["archive_verification"]["dependency_catalogs_verified"] = True
    (ARCHIVE / "validation-summary.json").write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n")
else:
    raise RuntimeError("Archive verification log did not stabilize")
