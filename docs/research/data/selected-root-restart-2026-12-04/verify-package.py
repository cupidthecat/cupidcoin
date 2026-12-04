#!/usr/bin/env python3
"""Check and extract a complete selected-root evidence package, then verify its measurements."""

from __future__ import annotations
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import stat
import subprocess
import sys
import tarfile
import traceback
import zlib

EPOCH = 1796342400
LIMIT = 95 * 1024 * 1024
CHUNK = 1024 * 1024
PACKAGER_SHA = "7bb1374b2ac53395df76622ec484a5adb91ff402304ad2c5e15c38b12f2b8efd"
MEASUREMENT_SHA = "2bf89465dd525bdf73265c2ce0e31331eb300ea60af1df2498627972ee57b64a"
VERIFIER_PATH = "verification/current/verify-restart-selected-root-measurements.py"
OUTPUTS = {"raw-evidence.tar.gz", "inventory.json", "packaging-input.json", "packaging.json"}
PUBLISHED = OUTPUTS | {"README.md", "verify-package.py", "SHA256SUMS", "publication-check"}
HEX = re.compile(r"[0-9a-f]{64}")


def need(value, message):
    if not value:
        raise ValueError(message)


def integer(value):
    return type(value) is int and 0 <= value < 1 << 64


def unique(pairs):
    result = {}
    for key, value in pairs:
        need(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def constant(value):
    raise ValueError(f"non-finite JSON constant: {value}")


def encoded(value):
    return (json.dumps(value, indent=2, sort_keys=True, ensure_ascii=False, allow_nan=False) + "\n").encode("utf-8")


def exact(actual, expected, label):
    need(type(actual) is type(expected), f"{label}: type differs")
    if type(expected) is dict:
        need(set(actual) == set(expected), f"{label}: fields differ")
        for key in expected:
            exact(actual[key], expected[key], label + "." + key)
    elif type(expected) is list:
        need(len(actual) == len(expected), f"{label}: length differs")
        for index, (left, right) in enumerate(zip(actual, expected)):
            exact(left, right, f"{label}[{index}]")
    else:
        need(actual == expected, f"{label}: value differs")


def safe(value):
    need(type(value) is str and value and len(value.encode("utf-8")) <= 4096 and
         "\\" not in value and ":" not in value and all(ord(c) >= 32 and ord(c) != 127 for c in value),
         "unsafe logical path")
    path = PurePosixPath(value)
    need(not path.is_absolute() and str(path) == value and all(p not in (".", "..", "") for p in path.parts),
         f"noncanonical logical path: {value!r}")
    return value


def absolute(value):
    need(type(value) is str and value and Path(value).is_absolute() and "\0" not in value, "nonabsolute source path")
    return Path(os.path.normpath(value)).as_posix()


def components(path, missing_leaf=False):
    need(path.is_absolute(), "filesystem path must be absolute")
    current = Path(path.anchor)
    for index, part in enumerate(path.parts[1:], 1):
        current /= part
        try:
            info = current.lstat()
        except FileNotFoundError:
            need(missing_leaf and index == len(path.parts) - 1, f"missing parent: {current}")
            return
        need(not stat.S_ISLNK(info.st_mode), f"symlink refused: {current}")
        if index != len(path.parts) - 1:
            need(stat.S_ISDIR(info.st_mode), f"non-directory parent: {current}")


def token(info):
    return (info.st_dev, info.st_ino, info.st_mode, info.st_nlink, info.st_size,
            info.st_mtime_ns, info.st_ctime_ns)


def digest(path):
    components(path)
    before = path.lstat()
    need(stat.S_ISREG(before.st_mode), f"nonregular file: {path}")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | getattr(os, "O_NONBLOCK", 0))
    with os.fdopen(fd, "rb") as stream:
        need(token(os.fstat(stream.fileno())) == token(before), "file changed while opening")
        hashed = hashlib.sha256()
        count = 0
        for block in iter(lambda: stream.read(CHUNK), b""):
            hashed.update(block)
            count += len(block)
        need(count == before.st_size and token(os.fstat(stream.fileno())) == token(before),
             f"file changed while reading: {path}")
    need(token(path.lstat()) == token(before), f"file replaced while reading: {path}")
    return {"bytes": count, "sha256": hashed.hexdigest()}


