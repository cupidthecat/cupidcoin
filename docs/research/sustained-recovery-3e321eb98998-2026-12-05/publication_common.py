#!/usr/bin/env python3
"""Shared, offline-only publication helpers. No subprocess, network or node API."""
import gzip
import hashlib
import io
import json
import math
from pathlib import Path, PurePosixPath
import stat

SOURCE = "3e321eb98998db10019da058881cd97ea0348ef8"
TREE = "81e6b08b5eceb6ff1939cbd2c691c710f8669598"
EPOCH = 1796533493
SPEC_SHA256 = "79ab5c176bb7d86ca091594e4d33dd624f9b9fbf2d768ea42c0098d2c2bbc798"
CONTROLS = {
    "PLAN.md": "83b60293e7423a5706084fb8ebc162719d7e7b94345246d3fc84072e56bef5de",
    "qualify_extended_recovery.py": "5d4c348220886cae2d22238ac1f0be920c8096d9db69b3ab06b2a6d6ed9adb41",
    "supervise_extended_recovery.py": "59789f4bf3df04c5c7cfa0afa88bd00629f57f15beb6686c696a2fe228726de1",
    "qualification_inputs.py": "283a42b951e1777a4758b647f1832ca3f341147e666608039ea4eaadc7aed692",
    "BASELINE-CONTROLS.json": "303aac7c1125631ccd182dc064841b6e2c6b7f33ee2a18e6c2cb0d05eb76ec9c",
}
CRITERIA = {
    "probe_seconds": 2.0, "probe_timeout_seconds": 5,
    "initial_recovery_seconds": 300, "cold_repair_seconds": 180,
    "batch_convergence_seconds": 60, "minimum_window_seconds": 300,
    "maximum_window_seconds": 450, "stop_seconds": 10,
    "max_process_rss_bytes": 512 * 1024 * 1024,
    "max_disposable_bytes": 4 * 1024 ** 3,
    "preparation_seconds": 900, "whole_trial_seconds": 2700,
}
BINARIES = {
    "cupidcoin": {"sha256": "5e2301ed88fbae38aa581539de2398bf53c68ad1578f38bdef148dcf76cd7135", "bytes": 9752632},
    "cupidcoin-history": {"sha256": "e98c36ddd9ae7b667537c0562499ce993f5756c68fd56e645dc1630545734303", "bytes": 9156712},
}
PACKAGE_SHA256 = "bb2847f6c52f5c239ebf5aed0f964429060cdf1e6b5d320b370946c3b4b8165b"
SUBJECTS = {
    "cupidcoin-testnet-v1-linux-x86_64-3e321eb98998.tar.gz": PACKAGE_SHA256,
    "cupidcoin-testnet-v1-linux-aarch64-3e321eb98998.tar.gz": "a32f476afea1d8d46121758171cdcf425548ddcd5e24f706b479b98a86d2b315",
    "cupidcoin-testnet-wallet_0.1.0~testnet.1796533493+git3e321eb98998_amd64.deb": "aa2959ed3550a48d1bf72ef3ecd606b2b48b56678a1b5bb6550f0c2a04317653",
    "cupidcoin-testnet-wallet_0.1.0~testnet.1796533493+git3e321eb98998_arm64.deb": "3a30670e0ceaab14a701f8661c56e5a1328cdc491abae3a3d7e272213e591759",
}
HISTORICAL_FAILURE = {
    "candidate": "4d3ed9ecc194ddd6a1c82a69c311ee5115038c70",
    "completed": True, "passed": False,
    "result_sha256": "26cbb5b6efeae79711f0d67c9eadab6a0392bc0f5e080b1e411d74fddc8cb0b0",
    "supervision_sha256": "358857afa0a2d1a85113fff1efe7e1cec7fcc1cd68cfa5283ac610dcfed8dd6c",
}
FIXED_RUN_FILES = {
    "result.json", "partial-result.json", "events.jsonl", "execution-spec.json",
    "release-package-identity.json", "package-attestation.jsonl",
    "retained-bundle-verification.json", "REVIEW_NOTES.md",
    "final-reference.archive", "final-recovered.archive", *CONTROLS,
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def encoded(value):
    return (json.dumps(value, indent=2, allow_nan=False) + "\n").encode()


def parse_json(data):
    def pairs(items):
        result = {}
        for key, value in items:
            require(key not in result, "duplicate JSON key: " + key)
            result[key] = value
        return result
    def reject_constant(value):
        raise ValueError("non-finite JSON constant: " + value)
    return json.loads(data, object_pairs_hook=pairs, parse_constant=reject_constant)


def relative(value):
    require(isinstance(value, str) and value and "\\" not in value and "\x00" not in value,
            "invalid relative path")
    path = PurePosixPath(value)
    require(not path.is_absolute() and value == path.as_posix() and
            all(part not in (".", "..") for part in path.parts), "unsafe relative path: " + value)
    return path


def regular(root, value):
    rel = relative(value)
    root = Path(root).resolve()
    current = root
    for part in rel.parts:
        current = current / part
        require(not current.is_symlink(), "symlink input: " + value)
    require(current.resolve().is_relative_to(root) and
            stat.S_ISREG(current.stat().st_mode), "not an ordinary file: " + value)
    return current


def identity(root, record):
    require(isinstance(record, dict) and isinstance(record.get("bytes"), int) and
            record["bytes"] >= 0 and isinstance(record.get("sha256"), str) and
            len(record["sha256"]) == 64, "unbound input identity")
    data = regular(root, record["source"]).read_bytes()
    require(len(data) == record["bytes"] and sha(data) == record["sha256"],
            "bound input changed: " + record["source"])
    return data


def compressed(data):
    output = io.BytesIO()
    with gzip.GzipFile(filename="", fileobj=output, mode="wb", compresslevel=6, mtime=0) as stream:
        stream.write(data)
    return output.getvalue()


def finite(value):
    return isinstance(value, (int, float)) and not isinstance(value, bool) and math.isfinite(value)


def source_references(value):
    """Yield exact frozen file references; do not discover arbitrary directories."""
    if isinstance(value, dict):
        if {"path", "bytes", "sha256"}.issubset(value):
            yield value
        for item in value.values():
            yield from source_references(item)
    elif isinstance(value, list):
        for item in value:
            yield from source_references(item)


def require_closed_binding(binding):
    require(binding.get("schema_version") == 1 and
            binding.get("state") == "closed-independently-reconciled",
            "publication is held: closed evidence has not been bound")
    require(binding.get("candidate") == SOURCE and
            binding.get("execution_spec_sha256") == SPEC_SHA256, "candidate/spec binding differs")
    relative(binding["run_relative"])
    require(set(binding["records"]) == {"result", "supervision", "summary", "catalog", "review"},
            "closed record bindings are incomplete")
    require(binding.get("independent_reconciliation_accepted") is True and
            isinstance(binding.get("review_reference"), str) and binding["review_reference"].strip(),
            "independent reconciliation is unbound")
    outcome = binding["reviewed_outcome"]
    require(all(type(outcome.get(key)) is bool for key in
                ("completed", "inner_passed", "supervisor_passed")) and
            isinstance(outcome.get("failures"), list), "reviewed outcome is unbound")

