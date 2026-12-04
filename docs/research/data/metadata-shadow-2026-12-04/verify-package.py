#!/usr/bin/env python3
"""Check and extract metadata-shadow evidence, then reconcile retained measurements without executing archived code."""

from __future__ import annotations
import argparse
from fractions import Fraction
import hashlib
import json
import math
import os
from pathlib import Path, PurePosixPath
import re
import stat
import sqlite3
import sys
import tarfile
import traceback
import zlib

EPOCH = 1796342400
LIMIT = 95 * 1024 * 1024
CHUNK = 1024 * 1024
PACKAGER_SHA = "ecff55448d6f5b8a49c524888edcac9da2b9398c5de976478ded5b64c816818b"
RUNNER_SHA = "9998282a948ef480a08f144d6a92ed255610d16ce773316ed71e6537c9aee5fc"
SOURCE_REVISION = "ec5117a4d357bffe94ae7b7906f75f7c60425722"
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
            exact(actual[key], expected[key], label + "." + str(key))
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
         config["schema"] == "metadata-shadow-evidence-package-v1" and type(config["source_epoch"]) is int and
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
    expected = {"schema": "metadata-shadow-evidence-inventory-v1", "source_epoch": EPOCH,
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


CASES = (
    {"id": "b64-s2-fixed", "blocks": 64, "spends": 2, "branches": 0, "depth": 0},
    {"id": "b256-s2-fixed-forks", "blocks": 256, "spends": 2, "branches": 2, "depth": 32},
)
CONFIGURATIONS = tuple((state, mode) for mode in ("shadow-open", "shadow-export", "shadow-compare")
                       for state in ("resident", "disk-selected"))
INTERVALS = ("capture_ticks", "operation_ticks", "final_checks_and_release_ticks")
MANIFEST = "block-body-bench.txt"
U64 = (1 << 64) - 1
ZERO = bytes(48)


def fields(value, names, label):
    need(type(value) is dict and set(value) == set(names), label + ": fields differ")


def strings(value, label):
    need(type(value) is list and value and all(type(item) is str and item for item in value), label)


def unsigned(value, label):
    need(integer(value), label + ": expected uint64")
    return value


def hex_bytes(value, size, label):
    need(type(value) is str and re.fullmatch(r"[0-9a-f]{" + str(2 * size) + r"}", value), label)
    return bytes.fromhex(value)


def timestamp(value):
    need(type(value) is str and re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?Z", value),
         "invalid retained UTC timestamp")


def original_path(value):
    need(type(value) is str and value.startswith("/") and not value.startswith("//"), "invalid original POSIX path")
    safe(value[1:])
    return value


class Evidence:
    """Resolve checked archive members; original paths are never opened."""
    def __init__(self, raw, rows):
        self.raw = raw
        self.rows = {row["path"]: row for row in rows}
        self.database_cache = {}
        self.artifact_cache = {}

    def path(self, name):
        name = safe(name)
        need(name in self.rows and self.rows[name]["type"] != "directory", "missing retained file: " + name)
        return self.raw / name

    def receipt(self, name):
        self.path(name)
        row = self.rows[name]
        return {"bytes": row["logical_bytes"], "sha256": row["sha256"]}

    def json(self, name):
        return read_json(self.path(name))

    def data(self, name, limit):
        need(self.receipt(name)["bytes"] <= limit, "retained text exceeds parser limit: " + name)
        return self.path(name).read_bytes()

    def listing(self, name):
        name = safe(name)
        need(name in self.rows and self.rows[name]["type"] == "directory", "missing retained directory: " + name)
        prefix = name + "/"
        return [{"path": key[len(prefix):], "bytes": row["logical_bytes"], "sha256": row["sha256"]}
                for key, row in sorted(self.rows.items()) if key.startswith(prefix) and row["type"] != "directory"]


def tag(name, value):
    name = name.encode("ascii")
    return hashlib.sha3_384(len(name).to_bytes(4, "little") + name + value).digest()


def fold(name, values):
    result = ZERO
    for value in values:
        result = tag(name, result + value)
    return result.hex()


def undo_items(value):
    need(len(value) >= 16 and int.from_bytes(value[:4], "little") == 1, "invalid retained undo framing")
    position, total = 4, 0
    for width in (119, 119, 48):
        need(position + 4 <= len(value), "truncated retained undo count")
        count = int.from_bytes(value[position:position + 4], "little")
        position += 4 + width * count
        need(position <= len(value), "retained undo items exceed bytes")
        total += count
    need(position == len(value), "retained undo has trailing bytes")
    return total


def sql_rows(cursor):
    """Hash fixed queries as typed rows while retaining no whole node table."""
    hashed, count = hashlib.sha256(), 0
    for row in cursor:
        cells = []
        for value in row:
            if type(value) is bytes:
                cells.append(["blob", value.hex()])
            elif type(value) is int:
                cells.append(["integer", str(value)])
            elif type(value) is str:
                cells.append(["text", value])
            else:
                need(value is None, "unsupported retained SQL value")
                cells.append(["null"])
        hashed.update(json.dumps(cells, ensure_ascii=True, separators=(",", ":")).encode("ascii") + b"\n")
        count += 1
    return {"rows": count, "typed_rows_sha256": hashed.hexdigest()}


def database(evidence, directory):
    filename = directory + "/chainstate.sqlite"
    receipt = evidence.receipt(filename)
    key = (receipt["bytes"], receipt["sha256"])
    wal = directory + "/chainstate.sqlite-wal"
    need(wal not in evidence.rows or evidence.receipt(wal)["bytes"] == 0, "closed input has an uncheckpointed WAL")
    if key in evidence.database_cache:
        return evidence.database_cache[key]
    queries = {
        "sqlite_schema": "SELECT * FROM sqlite_schema ORDER BY type,name",
        "metadata": "SELECT key,value FROM metadata ORDER BY key",
        "blocks": "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival",
        "coins": "SELECT outpoint,value,checksum FROM coins ORDER BY outpoint",
        "transaction_ids": "SELECT id FROM transaction_ids ORDER BY id",
        "branch_roots": "SELECT block_id,root FROM branch_roots ORDER BY block_id",
        "branch_nodes": "SELECT hash,node FROM branch_nodes ORDER BY hash",
    }
    connection = sqlite3.connect(evidence.path(filename).as_uri() + "?mode=ro&immutable=1", uri=True)
    try:
        connection.execute("PRAGMA trusted_schema=OFF")
        need(connection.execute("PRAGMA user_version").fetchone() == (3,), "retained fixture schema differs")
        tables = {name: sql_rows(connection.execute(query)) for name, query in queries.items()}
        metadata = dict(connection.execute(queries["metadata"]))
        roots = dict(connection.execute(queries["branch_roots"]))
        coins = list(connection.execute(queries["coins"]))
        history = [row[0] for row in connection.execute(queries["transaction_ids"])]
        need(len(metadata) == tables["metadata"]["rows"] and
             all(type(k) is str and type(v) is bytes for k, v in metadata.items()), "invalid metadata types")
        need(all(name in metadata for name in ("parameters", "genesis", "tip")) and
             len(metadata["parameters"]) >= 8 and len(metadata["genesis"]) == len(metadata["tip"]) == 48,
             "incomplete retained database identity")
        records, entries, bodies, identities, ancestry = [], {}, [], [], {}
        commitment = tag("CupidCoin/restart-prefix/start/v1", metadata["parameters"] + metadata["genesis"])
        winner = None
        for ordinal, row in enumerate(connection.execute(queries["blocks"]), 1):
            arrival, identity, body, body_hash, work, undo, state_hash = row
            need(type(arrival) is int and arrival == ordinal and
                 all(type(item) is bytes for item in row[1:]), "invalid retained arrival record")
            need(len(identity) == len(body_hash) == len(state_hash) == 48 and len(work) == 64 and len(body) >= 132 and
                 identity == tag("CupidCoin/block/v1", body[:132]) and
                 body_hash == tag("CupidCoin/chainstate-block/v1", body) and
                 state_hash == tag("CupidCoin/chainstate-record/v1", identity + work + undo), "retained record checksum differs")
            need(identity in roots and type(roots[identity]) is bytes and len(roots[identity]) == 48,
                 "retained branch root is missing or malformed")
            items = undo_items(undo)
            entry = identity + body[:132] + body_hash + work + state_hash + items.to_bytes(8, "little")
            entries[identity] = b"\x00" + entry
            commitment = tag("CupidCoin/restart-prefix/record/v1", commitment + entry + roots[identity])
            height = int.from_bytes(body[116:124], "little")
            records.append({"arrival": arrival, "id": identity.hex(), "work": work.hex(), "body_hash": body_hash.hex(),
                            "state_hash": state_hash.hex(), "body_bytes": len(body), "undo_bytes": len(undo), "height": height})
            bodies.append(body_hash)
            identities.append(identity)
            ancestry[identity] = (height, body[8:56])
            if winner is None or work > winner[0]:
                winner = work, identity
        need(winner is not None and winner[1] == metadata["tip"] and len(roots) == len(records) == tables["branch_roots"]["rows"]
             and set(roots) == set(identities), "retained generation root membership or selected work differs")
        tip = next(record for record in records if record["id"] == metadata["tip"].hex())
        active, current = {0: metadata["genesis"]}, metadata["tip"]
        for height in range(tip["height"], 0, -1):
            need(current in ancestry and ancestry[current][0] == height, "selected ancestry is incomplete")
            active[height] = current
            current = ancestry[current][1]
        need(current == metadata["genesis"], "selected ancestry does not end at genesis")
        need(all(type(point) is bytes and len(point) == 52 and type(value) is bytes and len(value) == 67 and
                 type(checksum) is bytes and checksum == tag("CupidCoin/chainstate-coin/v1", point + value)
                 for point, value, checksum in coins), "retained coin checksum differs")
        need(all(type(value) is bytes and len(value) == 48 for value in history), "invalid history identity")
        state = {"schema": 3, "tip": tip["id"], "work": tip["work"], "height": tip["height"],
                 "network": int.from_bytes(metadata["parameters"][4:8], "little"), "genesis": metadata["genesis"].hex(),
                 "parameters": tag("CupidCoin/chainstate-parameters/v1", metadata["parameters"]).hex(),
                 "selected_root": roots[metadata["tip"]].hex(), "coins": len(coins), "history": len(history),
                 "records": records, "tables": tables,
                 "coin_rows": [[point.hex(), value.hex(), checksum.hex()] for point, value, checksum in coins],
                 "bodies_hash": fold("CupidCoin/benchmark-bodies/v1", bodies),
                 "arrivals_hash": fold("CupidCoin/benchmark-arrivals/v1", identities),
                 "coins_hash": fold("CupidCoin/benchmark-coins/v1", (point + value for point, value, _ in coins)),
                 "history_hash": fold("CupidCoin/benchmark-history/v1", history)}
        anchor = tag("CupidCoin/restart-prefix/end/v1", commitment + len(records).to_bytes(8, "little") + metadata["tip"])
        oracle = {"entries": entries, "arrival": dict(enumerate(identities)), "active": active, "anchor": anchor.hex()}
        evidence.database_cache[key] = state, oracle
        return state, oracle
    finally:
        connection.close()


def fixture(evidence, case, prepared):
    directory = "measurements/fixtures/" + case["id"]
    state, oracle = database(evidence, directory)
    raw = evidence.data(directory + "/" + MANIFEST, 4096)
    lines = raw.decode("ascii").splitlines()
    version = 3 if case["branches"] else 1
    need(lines and lines.pop(0) == f"CUPID-BLOCK-BODY-BENCH-{version}", "fixture manifest version differs")
    names = (["growing", "inactive_branches", "inactive_depth"] if version == 3 else []) + [
        "blocks", "spends", "body_bytes", "tip", "work", "coin_txid", "coin_amount", "owner", "history_count", "history_hash", "bodies_hash"]
    if version == 3:
        names += ["coins_hash", "arrivals_hash"]
    pairs = [line.split(" ") for line in lines]
    need(all(len(pair) == 2 for pair in pairs) and [pair[0] for pair in pairs] == names, "fixture manifest field order differs")
    values = dict(pairs)
    for name in ("blocks", "spends"):
        exact(values[name], str(case[name]), "fixture workload")
    if version == 3:
        exact([values[name] for name in ("growing", "inactive_branches", "inactive_depth")],
              ["0", str(case["branches"]), str(case["depth"])], "inactive branch workload")
    regular = case["blocks"] + case["branches"] * case["depth"]
    body_bytes = 181 + 5428 * case["spends"]
    public = {"regular_blocks": case["blocks"], "initial_blocks": 2, "spends_per_regular_block": case["spends"],
              "signatures": regular * case["spends"], "regular_body_bytes": body_bytes,
              "regular_witness_payload_bytes": case["spends"] * 5261,
              "all_non_genesis_encoded_bytes": 420 + regular * body_bytes, "live_utxos": 1,
              "growing_live_state": False, "transaction_history_entries": 2 + 3 * case["blocks"],
              "regular_delta_spent_coins": 1, "regular_delta_created_coins": 1,
              "manifest_sha3_commitment": tag("CupidCoin/benchmark-manifest/v1", raw).hex(),
              "tip": state["tip"], "work": state["work"]}
    if version == 3:
        public.update(inactive_branches=case["branches"], inactive_depth=case["depth"], all_non_genesis_blocks=regular + 2,
                      arrivals_sha3_commitment=state["arrivals_hash"], bodies_sha3_commitment=state["bodies_hash"],
                      coins_sha3_commitment=state["coins_hash"], history_sha3_commitment=state["history_hash"])
    exact(prepared["fixture"], public, "prepared fixture report")
    need(len(state["records"]) == regular + 2 and state["height"] == case["blocks"] + 2 and
         state["coins"] == 1 and state["history"] == public["transaction_history_entries"], "fixture state counts differ")
    exact([row["body_bytes"] for row in state["records"]], [239, 181] + [body_bytes] * regular, "retained body sizes")
    for name in ("tip", "work", "history_hash", "bodies_hash", "arrivals_hash", "coins_hash"):
        if name in values:
            exact(values[name], state[name], "manifest database binding " + name)
    exact([values["body_bytes"], values["history_count"]], [str(body_bytes), str(state["history"])], "manifest counts")
    point, coin, _ = (bytes.fromhex(value) for value in state["coin_rows"][0])
    need(point[:48].hex() == values["coin_txid"] and point[48:] == bytes(4) and
         str(int.from_bytes(coin[:8], "little", signed=True)) == values["coin_amount"] and coin[10:58].hex() == values["owner"]
         and int.from_bytes(coin[58:66], "little") == state["height"] and coin[66] == 0, "manifest selected coin differs")
    expected_anchor = f"{regular + 2}:{oracle['anchor']}".encode("ascii")
    exact(evidence.data(directory + "/benchmark-full-anchor.txt", 256), expected_anchor, "independent restart transcript")
    nodes = 2 * (2 * (regular + 2) - 1) + 2 * (state["height"] + 1) - 1
    return {"case": case, "public_fixture": public, "manifest": values, "manifest_sha256": hashlib.sha256(raw).hexdigest(),
            "anchor": oracle["anchor"], "node_limit": nodes, "byte_limit": 520 + 401 * nodes, "database": state}, oracle


def artifact(evidence, name, reference, oracle):
    receipt = evidence.receipt(name)
    key = (receipt["bytes"], receipt["sha256"])
    if key in evidence.artifact_cache:
        result = evidence.artifact_cache[key]
    else:
        need(520 <= receipt["bytes"] <= reference["byte_limit"], "artifact file length exceeds the fixture budget")
        with evidence.path(name).open("rb") as stream:
            header = stream.read(520)
            need(len(header) == 520 and header[:8] == b"CPMDSH01", "artifact magic or header length differs")
            little = lambda offset, width: int.from_bytes(header[offset:offset + width], "little")
            need((little(8, 4), little(12, 4), little(20, 4)) == (1, 520, 3), "artifact version or schema differs")
            binding = {"network": little(16, 4), "schema": 3, "parameters": header[24:72].hex(), "genesis": header[72:120].hex(),
                       "arrivals": little(120, 8), "anchor": header[128:176].hex(), "tip": header[176:224].hex(),
                       "height": little(224, 8), "work": header[232:296].hex(), "selected_root": header[296:344].hex(),
                       "coins": little(344, 8), "transaction_ids": little(352, 8), "entries": header[360:408].hex(),
                       "arrival_root": header[408:456].hex(), "active": header[456:504].hex()}
            count, frame_bytes = little(504, 8), little(512, 8)
            need(0 < count <= reference["node_limit"] and 109 * count <= frame_bytes <= 401 * count and
                 receipt["bytes"] == 520 + frame_bytes, "artifact frame cardinality or byte count differs")
            nodes, previous, consumed = {}, ZERO, 0
            for _ in range(count):
                prefix = stream.read(52)
                need(len(prefix) == 52, "truncated artifact frame prefix")
                identity, length = prefix[:48], int.from_bytes(prefix[48:], "little")
                need(identity > previous and length in (57, 147, 349), "artifact frame order, identity or width differs")
                payload = stream.read(length)
                need(len(payload) == length and tag("CupidCoin/entry-index-node/v1", payload) == identity and
                     (payload[0], length) in ((0, 349), (1, 147), (2, 57), (3, 57)), "artifact node hash or kind differs")
                nodes[identity] = payload
                previous, consumed = identity, consumed + 52 + length
            need(consumed == frame_bytes and stream.read(1) == b"", "artifact has missing or trailing bytes")
        reached = set()
        domains = ((0, "entries", oracle["entries"]), (2, "arrival_root", oracle["arrival"]), (3, "active", oracle["active"]))
        for kind, root_name, expected in domains:
            root = hex_bytes(binding[root_name], 48, "metadata root")
            need(root != ZERO, "nonempty fixture has a zero metadata root")
            pending, leaves, visits = [(root, 0, 0)], [], 0
            while pending:
                identity, bound_bits, bound_key = pending.pop()
                need(identity in nodes, "artifact is missing a referenced dependency")
                value = nodes[identity]
                reached.add(identity)
                visits += 1
                need(visits <= 2 * len(expected) - 1, "artifact tree exceeds its exact traversal count")
                if value[0] == 1:
                    bits, search_key = int.from_bytes(value[1:3], "little"), int.from_bytes(value[3:51], "big")
                    left, right = value[51:99], value[99:147]
                    need(bound_bits <= bits < 384 and search_key & ((1 << (384 - bits)) - 1) == 0 and
                         left != ZERO and right != ZERO and left != right, "artifact branch encoding differs")
                    need(search_key >> (384 - bound_bits) == bound_key >> (384 - bound_bits), "artifact branch incoming prefix differs")
                    pending.append((right, bits + 1, search_key | (1 << (383 - bits))))
                    pending.append((left, bits + 1, search_key))
                    need(len(pending) <= 385, "artifact traversal exceeds fixed-key depth")
                else:
                    need(value[0] == kind, "artifact leaf appears in the wrong domain")
                    search = value[1:49] if kind == 0 else value[:9] + bytes(39)
                    need(int.from_bytes(search, "big") >> (384 - bound_bits) == bound_key >> (384 - bound_bits),
                         "artifact leaf incoming prefix differs")
                    if kind == 0:
                        need(search in expected and value == expected[search], "artifact entry differs from retained history")
                        leaves.append(search)
                    else:
                        ordinal = int.from_bytes(value[1:9], "big")
                        need(ordinal == len(leaves) and ordinal in expected and value[9:] == expected[ordinal],
                             "artifact ordinal or block binding differs")
                        leaves.append(ordinal)
            exact(leaves, sorted(expected), "artifact complete leaf sequence")
            need(visits == 2 * len(expected) - 1, "artifact exact tree cardinality differs")
        need(reached == set(nodes), "artifact contains unreachable nodes")
        result = dict(receipt, nodes=count, frame_bytes=frame_bytes, binding=binding)
        evidence.artifact_cache[key] = result
    state = reference["database"]
    wanted = {"network": state["network"], "schema": 3, "parameters": state["parameters"], "genesis": state["genesis"],
              "arrivals": len(state["records"]), "anchor": reference["anchor"], "tip": state["tip"], "height": state["height"],
              "work": state["work"], "selected_root": state["selected_root"], "coins": state["coins"], "transaction_ids": state["history"]}
    exact({name: result["binding"][name] for name in wanted}, wanted, "artifact complete generation binding")
    return result


def resource_phase(value, allocated, body_bytes):
    fields(value, ("name", "milliseconds", "sqlite_bytes_before", "sqlite_bytes_after", "sqlite_peak_bytes_during_phase",
                   "cpp_allocations", "process_memory_before", "process_memory_after", "kernel_read_bytes",
                   "kernel_write_bytes", "kernel_cancelled_write_bytes"), "phase")
    elapsed = value["milliseconds"]
    need(type(elapsed) in (int, float) and math.isfinite(elapsed) and elapsed >= 0 and
         (Fraction(str(elapsed)) * 1000).denominator == 1, "elapsed time is not a nonnegative three-decimal value")
    for name in ("sqlite_bytes_before", "sqlite_bytes_after", "sqlite_peak_bytes_during_phase"):
        unsigned(value[name], name)
    need(value["sqlite_peak_bytes_during_phase"] >= max(value["sqlite_bytes_before"], value["sqlite_bytes_after"]),
         "SQLite high-water observation is below an endpoint")
    if allocated:
        classes = value["cpp_allocations"]
        need(type(classes) is list and len(classes) == 4, "missing allocation observation classes")
        for observed, size in zip(classes, (None, 1952, 3309, body_bytes)):
            fields(observed, ("requested_size_filter", "live_calls_before", "live_calls_after", "peak_live_calls",
                              "live_bytes_before", "live_bytes_after", "peak_live_bytes", "allocated_calls", "requested_bytes"), "allocation class")
            exact(observed["requested_size_filter"], size, "allocation size filter")
            for name, number in observed.items():
                if name != "requested_size_filter":
                    unsigned(number, name)
            for unit in ("calls", "bytes"):
                need(observed["peak_live_" + unit] >= max(observed["live_" + unit + "_before"], observed["live_" + unit + "_after"]),
                     "allocation high-water observation is below an endpoint")
    else:
        need(value["cpp_allocations"] is None, "ordinary report contains an allocation observer")
    for name in ("process_memory_before", "process_memory_after"):
        fields(value[name], ("rss_bytes", "anonymous_bytes", "process_lifetime_peak_rss_bytes"), "process memory")
        need(all(number is None or integer(number) for number in value[name].values()), "invalid process memory observation")
    for name in ("kernel_read_bytes", "kernel_write_bytes", "kernel_cancelled_write_bytes"):
        need(value[name] is None or integer(value[name]), "invalid process-attributed I/O observation")


def native_timing(value, displayed):
    fields(value, ("clock", "period_numerator", "period_denominator", "callback_count", "boundaries", *INTERVALS,
                   "whole_call_ticks"), "native timing")
    numerator, denominator = value["period_numerator"], value["period_denominator"]
    need(type(numerator) is type(denominator) is int and 0 < numerator < 1 << 63 and 0 < denominator < 1 << 63 and
         math.gcd(numerator, denominator) == 1, "invalid native clock period")
    exact(value["clock"], "steady_clock", "native clock")
    exact(value["callback_count"], 1, "callback count")
    times = value["boundaries"]
    need(type(times) is list and len(times) == 4 and all(type(item) is int and -(1 << 63) <= item < 1 << 63 for item in times),
         "native boundaries must be four signed int64 values")
    intervals = [right - left for left, right in zip(times, times[1:])]
    need(all(0 <= item <= U64 for item in intervals), "native boundaries move backward or overflow")
    for name, actual in zip(INTERVALS, intervals):
        unsigned(value[name], name)
        exact(value[name], actual, name)
    unsigned(value["whole_call_ticks"], "whole call")
    exact(value["whole_call_ticks"], sum(intervals), "native interval sum")
    exact_ms = Fraction(value["whole_call_ticks"] * numerator * 1000, denominator)
    need(abs(Fraction(str(displayed)) - exact_ms) <= Fraction(500001, 1_000_000_000), "whole-call display does not round from native ticks")
    return {"numerator": numerator, "denominator": denominator}


def report_shape(report, expected, build, public):
    preparing = expected["stage"] == "prepare"
    keys = {"benchmark", "mode", "source_revision", "benchmark_source_sha256", "compiler", "build_type", "sanitizers",
            "allocation_observation", "openssl", "sqlite", "system", "fixture", "checkpointed_database_bytes",
            "state_checks_passed", "streaming_size_class_check", "positive_control_check", "phases", "limits"}
    if not preparing:
        keys |= {"startup_storage_report", "metadata_shadow"}
    fields(report, keys, "raw benchmark report")
    allocated = expected["variant"] == "allocation"
    for name, wanted in {"benchmark": "block_body_residency_v1", "mode": expected["mode"],
                         "source_revision": SOURCE_REVISION, "benchmark_source_sha256": build["benchmark_source"]["sha256"],
                         "allocation_observation": allocated, "build_type": "Release", "sanitizers": False,
                         "state_checks_passed": True, "positive_control_check": None,
                         "streaming_size_class_check": True if allocated and not preparing else None}.items():
        exact(report[name], wanted, "report " + name)
    for name in ("compiler", "openssl", "sqlite", "system"):
        need(type(report[name]) is str and report[name], "missing runtime context")
    exact(report["fixture"], public, "raw public fixture")
    unsigned(report["checkpointed_database_bytes"], "closed database bytes")
    strings(report["limits"], "missing resource observation scope")
    phases = ["prepare_fixture"] if preparing else ["cached_constructor"] + (
        [] if expected["mode"] == "shadow-open" else ["metadata_shadow_call"]) + ["close_node"]
    need(type(report["phases"]) is list and all(type(row) is dict for row in report["phases"]), "invalid phase list")
    exact([row.get("name") for row in report["phases"]], phases, "phase order")
    for row in report["phases"]:
        resource_phase(row, allocated, public["regular_body_bytes"])
    if allocated:
        observed = report["phases"][0]["cpp_allocations"][0]
        need(observed["allocated_calls"] > 0 and observed["requested_bytes"] > 0, "allocation observation is inactive")
    return {name: report[name] for name in ("compiler", "build_type", "sanitizers", "openssl", "sqlite", "system")}


def shadow_result(evidence, report, expected, reference, oracle, artifact_name, original_artifact):
    state = reference["database"]
    storage = {"tip": state["tip"], "block_records": len(state["records"]),
               "body_bytes": sum(row["body_bytes"] for row in state["records"]),
               "undo_bytes": sum(row["undo_bytes"] for row in state["records"]),
               "largest_record_payload_bytes": max(row["body_bytes"] + row["undo_bytes"] for row in state["records"]),
               "selected_coins": state["coins"], "selected_transaction_ids": state["history"],
               "branch_roots_verified": len(state["records"]), "anchored_blocks": 0}
    fields(report["startup_storage_report"], (*storage, "limits"), "startup storage accounting")
    exact({name: report["startup_storage_report"][name] for name in storage}, storage, "startup storage accounting")
    strings(report["startup_storage_report"]["limits"], "missing startup scope")
    value = report["metadata_shadow"]
    basic = ("selected_state", "literal_unanchored_open", "completed", "artifact", "timing")
    fields(value, basic if expected["mode"] == "shadow-open" else (*basic, "limits"), "shadow result")
    exact(value["selected_state"], expected["selected_state"], "selected-state mode")
    exact(value["literal_unanchored_open"], True, "unanchored provenance")
    exact(value["completed"], True, "completed shadow call")
    if expected["mode"] == "shadow-open":
        need(value["artifact"] is value["timing"] is artifact_name is None, "open-only result contains artifact work")
        return None, None
    strings(value["limits"], "missing shadow timing scope")
    actual = artifact(evidence, artifact_name, reference, oracle)
    wanted = {"path": original_artifact, "nodes": actual["nodes"], "frame_bytes": actual["frame_bytes"],
              "file_bytes": actual["bytes"], "max_nodes": reference["node_limit"], "max_file_bytes": reference["byte_limit"],
              "binding": actual["binding"]}
    exact(value["artifact"], wanted, "artifact report and retained bytes")
    return actual, native_timing(value["timing"], report["phases"][1]["milliseconds"])


def schedule():
    result = []
    def append(case, stage, variant="ordinary", state=None, mode="prepare-authenticated", repetition=0, position=0):
        label = "prepare-" + case["id"] if stage == "prepare" else (
            ("seed-" if stage == "seed" else variant + "-") + case["id"] + "-" + state + "-" + mode + "-r" + str(repetition))
        result.append({"case": case, "stage": stage, "variant": variant, "selected_state": state, "mode": mode,
                       "repetition": repetition, "order_in_round": position, "label": label, "number": f"{len(result) + 1:04d}"})
    for case in CASES:
        append(case, "prepare")
    for position, case in enumerate(CASES, 1):
        append(case, "seed", state="resident", mode="shadow-export", position=position)
    # Literal round/case rotations make the required command order reviewable.
    for repetition, rotations in enumerate((((0, 0), (1, 1)), ((1, 3), (0, 2)), ((0, 4), (1, 5))), 1):
        for case_index, shift in rotations:
            for position, (state, mode) in enumerate(CONFIGURATIONS[shift:] + CONFIGURATIONS[:shift], 1):
                append(CASES[case_index], "sample", state=state, mode=mode, repetition=repetition, position=position)
    for case_index, shift in ((1, 4), (0, 3)):
        for position, (state, mode) in enumerate(CONFIGURATIONS[shift:] + CONFIGURATIONS[:shift], 1):
            append(CASES[case_index], "sample", "allocation", state, mode, 1, position)
    need(len(result) == 52, "internal finite schedule differs")
    return result


def measured_provenance(evidence):
    invocation = evidence.json("measurements/invocation.json")
    fields(invocation, ("schema", "started_utc", "output", "filesystem", "timeout_seconds", "source_revision", "cases",
                        "configurations", "ordinary_repetitions", "allocation_repetitions", "expected_commands", "order",
                        "path_scope", "limits"), "measurement invocation")
    for name, wanted in {"schema": "metadata-shadow-measurement-v1", "source_revision": SOURCE_REVISION,
                         "cases": list(CASES), "configurations": [list(row) for row in CONFIGURATIONS],
                         "ordinary_repetitions": 3, "allocation_repetitions": 1, "expected_commands": 52}.items():
        exact(invocation[name], wanted, "invocation " + name)
    original = original_path(invocation["output"])
    timestamp(invocation["started_utc"])
    need(type(invocation["timeout_seconds"]) is int and 1 <= invocation["timeout_seconds"] <= 3600, "invalid command timeout")
    fields(invocation["filesystem"], ("mountpoint", "filesystem", "source"), "recorded filesystem")
    need(invocation["filesystem"]["filesystem"] == "ext4", "recorded measurements did not use ext4")
    if invocation["filesystem"]["mountpoint"] != "/":
        original_path(invocation["filesystem"]["mountpoint"])
    need(type(invocation["filesystem"]["source"]) is str and invocation["filesystem"]["source"], "missing recorded mount source")
    strings(invocation["limits"], "missing measurement limitations")
    for name in ("order", "path_scope"):
        need(type(invocation[name]) is str and invocation[name], "missing invocation scope")
    provenance = evidence.json("measurements/provenance.json")
    fields(provenance, ("build", "retained", "scope"), "measurement provenance")
    need(type(provenance["scope"]) is str and provenance["scope"], "missing provenance scope")
    build = provenance["build"]
    fields(build, ("source_revision", "ordinary", "allocation", "benchmark_source", "evidence"), "normalized build pins")
    exact(build["source_revision"], SOURCE_REVISION, "qualified source revision")
    need(type(build["evidence"]) is list and 1 <= len(build["evidence"]) <= 64, "missing qualification receipts")
    for row in [build[name] for name in ("ordinary", "allocation", "benchmark_source")] + build["evidence"]:
        fields(row, ("path", "sha256", "bytes"), "normalized pinned file")
        original_path(row["path"])
        hex_bytes(row["sha256"], 32, "pinned SHA-256")
        unsigned(row["bytes"], "pinned file bytes")
    need(build["ordinary"]["path"] != build["allocation"]["path"] and
         build["ordinary"]["sha256"] != build["allocation"]["sha256"], "measured variants are not distinct")
    need(PurePosixPath(build["benchmark_source"]["path"]).name == "block_body_bench.cpp", "wrong retained benchmark source")
    retained = provenance["retained"]
    names = ["measurement-runner.py", "builds-input.json", "block_body_bench.cpp"] + [
        f"source-build-evidence-{index:03d}" for index in range(len(build["evidence"]))]
    need(type(retained) is list and len(retained) == len(names), "incomplete retained provenance copies")
    for row, name in zip(retained, names):
        fields(row, ("path", "sha256", "bytes", "retained"), "retained provenance pin")
        original_path(row["path"])
        exact(row["retained"], "provenance/" + name, "retained provenance path")
        exact({key: row[key] for key in ("bytes", "sha256")}, evidence.receipt("measurements/" + row["retained"]),
              "retained provenance bytes")
    exact(retained[0]["sha256"], RUNNER_SHA, "measurement driver source")
    for row, wanted in zip(retained[2:], [build["benchmark_source"], *build["evidence"]]):
        exact({name: row[name] for name in ("path", "sha256", "bytes")}, wanted, "build receipt retention")
    supplied = evidence.json("measurements/provenance/builds-input.json")
    wanted = {"schema": "metadata-shadow-builds-v1", "source_revision": SOURCE_REVISION,
              **{name: {key: build[name][key] for key in ("path", "sha256")} for name in ("ordinary", "allocation", "benchmark_source")},
              "evidence": [{key: row[key] for key in ("path", "sha256")} for row in build["evidence"]]}
    exact(supplied, wanted, "supplied build manifest")
    mapped = []
    for variant in ("ordinary", "allocation"):
        row = build[variant]
        name = "external/" + row["path"][1:]
        exact(evidence.receipt(name), {key: row[key] for key in ("bytes", "sha256")}, "retained measured executable")
        mapped.append({"variant": variant, "archive_path": name, **row})
    rechecks = evidence.json("measurements/rechecks.json")
    fields(rechecks, ("recorded_utc", "files", "fixtures", "complete_input_set", "passed"), "measurement input rechecks")
    timestamp(rechecks["recorded_utc"])
    exact(rechecks["complete_input_set"], True, "complete input recheck set")
    exact(rechecks["passed"], True, "input recheck result")
    expected_files = [dict(row, original_matches=True, retained_matches=True) for row in retained]
    expected_files += [dict(build[name], variant=name, original_matches=True) for name in ("ordinary", "allocation")]
    exact(rechecks["files"], expected_files, "recorded before/after pins")
    exact(rechecks["fixtures"], [{"directory": original + "/fixtures/" + case["id"], "matches": True, "seed_matches": True}
                                 for case in CASES], "recorded immutable fixture guards")
    need(any(row["sha256"] == PACKAGER_SHA for row in evidence.rows.values() if row["type"] != "directory"),
         "the exact package producer source is not retained")
    return invocation, build, mapped


def raw_command(evidence, expected, original, build, timeout, reference):
    number, mode = expected["number"], expected["mode"]
    directory = "commands/" + number + "-" + expected["label"]
    prefix = "measurements/" + directory
    files = evidence.listing(prefix)
    exact([row["path"] for row in files], ["command.json", "exit.json", "exit.txt", "stderr.txt", "stdout.json"], "raw command files")
    command = evidence.json(prefix + "/command.json")
    fields(command, ("argv", "cwd", "binary", "timeout_seconds", "expected_returncode", "started_utc"), "raw command")
    pin = build[expected["variant"]]
    node = original + ("/fixtures/" + expected["case"]["id"] if expected["stage"] == "prepare" else "/clones/" + number)
    argv = [pin["path"], "--mode", mode, "--directory", node, "--source-revision", SOURCE_REVISION,
            "--source-sha256", build["benchmark_source"]["sha256"]]
    artifact_relative = None
    if expected["stage"] == "prepare":
        case = expected["case"]
        argv += ["--blocks", str(case["blocks"]), "--spends", "2", "--grow-state", "0"]
        if case["branches"]:
            argv += ["--inactive-branches", "2", "--inactive-depth", "32"]
    else:
        argv += ["--selected-state", expected["selected_state"]]
        if mode != "shadow-open":
            artifact_number = number if mode == "shadow-export" else f"{3 + CASES.index(expected['case']):04d}"
            artifact_relative = "artifacts/" + artifact_number + ".shadow"
            argv += ["--shadow-file", original + "/" + artifact_relative,
                     "--shadow-max-nodes", str(reference["node_limit"]), "--shadow-max-bytes", str(reference["byte_limit"])]
    exact(command["argv"], argv, "finite benchmark argument list")
    exact(command["cwd"], original, "command working directory")
    exact(command["binary"], pin, "command executable pin")
    exact(command["timeout_seconds"], timeout, "command timeout")
    exact(command["expected_returncode"], 0, "expected command exit")
    timestamp(command["started_utc"])
    status = evidence.json(prefix + "/exit.json")
    fields(status, ("returncode", "timed_out", "spawn_error", "binary_after", "finished_utc", "wall_seconds", "outputs"), "raw command status")
    for name, value in {"returncode": 0, "timed_out": False, "spawn_error": None,
                        "binary_after": {key: pin[key] for key in ("bytes", "sha256")},
                        "outputs": {name: evidence.receipt(prefix + "/" + name) for name in ("stdout.json", "stderr.txt")}}.items():
        exact(status[name], value, "command status " + name)
    timestamp(status["finished_utc"])
    need(type(status["wall_seconds"]) in (int, float) and math.isfinite(status["wall_seconds"]) and status["wall_seconds"] >= 0,
         "invalid outer command duration")
    exact(evidence.data(prefix + "/exit.txt", 32), b"0\n", "command exit sidecar")
    exact(evidence.data(prefix + "/stderr.txt", 0), b"", "successful command stderr")
    report = evidence.json(prefix + "/stdout.json")
    saved = {"directory": directory, "label": expected["label"], "variant": expected["variant"], "mode": mode, **status}
    return directory, report, saved, artifact_relative


def observation_catalog(evidence, relative, original_directory, retained_directory, reference_state):
    value = evidence.json("measurements/" + relative)
    fields(value, ("directory", "recorded_utc", "files", "database"), "post-command catalog")
    exact(value["directory"], original_directory, "catalog directory")
    timestamp(value["recorded_utc"])
    # The retained directory is bound by the caller, never opened at its original path.
    exact(value["files"], evidence.listing(retained_directory), "retained post-command files")
    actual, _ = database(evidence, retained_directory)
    exact(value["database"], actual, "post-command database catalog")
    if reference_state is not None:
        exact(actual, reference_state, "post-command logical database state")
    return value


def span(values):
    ordered = sorted(values)
    need(len(ordered) in (1, 3), "unexpected finite observation count")
    return {"samples": values, "minimum": ordered[0], "median": ordered[len(ordered) // 2], "maximum": ordered[-1]}


def derived_comparison(samples, references, period, limits):
    groups = []
    for case in CASES:
        for variant in ("ordinary", "allocation"):
            for selected, mode in CONFIGURATIONS:
                rows = sorted((row for row in samples if (row["case_id"], row["variant"], row["selected_state"], row["mode"]) ==
                               (case["id"], variant, selected, mode)), key=lambda row: row["repetition"])
                need(len(rows) == (3 if variant == "ordinary" else 1), "incomplete independent observation group")
                group = {"case_id": case["id"], "variant": variant, "selected_state": selected, "mode": mode,
                         "commands": [row["command_directory"] for row in rows], "phases": {}}
                for index, phase in enumerate(rows[0]["report"]["phases"]):
                    observed = [row["report"]["phases"][index] for row in rows]
                    group["phases"][phase["name"]] = {
                        "displayed_milliseconds": span([row["milliseconds"] for row in observed]),
                        "sqlite_peak_bytes": span([row["sqlite_peak_bytes_during_phase"] for row in observed]),
                        "rss_after_bytes": [row["process_memory_after"]["rss_bytes"] for row in observed],
                        "cpp_total_class": [row["cpp_allocations"][0] for row in observed] if variant == "allocation" else None}
                if mode != "shadow-open":
                    native = {}
                    for name in (*INTERVALS, "whole_call_ticks"):
                        ticks = [row["report"]["metadata_shadow"]["timing"][name] for row in rows]
                        floored = [int(Fraction(value * period["numerator"] * 1_000_000_000, period["denominator"])) for value in ticks]
                        native[name] = {"ticks": span(ticks), "nanoseconds_floor_per_sample": span(floored)}
                    group.update(native_timing=native, artifact=references[case["id"]]["seed_artifact"])
                groups.append(group)
    return {"schema": "metadata-shadow-comparison-v1", "native_clock_period": period,
            "milliseconds_scope": "Producer values rounded to three decimals; native shadow intervals are checked and retained separately.",
            "memory_scope": "Ranges are repeated observations, never sums of simultaneous memory. Raw reports retain every counter.",
            "groups": groups, "limits": limits}


def reconcile_measurements(raw, rows):
    evidence = Evidence(raw, rows)
    invocation, build, mapped = measured_provenance(evidence)
    original, matrix = invocation["output"], schedule()
    need("measurements/failure.json" not in evidence.rows, "measurement capture retained a failure")
    summary = evidence.json("measurements/summary.json")
    fields(summary, ("schema", "status", "finished_utc", "preparations", "seed_exports", "ordinary_samples", "allocation_samples",
                     "validated_artifact_calls_including_seeds", "commands", "source_revision", "samples_sha256", "comparison_sha256", "limits"),
           "measurement completion")
    for name, wanted in {"schema": "metadata-shadow-measurement-v1", "status": "passed", "preparations": 2,
                         "seed_exports": 2, "ordinary_samples": 36, "allocation_samples": 12,
                         "validated_artifact_calls_including_seeds": 34, "source_revision": SOURCE_REVISION,
                         "samples_sha256": evidence.receipt("measurements/samples.jsonl")["sha256"],
                         "comparison_sha256": evidence.receipt("measurements/comparison.json")["sha256"],
                         "limits": invocation["limits"]}.items():
        exact(summary[name], wanted, "completion " + name)
    timestamp(summary["finished_utc"])
    encoded_samples = evidence.data("measurements/samples.jsonl", 16 * 1024 * 1024)
    need(encoded_samples.endswith(b"\n") and all(encoded_samples.splitlines()), "sample JSONL has blank or incomplete records")
    samples = [json.loads(line, object_pairs_hook=unique, parse_constant=constant) for line in encoded_samples.splitlines()]
    seeds = evidence.json("measurements/seeds.json")
    need(type(seeds) is list and len(seeds) == 2 and len(samples) == 48, "measurement row count differs")
    expected_command_files = {"measurements/commands/" + row["number"] + "-" + row["label"] + "/" + name
                              for row in matrix for name in ("command.json", "exit.json", "exit.txt", "stderr.txt", "stdout.json")}
    actual_command_files = {name for name, row in evidence.rows.items() if name.startswith("measurements/commands/") and row["type"] != "directory"}
    exact(actual_command_files, expected_command_files, "complete raw command set")
    references, oracles, commands, period, runtime = {}, {}, [], None, None
    seed_index = sample_index = artifact_calls = 0
    for expected in matrix:
        case, number = expected["case"], expected["number"]
        reference = references.get(case["id"])
        directory, report, command, artifact_relative = raw_command(evidence, expected, original, build,
                                                                   invocation["timeout_seconds"], reference)
        commands.append(command)
        if expected["stage"] == "prepare":
            reference, oracle = fixture(evidence, case, report)
            original_directory = original + "/fixtures/" + case["id"]
            after_path = "catalogs/" + number + "-after.json"
            after = observation_catalog(evidence, after_path, original_directory, "measurements/fixtures/" + case["id"], reference["database"])
            exact(evidence.json("measurements/catalogs/" + number + "-before.json"),
                  {"stage": "prepare", "directory": original_directory, "exists": False, "case": case}, "fresh preparation catalog")
            reference.update(directory=original_directory, files=after["files"], preparation_command=directory, after_catalog=after_path)
            exact(evidence.json("measurements/catalogs/" + case["id"] + "-fixture.json"), reference, "retained fixture catalog")
            references[case["id"]], oracles[case["id"]] = reference, oracle
            physical = "measurements/fixtures/" + case["id"] + "/chainstate.sqlite"
        else:
            oracle = oracles[case["id"]]
            current = seeds[seed_index] if expected["stage"] == "seed" else samples[sample_index]
            seed_index += expected["stage"] == "seed"
            sample_index += expected["stage"] == "sample"
            fields(current, ("case_id", "stage", "variant", "selected_state", "mode", "repetition", "order_in_round", "command_directory",
                             "clone", "before_catalog", "after_catalog", "artifact_after_catalog", "artifact", "raw_stdout_sha256", "report"),
                   "retained sample")
            before_path, after_path = "catalogs/" + number + "-before.json", "catalogs/" + number + "-after.json"
            original_directory = original + "/clones/" + number
            original_artifact = original + "/" + artifact_relative if artifact_relative is not None else None
            for name, wanted in {"case_id": case["id"], "stage": expected["stage"], "variant": expected["variant"],
                                 "selected_state": expected["selected_state"], "mode": expected["mode"], "repetition": expected["repetition"],
                                 "order_in_round": expected["order_in_round"], "command_directory": directory, "clone": "clones/" + number,
                                 "before_catalog": before_path, "after_catalog": after_path,
                                 "artifact_after_catalog": "catalogs/" + number + "-artifact-after.json" if artifact_relative else None,
                                 "raw_stdout_sha256": command["outputs"]["stdout.json"]["sha256"], "report": report}.items():
                exact(current[name], wanted, "sample " + name)
            before = {"stage": expected["stage"], "case": case, "variant": expected["variant"], "mode": expected["mode"],
                      "selected_state": expected["selected_state"], "repetition": expected["repetition"],
                      "order_in_round": expected["order_in_round"], "source": reference["directory"], "clone": original_directory,
                      "source_files": reference["files"], "clone_files": reference["files"], "clone_database": reference["database"]}
            exact(evidence.json("measurements/" + before_path), before, "recorded byte-identical clone input")
            after = observation_catalog(evidence, after_path, original_directory, "measurements/clones/" + number, reference["database"])
            original_manifest = next(row for row in reference["files"] if row["path"] == MANIFEST)
            exact(next(row for row in after["files"] if row["path"] == MANIFEST), original_manifest, "unchanged clone manifest")
            result, observed_period = shadow_result(evidence, report, expected, reference, oracle,
                "measurements/" + artifact_relative if artifact_relative else None, original_artifact)
            if result is not None:
                artifact_calls += 1
                exact(current["artifact"], dict(result, path=artifact_relative), "sample artifact receipt")
                observed = evidence.json("measurements/" + current["artifact_after_catalog"])
                fields(observed, ("path", "exists", "recorded_utc", "bytes", "sha256", "decoded"), "post-command artifact")
                timestamp(observed["recorded_utc"])
                exact({key: value for key, value in observed.items() if key != "recorded_utc"},
                      {"path": original_artifact, "exists": True, "bytes": result["bytes"], "sha256": result["sha256"], "decoded": result},
                      "retained artifact observation")
                if expected["stage"] == "seed":
                    reference["seed_artifact"] = result
                else:
                    exact(result, reference["seed_artifact"], "identical artifacts across modes and representations")
                if period is None:
                    period = observed_period
                else:
                    exact(observed_period, period, "native clock period across processes")
            else:
                need(current["artifact"] is None, "open-only sample claims an artifact")
            physical = "measurements/clones/" + number + "/chainstate.sqlite"
        context = report_shape(report, expected, build, reference["public_fixture"])
        if runtime is None:
            runtime = context
        else:
            exact(context, runtime, "runtime context across all commands")
        exact(report["checkpointed_database_bytes"], evidence.receipt(physical)["bytes"], "actual closed database extent")
    exact(summary["commands"], commands, "complete summary/raw command reconciliation")
    need(seed_index == 2 and sample_index == 48 and artifact_calls == 34, "incomplete command reconciliation")
    comparison = derived_comparison(samples, references, period, invocation["limits"])
    exact(evidence.json("measurements/comparison.json"), comparison, "independently derived observations")
    environment = evidence.json("measurements/environment.json")
    fields(environment, ("schema", "python", "python_sqlite", "platform", "filesystem", "runtime", "native_clock_period",
                         "child_environment", "runner_launches_children_serially", "limits"), "recorded environment")
    for name, wanted in {"schema": "metadata-shadow-environment-v1", "filesystem": invocation["filesystem"], "runtime": runtime,
                         "native_clock_period": period, "child_environment": "inherited", "runner_launches_children_serially": True,
                         "limits": invocation["limits"]}.items():
        exact(environment[name], wanted, "environment " + name)
    for name in ("python", "python_sqlite", "platform"):
        need(type(environment[name]) is str and environment[name], "missing recorded environment value")
    return {"schema": "metadata-shadow-independent-reconciliation-v1", "status": "passed", "source_revision": SOURCE_REVISION,
            "runner_sha256": RUNNER_SHA, "fixtures": 2, "commands": 52, "preparations": 2, "seed_exports": 2,
            "ordinary_groups": 12, "ordinary_repetitions_per_group": 3, "ordinary_samples": 36, "allocation_samples": 12,
            "artifact_calls": artifact_calls, "distinct_artifact_contents": len(evidence.artifact_cache),
            "distinct_database_contents_checked": len(evidence.database_cache), "comparison_groups": len(comparison["groups"]),
            "mapped_measured_binaries": mapped, "native_clock_period": period, "runtime": runtime,
            "independent_restart_transcripts_checked": 2, "archived_code_executed": False,
            "qualification_reexecuted": False, "limits": [
                "Checks retained bytes and internal consistency; supplied revision labels and receipts do not attest compilation ancestry.",
                "Fixed read-only SQL queries check retained logical state and commitments. This is not an independent consensus or ML-DSA implementation.",
                "Literal unanchored schema-v3 opens validate retained block transactions, including input signatures on losing branches.",
                "Command outcomes and past before/after observations are retained evidence, not rerun measurements or atomic-snapshot proofs.",
                "Native ticks are compared only within each call; process clock epochs and independent memory peaks are not combined.",
                "Both measured GCC executables are hashed as data. Other qualification binaries need not be archived; no local qualification rerun is claimed."]}


def verify(package, output, require_published=False):
    components(package)
    components(output, missing_leaf=True)
    package, output = package.resolve(strict=True), output.resolve(strict=False)
    need(package.is_dir() and not output.exists() and not output.is_symlink() and output.parent.is_dir(),
         "package must exist and output must be fresh under an existing parent")
    need(package != output and package not in output.parents and output not in package.parents, "package/output overlap")
    mount = ext4(output.parent)
    verifier_before = digest(Path(__file__).resolve())
    published, outer_before, outer_directories = package_layout(package)
    need(published or not require_published, "final verification requires the complete published form and checksum manifest")
    if published:
        exact(outer_before["verify-package.py"], verifier_before, "published verifier source")
    before = {name: outer_before[name] for name in sorted(OUTPUTS)}
    receipt = read_json(package / "packaging.json")
    need(type(receipt) is dict and set(receipt) == {"schema", "status", "source_epoch", "configuration_sha256",
         "packager_sha256", "source_catalogs_equal", "configuration_rechecked", "packager_rechecked", "counts",
         "verification", "outputs", "single_output_limit_bytes_exclusive", "manifests", "limits"} and
         receipt.get("schema") == "metadata-shadow-evidence-package-v1" and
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
        phase = "reconcile raw measurement evidence without executing archived code"
        results = reconcile_measurements(raw, rows)
        save(output / "verification" / "measurement-reconciliation.json", results)
        phase = "recheck package and extraction"
        outer_after = package_layout(package)
        exact(outer_after[0], published, "package form after verification")
        exact(outer_after[1], outer_before, "all package files after verification")
        exact(outer_after[2], outer_directories, "package directories after verification")
        exact(check_extracted(raw, rows, generated), extracted, "extraction after verification")
        exact(digest(Path(__file__).resolve()), verifier_before, "verifier source after verification")
        report = {"schema": "metadata-shadow-evidence-publication-check-v1", "status": "passed", "package_files": before,
                  "package_form": "published" if published else "bare", "outer_manifest_checked": published,
                  "published_files": outer_before if published else {},
                  "verifier_sha256": verifier_before["sha256"], "source_epoch": EPOCH,
                  "extraction_filesystem": "ext4", "extraction_mount": mount, "counts": counts,
                  "extracted": extracted, "complete_single_gzip_member_checked": True, "uncompressed_tar": tar_receipt,
                  "measurement_verification": results, "limits": [
                      "Checks complete package preservation against its retained catalogs; it does not recreate an atomic source snapshot.",
                      "Independent reconciliation checks all 52 commands, two seed exports, 36 ordinary observations and 12 allocation observations.",
                      "The two measured executables are checked at external/<original absolute path without its leading slash>. Other pinned source/build files are checked through retained provenance copies.",
                      "No archived helper, Node, benchmark or compiler executes. SQLite is opened read-only to compare retained state and commitments.",
                      "Qualification logs and catalogs are preserved as evidence; not every qualification executable is archived, and qualification is not rerun.",
                      "Retained receipts do not independently attest historical measurements or every compiler and system dependency."]}
        save(output / "report.json", report)
        return report
    except BaseException as error:
        failure = {"schema": "metadata-shadow-evidence-publication-check-v1", "status": "failed", "phase": phase,
                   "error_type": type(error).__name__, "error": str(error), "traceback": traceback.format_exc(),
                   "partial_outputs_retained": True}
        if not (output / "report.json").exists():
            save(output / "report.json", failure)
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--package", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--require-published", action="store_true", help="require README, verifier, publication-check and complete outer SHA256SUMS")
    args = parser.parse_args()
    result = verify(args.package, args.output, args.require_published)
    print(json.dumps({"status": result["status"], "counts": result["counts"],
                      "package_files": result["package_files"], "measurement_commands": result["measurement_verification"]["commands"],
                      "ordinary_samples": result["measurement_verification"]["ordinary_samples"],
                      "allocation_samples": result["measurement_verification"]["allocation_samples"]}, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        print("publication verification interrupted; partial outputs retained", file=sys.stderr)
        sys.exit(130)
    except Exception as error:
        print(f"publication verification failed: {error}", file=sys.stderr)
        sys.exit(1)
