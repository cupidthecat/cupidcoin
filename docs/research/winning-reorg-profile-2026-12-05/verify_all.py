#!/usr/bin/env python3
"""Inspect both historical focused datasets and their public fixture offline."""
import contextlib
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import re
import sys

sys.dont_write_bytecode = True


def require(value, message):
    if not value:
        raise ValueError(message)


def sha(value):
    return hashlib.sha256(value).hexdigest()


def main():
    require(__debug__, "Historical assertion-based checkers require Python without -O.")
    root = Path(__file__).resolve().parent
    expected = {}
    for line in (root / "SHA256SUMS").read_text(encoding="ascii").splitlines():
        digest, name = line.split("  ", 1)
        rel = Path(name)
        require(not rel.is_absolute() and ".." not in rel.parts and
                name not in expected, "unsafe or duplicate inventory path")
        path = root / rel
        require(path.is_file() and not path.is_symlink() and sha(path.read_bytes()) == digest,
                "public checksum differs: " + name)
        expected[name] = digest
    observed = set()
    for path in root.rglob("*"):
        require(not path.is_symlink(), "symlink in evidence")
        if path.is_file() and path.name != "SHA256SUMS" and "__pycache__" not in path.parts:
            observed.add(path.relative_to(root).as_posix())
    require(set(expected) == observed, "public inventory differs")
    require((root / ".gitattributes").read_bytes() == b"* -text\n" and
            ".gitattributes" in expected, "byte-preserving Git attributes missing")
    layout = json.loads((root / "publication-layout.json").read_bytes())
    require(sha((root / "preparation-manifest.json").read_bytes()) ==
            layout["preparation_manifest_sha256"], "preparation identity differs")
    report = root.parent / layout["report"]["name"]
    require(report.parent == root.parent and report.is_file() and
            sha(report.read_bytes()) == layout["report"]["public_sha256"], "report identity differs")
    require(sha((root / "REPRODUCTION.md").read_bytes()) ==
            layout["reproduction"]["public_sha256"], "reproduction identity differs")
    checks = {}
    for name in ("verify_publication", "verify_corrected_publication", "verify_fixture_publication"):
        spec = importlib.util.spec_from_file_location(name, root / (name + ".py"))
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            module.main()
        checks[name] = output.getvalue().strip()
    links = 0
    for path in (report, root / "REPRODUCTION.md"):
        for target in re.findall(r"\[[^\]]*\]\(([^)]+)\)", path.read_text(encoding="utf-8")):
            if re.match(r"[a-z][a-z0-9+.-]*:", target) or target.startswith("#"):
                continue
            local = target.split("#", 1)[0]
            require(local and (path.parent / local).exists(), "broken relative link: " + target)
            links += 1
    print(json.dumps({
        "evidence_consistent": True, "published_files": len(expected),
        "baseline_qualification_passed": False, "corrected_focused_qualification_passed": True,
        "fixture_export_passed": True, "relative_links_checked": links, "checks": checks,
        "scope": "Offline focused evidence inspection; no node, benchmark, signature or shipping qualification."
    }, indent=2))


if __name__ == "__main__":
    main()

