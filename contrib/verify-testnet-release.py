#!/usr/bin/env python3
"""Verify the four downloaded testnet packages against one source revision."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys


REPO = "cupidthecat/cupidcoin"
NODE_WORKFLOW = "testnet-packages.yml"
WALLET_WORKFLOW = "testnet-wallet-packages.yml"


def digest(path):
    with path.open("rb") as stream:
        hasher = hashlib.sha256()
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            hasher.update(chunk)
        return hasher.hexdigest()


def package(directory, pattern, suffix):
    candidates = list(directory.glob(f"*{suffix}"))
    if (len(candidates) != 1 or not re.fullmatch(pattern, candidates[0].name)
            or candidates[0].is_symlink() or not candidates[0].is_file()):
        raise ValueError(f"{directory}: expected exactly one matching package")
    path = candidates[0]
    manifest = directory / "SHA256SUMS"
    if manifest.is_symlink() or not manifest.is_file():
        raise ValueError(f"{directory}: missing regular SHA256SUMS")
    line = manifest.read_text(encoding="ascii").splitlines()
    match = (re.fullmatch(r"([0-9a-f]{64})  (?:\./)?" + re.escape(path.name), line[0])
             if len(line) == 1 else None)
    if not match or digest(path) != match[1]:
        raise ValueError(f"{path}: package checksum does not match manifest")
    return path, match[1]


def check_verified_subject(output, name, expected_digest):
    """Require the filename and digest in the same verified statement subject."""
    try:
        results = json.loads(output)
    except ValueError as error:
        raise ValueError("invalid attestation verification JSON") from error
    if not isinstance(results, list) or not results:
        raise ValueError("no verified attestations")

    matched = False
    for result in results:
        try:
            subjects = result["verificationResult"]["statement"]["subject"]
        except (KeyError, TypeError) as error:
            raise ValueError("invalid verified attestation statement") from error
        if not isinstance(subjects, list) or not subjects:
            raise ValueError("invalid verified attestation subjects")
        for subject in subjects:
            if (not isinstance(subject, dict) or not isinstance(subject.get("name"), str)
                    or not isinstance(subject.get("digest"), dict)):
                raise ValueError("invalid verified attestation subject")
            sha256 = subject["digest"].get("sha256")
            if not isinstance(sha256, str) or not re.fullmatch(r"[0-9a-f]{64}", sha256):
                raise ValueError("invalid verified subject SHA-256")
            if subject["name"] == name and sha256 == expected_digest:
                matched = True
    if not matched:
        raise ValueError(f"{name}: no verified subject binds the filename to its SHA-256")


def verify(path, expected_digest, revision, workflow):
    signer = f"{REPO}/.github/workflows/{workflow}"
    result = subprocess.run(
        ["gh", "attestation", "verify", str(path.resolve()), "--repo", REPO,
         "--signer-workflow", signer, "--source-ref", "refs/heads/main",
         "--source-digest", revision, "--deny-self-hosted-runners", "--format", "json"],
        capture_output=True, text=True, check=False,
    )
    if result.returncode:
        raise ValueError(f"{path}: attestation rejected: {result.stderr.strip() or result.stdout.strip()}")
    check_verified_subject(result.stdout, path.name, expected_digest)
    if digest(path) != expected_digest:
        raise ValueError(f"{path}: bytes changed during verification")
    return {"file": path.name, "sha256": expected_digest, "signer_workflow": signer}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, epilog=(
        "Use separate, private directories from gh run download for the node and wallet workflows. "
        "Keep the downloaded files unchanged during verification. The receipt covers the four "
        "attested packages, not separate qualification reports or independent rebuilds."))
    parser.add_argument("--revision", required=True, help="full approved Git commit")
    parser.add_argument("--node-dir", required=True, type=Path, help="contains linux-x86_64 and linux-aarch64")
    parser.add_argument("--wallet-dir", required=True, type=Path, help="contains wallet-amd64 and wallet-arm64")
    args = parser.parse_args(argv)
    if not re.fullmatch(r"[0-9a-f]{40}", args.revision):
        parser.error("--revision must be a full lowercase Git commit ID")
    short = args.revision[:12]
    try:
        inputs = []
        for machine in ("x86_64", "aarch64"):
            path, checksum = package(args.node_dir / f"linux-{machine}",
                                     rf"cupidcoin-testnet-v1-linux-{machine}-{short}\.tar\.gz",
                                     ".tar.gz")
            inputs.append((path, checksum, NODE_WORKFLOW))
        for arch in ("amd64", "arm64"):
            path, checksum = package(args.wallet_dir / f"wallet-{arch}",
                                     rf"cupidcoin-testnet-wallet_[0-9]+\.[0-9]+\.[0-9]+~testnet\.[0-9]+\+git{short}_{arch}\.deb",
                                     ".deb")
            inputs.append((path, checksum, WALLET_WORKFLOW))
        if len({checksum for _, checksum, _ in inputs}) != len(inputs):
            raise ValueError("expected four distinct package SHA-256 digests")
        subjects = [verify(path, checksum, args.revision, workflow)
                    for path, checksum, workflow in inputs]
    except (OSError, ValueError) as error:
        print(error, file=sys.stderr)
        return 1
    print(json.dumps({"source_revision": args.revision, "source_ref": "refs/heads/main",
                      "deny_self_hosted_runners": True, "subjects": subjects}, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
