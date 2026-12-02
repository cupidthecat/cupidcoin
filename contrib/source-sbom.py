#!/usr/bin/env python3
"""Write the CycloneDX inventory for the pinned node and test inputs."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import sys


ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / "docs/source-sbom.cdx.json"


def match_one(pattern, text):
    values = re.findall(pattern, text, re.MULTILINE)
    if len(values) != 1:
        raise ValueError(f"expected one source pin matching {pattern!r}, found {len(values)}")
    return values[0]


def source(ref, name, version, url, algorithm, digest, *, kind="library", scope="required"):
    if not re.fullmatch(r"[0-9a-f]{64}", digest):
        raise ValueError(f"invalid archive digest for {name}")
    return {
        "type": kind, "bom-ref": ref, "name": name, "version": version, "scope": scope,
        "hashes": [{"alg": algorithm, "content": digest}],
        "externalReferences": [{"type": "distribution", "url": url}],
    }


def build_inventory():
    version = match_one(r"^project\(CupidCoin VERSION ([\d.]+) LANGUAGES", (ROOT / "CMakeLists.txt").read_text())
    components = []
    for name, algorithm in [("openssl", "SHA-256"), ("sqlite", "SHA3-256")]:
        script = (ROOT / f"contrib/build-{name}.sh").read_text()
        url = match_one(r"^\s*(https://\S+\.tar\.gz)\s", script)
        digest = match_one(r"^expected=([0-9a-f]+)$", script)
        if name == "openssl":
            release = match_one(r"/openssl-([\d.]+)\.tar\.gz$", url)
        else:
            number = int(match_one(r"/sqlite-autoconf-(\d+)\.tar\.gz$", url))
            parts = [number // 1000000, number // 10000 % 100, number // 100 % 100]
            if number % 100:
                parts.append(number % 100)
            release = ".".join(map(str, parts))
        components.append(source(name, name, release, url, algorithm, digest))

    # Loading the preparation module resolves its archive URL from its revision.
    # Its download and extraction code runs only through its own main entry point.
    oracle = runpy.run_path(str(ROOT / "contrib/prepare-mldsa-test.py"))
    components.append(source("oracle", "mldsa-native", oracle["REVISION"], oracle["URL"],
                             "SHA-256", oracle["SHA256"], scope="excluded"))
    manifest = json.loads((ROOT / "tests/data/mldsa65_vectors.json").read_text())
    fixture_path = "tests/data/mldsa65_vectors.bin"
    fixture_hash = hashlib.sha256((ROOT / fixture_path).read_bytes()).hexdigest()
    if fixture_hash != manifest["sha256"]:
        raise ValueError("ML-DSA fixture digest differs from its manifest")
    components.append({
        "type": "file", "bom-ref": "fixture", "name": fixture_path, "scope": "excluded",
        "version": manifest["format"], "hashes": [{"alg": "SHA-256", "content": fixture_hash}],
    })
    inputs = []
    for item in manifest["sources"]:
        revision = match_one(r"githubusercontent\.com/[^/]+/[^/]+/([0-9a-f]{40})/", item["url"])
        inputs.append(item["name"])
        components.append(source(item["name"], item["name"], revision, item["url"], "SHA-256",
                                 item["sha256"], kind="file", scope="excluded"))

    components.append({"type": "application", "bom-ref": "tests", "name": "CupidCoin ML-DSA tests",
                       "version": version, "scope": "excluded"})
    addresses = runpy.run_path(str(ROOT / "contrib/address-vectors.py"))
    address_inputs = []
    for filename, digest in addresses["PINS"].items():
        ref = "bech32-" + filename
        address_inputs.append(ref)
        revision = addresses["REVISION"]
        url = f"https://raw.githubusercontent.com/sipa/bech32/{revision}/ref/python/{filename}"
        components.append(source(ref, filename, revision, url, "SHA-256", digest, kind="file", scope="excluded"))
    address_fixture = "tests/data/address-vectors.txt"
    address_digest = hashlib.sha256((ROOT / address_fixture).read_bytes()).hexdigest()
    components.append({"type": "file", "bom-ref": "address-fixture", "name": address_fixture, "scope": "excluded",
                       "hashes": [{"alg": "SHA-256", "content": address_digest}]})
    components.append({"type": "application", "bom-ref": "address-tests", "name": "CupidCoin address tests",
                       "version": version, "scope": "excluded"})
    return {
        "bomFormat": "CycloneDX", "specVersion": "1.6", "version": 1,
        "metadata": {
            "lifecycles": [{"phase": "pre-build"}],
            "component": {"type": "application", "bom-ref": "core", "name": "CupidCoin",
                          "version": version, "licenses": [{"license": {"id": "MIT"}}]},
        },
        "components": components,
        "dependencies": [
            {"ref": "core", "dependsOn": ["openssl", "sqlite"]},
            {"ref": "tests", "dependsOn": ["core", "oracle", "fixture"]},
            {"ref": "fixture", "dependsOn": inputs},
            {"ref": "address-fixture", "dependsOn": address_inputs},
            {"ref": "address-tests", "dependsOn": ["core", "address-fixture"]},
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true", help="compare with the committed inventory")
    args = parser.parse_args()
    encoded = json.dumps(build_inventory(), indent=2) + "\n"
    if args.check:
        if OUTPUT.read_text(encoding="utf-8") != encoded:
            sys.exit("Pinned sources changed. Regenerate docs/source-sbom.cdx.json and review the diff.")
    else:
        sys.stdout.write(encoded)


if __name__ == "__main__":
    main()