def read_json(path):
    need(path.stat().st_size < LIMIT, f"JSON exceeds package limit: {path}")
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique, parse_constant=constant)


def save(path, value):
    with path.open("xb") as stream:
        stream.write(encoded(value))


def package_layout(package):
    names = {path.name for path in package.iterdir()}
    need(names == OUTPUTS or names == PUBLISHED, "package is neither the exact bare nor published form")
    published = names == PUBLISHED
    files, directories = {}, set()
    for path in sorted(package.rglob("*")):
        name = safe(path.relative_to(package).as_posix())
        info = path.lstat()
        need(not stat.S_ISLNK(info.st_mode), "symlink in package")
        if stat.S_ISDIR(info.st_mode):
            need(published and (name == "publication-check" or name.startswith("publication-check/")),
                 "unexpected package directory")
            directories.add(name)
        else:
            need(stat.S_ISREG(info.st_mode) and info.st_size < LIMIT, "nonregular or oversized package file")
            files[name] = digest(path)
    need(OUTPUTS <= set(files), "producer outputs must be regular files")
    if published:
        need({"README.md", "verify-package.py", "SHA256SUMS"} <= set(files) and
             "publication-check" in directories, "published additions have incorrect types")
        declared = {}
        for line in (package / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
            match = re.fullmatch(r"([0-9a-f]{64})  (.+)", line)
            need(match is not None, "malformed outer checksum line")
            name = safe(match[2])
            need(name != "SHA256SUMS" and name not in declared, "duplicate or self-referential outer checksum")
            declared[name] = match[1]
        exact(declared, {name: row["sha256"] for name, row in files.items() if name != "SHA256SUMS"},
              "complete outer checksum manifest")
        parents = {str(parent) for name in files for parent in PurePosixPath(name).parents if str(parent) != "."}
        need(directories == parents, "unknown or empty package directory")
    return published, files, sorted(directories)


def ext4(path):
    matches = []
    for line in Path("/proc/self/mountinfo").read_text(encoding="utf-8").splitlines():
        left, right = line.split(" - ", 1)
        mount = Path(re.sub(r"\\([0-7]{3})", lambda m: chr(int(m[1], 8)), left.split()[4]))
        if mount == path or mount in path.parents:
            matches.append((len(str(mount)), right.split()[0], str(mount)))
    need(matches and max(matches)[1] == "ext4", "fresh extraction output must be on ext4")
    return max(matches)[2]


def manifest(members, prefix=""):
    return "".join(f"{row['sha256']}  {name[len(prefix):]}\n" for name, row in sorted(members.items())
                   if row["type"] != "directory" and name.startswith(prefix)).encode("utf-8")


def expected_inventory(config, inventory):
    need(type(config) is dict and set(config) == {"schema", "source_epoch", "trees", "files"} and
         config["schema"] == "selected-root-evidence-package-v1" and type(config["source_epoch"]) is int and
         config["source_epoch"] == EPOCH and type(config["trees"]) is list and config["trees"] and
         type(config["files"]) is list, "invalid retained configuration")
    trees, files = [], {}
    for row in config["trees"]:
        need(type(row) is dict and set(row) == {"source", "prefix"}, "invalid configured tree")
        trees.append((absolute(row["source"]), safe(row["prefix"])))
    for row in config["files"]:
        need(type(row) is dict and set(row) == {"source", "path"}, "invalid configured file")
        name = safe(row["path"])
        need(name not in files and not name.startswith("measurements/") and
             name not in ("measurements", "SHA256SUMS"), "duplicate or reserved configured file")
        files[name] = absolute(row["source"])
    need(sum(prefix == "measurements" for _, prefix in trees) == 1, "missing unique measurement tree")
    for index, (_, left) in enumerate(trees):
        for _, right in trees[index + 1:]:
            need(left != right and not left.startswith(right + "/") and not right.startswith(left + "/"),
                 "configured destination trees overlap")
    need(type(inventory) is dict and set(inventory) == {"schema", "source_epoch", "deduplication_key",
         "source_catalog_sha256", "sources", "members", "counts"}, "inventory fields differ")
    sources = inventory["sources"]
    need(type(sources) is list and all(type(row) is dict for row in sources), "invalid source catalog")
    members = {}
    for row in sources:
        need(set(row) == {"source", "path", "type", "mode", "bytes", "sha256"}, "invalid source fields")
        name = safe(row["path"])
        need(name not in members and name not in ("SHA256SUMS", "measurements/SHA256SUMS"),
             "duplicate or reserved source path")
        need(row["type"] in ("file", "directory") and integer(row["bytes"]), "invalid source type or size")
        source = absolute(row["source"])
        candidates = [files[name]] if name in files else [root + name[len(prefix):] for root, prefix in trees
                      if name == prefix or name.startswith(prefix + "/")]
        need(len(candidates) == 1 and source == candidates[0], "source is not bound to one configured mapping")
        directory = row["type"] == "directory"
        need(row["mode"] == "0700" and row["bytes"] == 0 and row["sha256"] is None if directory else
             row["mode"] in ("0644", "0755") and type(row["sha256"]) is str and HEX.fullmatch(row["sha256"]),
             "invalid source mode or digest")
        members[name] = {"path": name, "type": row["type"], "mode": row["mode"],
                         "logical_bytes": row["bytes"], "stored_bytes": row["bytes"],
                         "sha256": row["sha256"], "link_target": None, "source": source}
    need([row["path"] for row in sources] == sorted(members), "source catalog ordering differs")
    for root, prefix in trees:
        need(prefix in members and members[prefix]["type"] == "directory", "configured tree root is missing")
    for name in files:
        need(name in members and members[name]["type"] == "file", "configured file is missing")
    for name in tuple(members):
        for parent in PurePosixPath(name).parents:
            if str(parent) == ".":
                continue
            key = safe(str(parent))
            if key in members:
                need(members[key]["type"] == "directory", "file used as a directory")
            else:
                members[key] = {"path": key, "type": "directory", "mode": "0700", "logical_bytes": 0,
                                "stored_bytes": 0, "sha256": None, "link_target": None}
    generated = {}
    for name, prefix in (("measurements/SHA256SUMS", "measurements/"), ("SHA256SUMS", "")):
        payload = manifest(members, prefix)
        generated[name] = payload
        members[name] = {"path": name, "type": "file", "mode": "0644", "logical_bytes": len(payload),
                         "stored_bytes": len(payload), "sha256": hashlib.sha256(payload).hexdigest(),
                         "link_target": None, "generated": True}
    first = {}
    for name, row in sorted(members.items()):
        if row["type"] == "directory":
            continue
        key = (row["logical_bytes"], row["sha256"], row["mode"])
        if key in first:
            row.update(type="hardlink", stored_bytes=0, link_target=first[key])
        else:
            first[key] = name
    rows = [members[name] for name in sorted(members)]
    source_files = [row for row in sources if row["type"] == "file"]
    logical = [row for row in rows if row["type"] != "directory"]
    unique_input = {(row["bytes"], row["sha256"]) for row in source_files}
    unique_archive = {(row["logical_bytes"], row["sha256"]) for row in logical}
    stored = sum(row["stored_bytes"] for row in rows)
    unique_bytes = sum(size for size, _ in unique_archive)
    counts = {"input_files": len(source_files), "input_directories": len(sources) - len(source_files),
              "input_logical_bytes": sum(row["bytes"] for row in source_files),
              "input_unique_contents": len(unique_input), "input_unique_content_bytes": sum(n for n, _ in unique_input),
              "archive_members": len(rows), "archive_directories": len(rows) - len(logical),
              "archive_logical_files": len(logical), "archive_logical_file_bytes": sum(row["logical_bytes"] for row in logical),
              "archive_regular_files": len(first), "archive_hardlinks": len(logical) - len(first),
              "archive_unique_contents": len(unique_archive), "archive_unique_content_bytes": unique_bytes,
              "archive_stored_payload_bytes": stored, "extra_payload_bytes_to_preserve_modes": stored - unique_bytes}
    expected = {"schema": "selected-root-evidence-inventory-v1", "source_epoch": EPOCH,
                "deduplication_key": ["bytes", "sha256", "normalized_mode"],
                "source_catalog_sha256": hashlib.sha256(encoded(sources)).hexdigest(),
                "sources": sources, "members": rows, "counts": counts}
    exact(inventory, expected, "inventory")
    return rows, counts, generated


class SingleGzip:
    def __init__(self, stream, expected):
        self.stream, self.expected = stream, expected
        self.decoder = zlib.decompressobj(31)
        self.pending = b""
        self.done = False
        self.bytes = 0
        self.hashed = hashlib.sha256()
        self.tail = b""

    def read(self, size):
        need(type(size) is int and size >= 0, "unbounded gzip read refused")
        result = bytearray()
        while len(result) < size and not self.done:
            if not self.pending:
                self.pending = self.stream.read(CHUNK)
                need(self.pending, "truncated gzip stream")
            part = self.decoder.decompress(self.pending, min(CHUNK, size - len(result)))
            self.pending = self.decoder.unconsumed_tail
            self.bytes += len(part)
            need(self.bytes <= self.expected["bytes"], "gzip exceeds declared tar length")
            self.hashed.update(part)
            self.tail = (self.tail + part)[-2 * tarfile.RECORDSIZE:]
            result.extend(part)
            if self.decoder.eof:
                need(not self.decoder.unused_data and not self.pending and not self.stream.read(1),
                     "trailing bytes or an additional gzip member")
                self.done = True
        return bytes(result)

    def finish(self):
        while self.read(CHUNK):
            pass
        exact({"bytes": self.bytes, "sha256": self.hashed.hexdigest()}, self.expected, "uncompressed tar")
        need(self.done, "gzip EOF or CRC was not reached")


def extract(archive_path, raw, rows, expected_tar):
    regular, directories = {}, []
    with archive_path.open("rb") as stream:
        header = stream.read(10)
        need(header[:4] == b"\x1f\x8b\x08\x00" and len(header) == 10 and
             int.from_bytes(header[4:8], "little") == EPOCH and header[8:] == b"\x02\xff", "gzip header differs")
        stream.seek(0)
        expanded = SingleGzip(stream, expected_tar)
        index, member_end = 0, 0
        with tarfile.open(mode="r|", fileobj=expanded, encoding="utf-8", errors="strict") as archive:
            for info in archive:
                need(index < len(rows), "extra tar member")
                row = rows[index]
                name = info.name.rstrip("/") if info.isdir() else info.name
                need(safe(name) == row["path"] and info.name in (name, name + "/") if info.isdir()
                     else safe(name) == row["path"], "tar order or path differs")
                need(info.uid == info.gid == 0 and info.uname == info.gname == "" and info.mode == int(row["mode"], 8)
                     and info.mtime == EPOCH and info.devmajor == info.devminor == 0, "tar metadata differs")
                need(set(info.pax_headers) <= {"path", "linkpath"}, "unexpected PAX metadata")
                for key, value in info.pax_headers.items():
                    need(value == (info.name if key == "path" else info.linkname) or
                         (key == "path" and info.isdir() and value == info.name + "/"), "PAX path differs")
                target = raw / name
                components(target, missing_leaf=True)
                if row["type"] == "directory":
                    need(info.type == tarfile.DIRTYPE and info.size == 0 and not info.linkname, "tar directory differs")
                    target.mkdir(mode=0o700)
                    directories.append(target)
                elif row["type"] == "hardlink":
                    need(info.type == tarfile.LNKTYPE and info.size == 0 and info.linkname == row["link_target"] and
                         info.linkname in regular, "hardlink is not to an earlier regular member")
                    old = regular[info.linkname]
                    need((old["logical_bytes"], old["sha256"], old["mode"]) ==
                         (row["logical_bytes"], row["sha256"], row["mode"]), "hardlink contents or mode differ")
                    os.link(raw / safe(info.linkname), target, follow_symlinks=False)
                else:
                    need(info.type == tarfile.REGTYPE and info.size == row["logical_bytes"] and not info.linkname,
                         "tar regular member differs")
                    payload = archive.extractfile(info)
                    need(payload is not None, "missing tar payload")
                    hashed, length = hashlib.sha256(), 0
                    with payload, target.open("xb") as out:
                        for block in iter(lambda: payload.read(CHUNK), b""):
                            need(out.write(block) == len(block), "short extraction write")
                            hashed.update(block)
                            length += len(block)
                    need(length == row["logical_bytes"] and hashed.hexdigest() == row["sha256"], "tar payload differs")
                    os.chmod(target, int(row["mode"], 8), follow_symlinks=False)
                    os.utime(target, (EPOCH, EPOCH), follow_symlinks=False)
                    regular[name] = row
                index += 1
                member_end = info.offset_data + ((info.size + tarfile.BLOCKSIZE - 1) // tarfile.BLOCKSIZE) * tarfile.BLOCKSIZE
        expanded.finish()
        padding = expanded.bytes - member_end
        need(expanded.bytes % tarfile.RECORDSIZE == 0 and 2 * tarfile.BLOCKSIZE <= padding <
             tarfile.RECORDSIZE + 2 * tarfile.BLOCKSIZE and expanded.tail[-padding:] == bytes(padding),
             "noncanonical or nonzero trailing tar content")
    need(index == len(rows), "missing tar members")
    for path in reversed(directories):
        os.chmod(path, 0o700, follow_symlinks=False)
        os.utime(path, (EPOCH, EPOCH), follow_symlinks=False)


def check_extracted(raw, rows, generated):
    expected = {row["path"]: row for row in rows}
    seen, hashes, inodes = set(), {}, {}
    for path in sorted(raw.rglob("*")):
        name = path.relative_to(raw).as_posix()
        need(name in expected and not path.is_symlink(), "unexpected extracted entry")
        row, info = expected[name], path.lstat()
        need(stat.S_IMODE(info.st_mode) == int(row["mode"], 8) and info.st_mtime_ns == EPOCH * 1000000000,
             "extracted mode or timestamp differs")
        if row["type"] == "directory":
            need(stat.S_ISDIR(info.st_mode), "extracted directory type differs")
        else:
            need(stat.S_ISREG(info.st_mode) and info.st_size == row["logical_bytes"], "extracted file type or size differs")
            key = (info.st_dev, info.st_ino)
            if row["type"] == "hardlink":
                target = (raw / row["link_target"]).stat()
                need(key == (target.st_dev, target.st_ino), "extracted hardlink lost inode identity")
            else:
                need(key not in inodes, "separate regular members unexpectedly share an inode")
                inodes[key] = name
            if key not in hashes:
                hashes[key] = digest(path)
            exact(hashes[key], {"bytes": row["logical_bytes"], "sha256": row["sha256"]}, "extracted payload")
        seen.add(name)
    need(seen == set(expected), "extracted tree is incomplete")
    observed_files = {name: row for name, row in expected.items() if row["type"] != "directory"}
    for name, prefix in (("measurements/SHA256SUMS", "measurements/"), ("SHA256SUMS", "")):
        subset = {key: value for key, value in observed_files.items() if key != name}
        actual = (raw / name).read_bytes()
        need(actual == manifest(subset, prefix) == generated[name], "checksum manifest coverage or contents differ")
    return {"logical_members_checked": len(seen), "distinct_file_inodes_hashed": len(hashes),
            "root_manifest_complete": True, "measurement_manifest_complete": True}


def run_verifier(output, raw, recorded_only):
    label = "recorded-only" if recorded_only else "mapped"
    directory = output / "verification" / label
    directory.mkdir()
    script = raw / VERIFIER_PATH
    need(digest(script)["sha256"] == MEASUREMENT_SHA, "measurement verifier source hash differs")
    argv = [sys.executable, "-I", "-B", str(script), "--archive", str(raw / "measurements"),
            "--require-sha256sums", "--output", str(directory / "report.json")]
    argv += ["--recorded-only"] if recorded_only else [
        "--path-map", "/home=" + str(raw / "external/home"), "--path-map", "/mnt=" + str(raw / "external/mnt")]
    save(directory / "argv.json", {"argv": argv, "cwd": str(output), "timeout_seconds": 1800,
                                  "verifier_sha256": MEASUREMENT_SHA})
    status = {"returncode": None, "timed_out": False, "spawn_error": None}
    try:
        with (directory / "stdout.txt").open("xb") as stdout, (directory / "stderr.txt").open("xb") as stderr:
            with subprocess.Popen(argv, cwd=output, stdin=subprocess.DEVNULL, stdout=stdout, stderr=stderr) as process:
                try:
                    status["returncode"] = process.wait(timeout=1800)
                except subprocess.TimeoutExpired:
                    status["timed_out"] = True
                    process.kill()
                    status["returncode"] = process.wait()
                except BaseException:
                    process.kill()
                    status["returncode"] = process.wait()
                    raise
    except OSError as error:
        status["spawn_error"] = str(error)
    finally:
        save(directory / "exit.json", status)
    valid = status == {"returncode": 0, "timed_out": False, "spawn_error": None}
    need(valid and (directory / "stderr.txt").stat().st_size == 0, f"{label} measurement verification failed")
    report = read_json(directory / "report.json")
    exact(read_json(directory / "stdout.txt"), report, label + " stdout/report")
    for key, value in {"schema": "restart-selected-root-independent-verification-v1", "status": "passed",
        "archive": str(raw / "measurements"), "verifier_sha256": MEASUREMENT_SHA, "fixtures": 5, "commands": 95,
        "opens": 90, "paired_comparisons": 45, "external_artifacts_checked": not recorded_only,
        "external_artifact_receipts_checked": 0 if recorded_only else 47, "archive_hash_catalog_checked": True}.items():
        need(key in report, f"missing verifier report field: {key}")
        exact(report[key], value, label + "." + key)
    return {"mode": label, "report": report, "files": {path.name: digest(path) for path in sorted(directory.iterdir())}}


def verify(package, output):
    components(package)
    components(output, missing_leaf=True)
    package, output = package.resolve(strict=True), output.resolve(strict=False)
    need(package.is_dir() and not output.exists() and not output.is_symlink() and output.parent.is_dir(),
         "package must exist and output must be fresh under an existing parent")
    need(package != output and package not in output.parents and output not in package.parents, "package/output overlap")
    mount = ext4(output.parent)
    published, outer_before, outer_directories = package_layout(package)
    before = {name: outer_before[name] for name in sorted(OUTPUTS)}
    receipt = read_json(package / "packaging.json")
    need(type(receipt) is dict and set(receipt) == {"schema", "status", "source_epoch", "configuration_sha256",
         "packager_sha256", "source_catalogs_equal", "configuration_rechecked", "packager_rechecked", "counts",
         "verification", "outputs", "single_output_limit_bytes_exclusive", "manifests", "limits"} and
         receipt.get("schema") == "selected-root-evidence-package-v1" and
         receipt.get("status") == "passed" and receipt.get("packager_sha256") == PACKAGER_SHA,
         "unknown or unsuccessful package producer")
    exact(receipt["outputs"], {key: value for key, value in before.items() if key != "packaging.json"}, "output receipts")
    exact(receipt["configuration_sha256"], before["packaging-input.json"]["sha256"], "configuration digest")
    exact(receipt["manifests"], {
        "measurements/SHA256SUMS": "All logical files below measurements, excluding this manifest.",
        "SHA256SUMS": "All logical archive files, including measurements/SHA256SUMS, excluding this root manifest."}, "manifest scope")
    need(type(receipt["limits"]) is list and all(type(value) is str for value in receipt["limits"]), "invalid receipt limits")
    for key, value in {"source_epoch": EPOCH, "source_catalogs_equal": True, "configuration_rechecked": True,
                       "packager_rechecked": True, "single_output_limit_bytes_exclusive": LIMIT}.items():
        exact(receipt[key], value, key)
    rows, counts, generated = expected_inventory(read_json(package / "packaging-input.json"), read_json(package / "inventory.json"))
    exact(receipt["counts"], counts, "receipt counts")
    tar_receipt = receipt["verification"]["uncompressed_tar"]
    need(type(tar_receipt) is dict and set(tar_receipt) == {"bytes", "sha256"} and integer(tar_receipt["bytes"]) and
         type(tar_receipt["sha256"]) is str and HEX.fullmatch(tar_receipt["sha256"]), "invalid tar receipt")
    exact(receipt["verification"], {"members_verified": len(rows), "regular_payloads_verified": counts["archive_regular_files"],
          "complete_gzip_stream_verified": True, "uncompressed_tar": tar_receipt}, "archive verification receipt")
    output.mkdir(mode=0o700)
    phase = "extract complete archive"
    try:
        raw = output / "raw"
        raw.mkdir(mode=0o700)
        (output / "verification").mkdir(mode=0o700)
        extract(package / "raw-evidence.tar.gz", raw, rows, tar_receipt)
        phase = "verify extracted tree and complete manifests"
        extracted = check_extracted(raw, rows, generated)
        phase = "run frozen measurement verifiers"
        results = [run_verifier(output, raw, False), run_verifier(output, raw, True)]
        phase = "recheck package and extraction"
        outer_after = package_layout(package)
        exact(outer_after[0], published, "package form after verification")
        exact(outer_after[1], outer_before, "all package files after verification")
        exact(outer_after[2], outer_directories, "package directories after verification")
        exact(check_extracted(raw, rows, generated), extracted, "extraction after verification")
        report = {"schema": "selected-root-evidence-publication-check-v1", "status": "passed", "package_files": before,
                  "package_form": "published" if published else "bare", "outer_manifest_checked": published,
                  "published_files": outer_before if published else {},
                  "verifier_sha256": digest(Path(__file__).resolve())["sha256"], "source_epoch": EPOCH,
                  "extraction_filesystem": "ext4", "extraction_mount": mount, "counts": counts,
                  "extracted": extracted, "complete_single_gzip_member_checked": True, "uncompressed_tar": tar_receipt,
                  "measurement_verification": results, "limits": [
                      "Checks complete package preservation against its retained catalogs; it does not recreate an atomic source snapshot.",
                      "Mapped verification hashes the 47 retained external artifact receipts under external/home and external/mnt.",
                      "Recorded-only verification checks retained evidence without asserting that original external paths are available.",
                      "Only the pinned Python measurement verifier executes. No Node, benchmark or compiler is run.",
                      "Retained receipts do not independently attest historical measurements or every compiler and system dependency."]}
        save(output / "report.json", report)
        return report
    except BaseException as error:
        failure = {"schema": "selected-root-evidence-publication-check-v1", "status": "failed", "phase": phase,
                   "error_type": type(error).__name__, "error": str(error), "traceback": traceback.format_exc(),
                   "partial_outputs_retained": True}
        if not (output / "report.json").exists():
            save(output / "report.json", failure)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    result = verify(args.package, args.output)
    print(json.dumps({"status": result["status"], "counts": result["counts"],
                      "package_files": result["package_files"]}, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("publication verification interrupted; partial outputs retained", file=sys.stderr)
        sys.exit(130)
    except Exception as error:
        print(f"publication verification failed: {error}", file=sys.stderr)
        sys.exit(1)
