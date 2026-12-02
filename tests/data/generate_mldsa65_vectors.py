#!/usr/bin/env python3
"""Reproduce the finite ML-DSA-65 fixtures from pinned public test data."""

import argparse
import hashlib
import json
import pathlib
import struct
import urllib.request


ROOT = pathlib.Path(__file__).resolve().parents[2]
ACVP_REVISION = "c719d09ba78c58c8a2083f0967c23fafb2e088bc"
WYCHEPROOF_REVISION = "c0cfeee0654850a5f407628a00381e6e685227cd"
ACVP_BASE = (f"https://raw.githubusercontent.com/usnistgov/ACVP-Server/{ACVP_REVISION}"
             "/gen-val/json-files/ML-DSA-")
SOURCES = {
    "acvp-keyGen.json": (ACVP_BASE + "keyGen-FIPS204/internalProjection.json",
        "d4f2771fcb883f8cb77503b6e10416b0e2d4f7c20f5cd4998fa387a3b8ac9c8c"),
    "acvp-sigGen.json": (ACVP_BASE + "sigGen-FIPS204/internalProjection.json",
        "ba88872cab864233a00a440bd8702fc6592ab28c46f556d608c82e36a6b0d3b6"),
    "acvp-sigVer.json": (ACVP_BASE + "sigVer-FIPS204/internalProjection.json",
        "4854f7925098fab1a5d934ad9d18c7173588257fded326749977630d5fe9173a"),
    "wycheproof-verify.json": (
        f"https://raw.githubusercontent.com/C2SP/wycheproof/{WYCHEPROOF_REVISION}"
        "/testvectors_v1/mldsa_65_verify_test.json",
        "1ca235f61928421a173a171780beb00264ae9155dc33c52a11e1766cc7979034"),
}
MAX_SOURCE_BYTES = 32 * 1024 * 1024
MAGIC = b"CUPMLDS1"


def source(directory, name, download):
    url, expected = SOURCES[name]
    path = directory / name
    if not path.exists():
        if not download:
            raise ValueError(f"missing {path}; use --download to fetch pinned public data")
        with urllib.request.urlopen(url, timeout=60) as response:
            if not response.url.startswith("https://"):
                raise ValueError("test data download redirected away from HTTPS")
            data = response.read(MAX_SOURCE_BYTES + 1)
        if len(data) > MAX_SOURCE_BYTES or hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"source checksum mismatch: {name}")
        path.write_bytes(data)
    if path.stat().st_size > MAX_SOURCE_BYTES:
        raise ValueError(f"test source exceeds its size limit: {name}")
    data = path.read_bytes()
    if len(data) > MAX_SOURCE_BYTES or hashlib.sha256(data).hexdigest() != expected:
        raise ValueError(f"source checksum mismatch: {name}")
    return json.loads(data)


def integer(value):
    return struct.pack("<I", value)


def fixed(hexadecimal, size):
    result = bytes.fromhex(hexadecimal)
    if len(result) != size:
        raise ValueError(f"unexpected vector field length: {len(result)} instead of {size}")
    return result


def blob(hexadecimal):
    value = bytes.fromhex(hexadecimal)
    if len(value) > 1024 * 1024:
        raise ValueError("test vector field exceeds one MiB")
    return integer(len(value)) + value


def group(data, number):
    matches = [value for value in data["testGroups"] if value["tgId"] == number]
    if len(matches) != 1 or matches[0]["parameterSet"] != "ML-DSA-65":
        raise ValueError("ML-DSA-65 source group changed")
    return matches[0]


def verification(identifier, expected, public_key, message, context, signature):
    return (integer(identifier) + bytes([int(expected)]) + blob(public_key) +
            blob(message) + blob(context) + blob(signature))


def generate(inputs):
    keygens = group(inputs["acvp-keyGen.json"], 2)
    sign_groups = [group(inputs["acvp-sigGen.json"], value) for value in (3, 15)]
    verifies = group(inputs["acvp-sigVer.json"], 3)
    for value in sign_groups + [verifies]:
        if value["signatureInterface"] != "external" or value["preHash"] != "pure":
            raise ValueError("test group no longer represents external pure ML-DSA")
    data = bytearray(MAGIC)
    counts = [len(keygens["tests"]), sum(len(value["tests"]) for value in sign_groups),
              len(verifies["tests"]), inputs["wycheproof-verify.json"]["numberOfTests"]]
    if counts != [25, 30, 15, 210]:
        raise ValueError(f"source test counts changed: {counts}")
    data += b"".join(integer(value) for value in counts)
    for value in keygens["tests"]:
        data += (integer(value["tcId"]) + fixed(value["seed"], 32) +
                 fixed(value["pk"], 1952) + fixed(value["sk"], 4032))
    for value in sign_groups:
        deterministic = value["deterministic"]
        for case in value["tests"]:
            data += (integer(case["tcId"]) + bytes([int(deterministic)]) +
                     fixed(case["pk"], 1952) + fixed(case["sk"], 4032) +
                     blob(case["message"]) + blob(case["context"]) +
                     fixed("00" * 32 if deterministic else case["rnd"], 32) +
                     fixed(case["signature"], 3309))
    for value in verifies["tests"]:
        data += verification(value["tcId"], value["testPassed"], value["pk"],
                             value["message"], value["context"], value["signature"])
    wycheproof_count = 0
    for value in inputs["wycheproof-verify.json"]["testGroups"]:
        for case in value["tests"]:
            if case["result"] not in ("valid", "invalid"):
                raise ValueError("unsupported ambiguous Wycheproof expectation")
            data += verification(case["tcId"], case["result"] == "valid", value["publicKey"],
                                 case["msg"], case.get("ctx", ""), case["sig"])
            wycheproof_count += 1
    if wycheproof_count != counts[3]:
        raise ValueError("Wycheproof case count is inconsistent")
    return bytes(data), counts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source-dir", type=pathlib.Path,
                        default=ROOT / ".deps" / "crypto-vector-inputs")
    parser.add_argument("--download", action="store_true")
    parser.add_argument("--check", action="store_true",
                        help="compare with checked-in fixtures instead of replacing them")
    arguments = parser.parse_args()
    arguments.source_dir.mkdir(parents=True, exist_ok=True)
    inputs = {name: source(arguments.source_dir, name, arguments.download) for name in SOURCES}
    fixture, counts = generate(inputs)
    metadata = {
        "format": "CUPMLDS1", "sha256": hashlib.sha256(fixture).hexdigest(),
        "bytes": len(fixture),
        "counts": dict(zip(("nist_keygen", "nist_siggen", "nist_sigver", "wycheproof_sigver"), counts)),
        "sources": [{"name": name, "url": value[0], "sha256": value[1]}
                    for name, value in SOURCES.items()],
        "selection": {"nist_keygen_groups": [2], "nist_siggen_groups": [3, 15],
                      "nist_sigver_groups": [3], "wycheproof": "all ML-DSA-65 verification cases"},
    }
    outputs = {
        ROOT / "tests/data/mldsa65_vectors.bin": fixture,
        ROOT / "tests/data/mldsa65_vectors.json": (json.dumps(metadata, indent=2) + "\n").encode(),
    }
    for path, value in outputs.items():
        if arguments.check:
            if path.read_bytes() != value:
                raise ValueError(f"fixture differs from pinned source data: {path.name}")
        else:
            path.write_bytes(value)
    print(f"Verified ML-DSA-65 fixtures: {counts}, {len(fixture)} bytes, SHA-256 {metadata['sha256']}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError) as error:
        raise SystemExit(str(error)) from error
