#!/usr/bin/env python3
"""Verify recorded private-index collection evidence without running a node."""
import argparse
import copy
import gzip
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import struct
import sys

SCHEMA = "cupid.private-index-collection.v1"
MAX_BLOCKS, MAX_INPUT_BYTES, MAX_FRAME_BYTES = 10000, 256 * 1024 * 1024, 64 * 1024
HEADER_BYTES, BLOCK_HEADER_BYTES, U64 = 184, 132, (1 << 64) - 1
HASH_FIELDS = ("entries_commitment", "arrivals_commitment", "active_commitment",
               "coins_commitment", "history_commitment", "state_commitment")
INDEX_SETTINGS = ("page_size", "auto_vacuum", "main_cache_size_setting")
EXTENTS = ("temporary_database", "rollback_journal", "wal", "main_database",
           "temporary_and_journal", "all_tracked")
SQLITE_COUNTERS = (
    ("sqlite_heap_bytes_before", "sqlite_heap_bytes_after", "sqlite_heap_peak_bytes"),
    ("sqlite_pagecache_overflow_bytes_before", "sqlite_pagecache_overflow_bytes_after", "sqlite_pagecache_overflow_peak_bytes"),
    ("sqlite_pagecache_used_pages_before", "sqlite_pagecache_used_pages_after", "sqlite_pagecache_used_peak_pages"),
)


class InvalidEvidence(ValueError):
    pass


def require(condition, reason):
    if not condition:
        raise InvalidEvidence(reason)


def unsigned(value, context, minimum=0):
    require(type(value) is int and minimum <= value <= U64, f"{context}: invalid unsigned integer")
    return value


def number(row, key, context, minimum=0):
    require(isinstance(row, dict) and key in row, f"{context}: missing {key}")
    return unsigned(row[key], f"{context}/{key}", minimum)


def hex_value(value, width, context):
    require(isinstance(value, str) and re.fullmatch(r"[0-9a-f]{" + str(width * 2) + "}", value),
            f"{context}: invalid lowercase hexadecimal value")
    return bytes.fromhex(value)


def tagged(tag, *parts):
    encoded = tag.encode("ascii")
    digest = hashlib.sha3_384(struct.pack("<I", len(encoded)) + encoded)
    for part in parts:
        digest.update(part)
    return digest.digest()


def unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"JSON contains duplicate key {key}")
        result[key] = value
    return result


def invalid_constant(value):
    raise InvalidEvidence(f"invalid JSON number {value}")


def parse_json(text, context):
    try:
        return json.loads(text, object_pairs_hook=unique_object,
                          parse_constant=invalid_constant)
    except (ValueError, TypeError) as error:
        raise InvalidEvidence(f"{context}: {error}") from error


def rows(path):
    require(path.is_file() and path.stat().st_size <= 32 * 1024 * 1024, f"{path}: missing or oversized JSONL")
    lines = path.read_text(encoding="utf-8").splitlines()
    require(lines and all(line.strip() for line in lines), f"{path}: empty JSONL row")
    result = [parse_json(line, f"{path}:{index}") for index, line in enumerate(lines, 1)]
    require(all(isinstance(row, dict) and row.get("schema") == SCHEMA for row in result),
            f"{path}: unsupported row schema")
    return result


def fixture(payload):
    """Check framing and commitments; consensus and signatures remain the benchmark's job."""
    require(HEADER_BYTES <= len(payload) <= MAX_INPUT_BYTES, "fixture: invalid byte count")
    fields = struct.unpack("<8sIIQQQ48s48s48s", payload[:HEADER_BYTES])
    magic, network, bits, maturity, halving, blocks, genesis, first, second = fields
    require(magic == b"CUPIGC01" and network == 0x43555052 and maturity == 1 and halving > 0,
            "fixture: unsupported header")
    require(2 <= blocks <= MAX_BLOCKS and any(genesis) and any(first) and any(second) and first != second,
            "fixture: invalid block count or identities")
    commitment = tagged("CupidCoin/private-index-fixture/start/v1", payload[:HEADER_BYTES])
    position, previous, frames = HEADER_BYTES, genesis, {}
    for height in range(1, blocks + 1):
        require(position + 4 <= len(payload), f"fixture: missing frame {height}")
        length = struct.unpack_from("<I", payload, position)[0]
        position += 4
        require(BLOCK_HEADER_BYTES + 4 <= length <= MAX_FRAME_BYTES and position + length <= len(payload),
                f"fixture: invalid frame length at {height}")
        body = payload[position:position + length]
        position += length
        require(struct.unpack_from("<I", body, 4)[0] == network and body[8:56] == previous and
                struct.unpack_from("<I", body, 112)[0] == bits and
                struct.unpack_from("<Q", body, 116)[0] == height,
                f"fixture: header sequence differs at {height}")
        transactions = struct.unpack_from("<I", body, BLOCK_HEADER_BYTES)[0]
        require(transactions == (1 if height == 1 else 2), f"fixture: wrong transaction count at {height}")
        cursor = BLOCK_HEADER_BYTES + 4
        for _ in range(transactions):
            require(cursor + 4 <= len(body), f"fixture: missing transaction length at {height}")
            size = struct.unpack_from("<I", body, cursor)[0]
            cursor += 4
            require(size > 0 and cursor + size <= len(body), f"fixture: truncated transaction at {height}")
            cursor += size
        require(cursor == len(body), f"fixture: trailing block bytes at {height}")
        previous = tagged("CupidCoin/block/v1", body[:BLOCK_HEADER_BYTES])
        commitment = tagged("CupidCoin/private-index-fixture/frame/v1", commitment,
                            tagged("CupidCoin/chainstate-block/v1", body))
        frames[height] = {"tip": previous.hex(), "commitment": commitment.hex()}
    require(position == len(payload), "fixture: trailing signed bytes")
    return {"sha256": hashlib.sha256(payload).hexdigest(), "bytes": len(payload), "blocks": blocks,
            "network": network, "bits": bits, "maturity": maturity, "halving": halving,
            "genesis": genesis.hex(), "frames": frames, "commitment": commitment.hex()}


def identity(value, height, source):
    context = f"identity at {height}"
    require(isinstance(value, dict), f"{context}: missing object")
    expected = {"height": height, "entry_count": height, "arrival_count": height, "active_count": height + 1,
                "selected_coins": 1 if height == 1 else 2, "selected_history": 2 * height - 1}
    for key, count in expected.items():
        require(number(value, key, context) == count, f"{context}: {key} differs from fixture shape")
    require(value.get("tip") == source["frames"][height]["tip"], f"{context}: tip differs from signed header")
    hex_value(value.get("work"), 64, context + "/work")
    for key in HASH_FIELDS:
        hex_value(value.get(key), 48, context + "/" + key)
    state = tagged("CupidCoin/private-index-bench/state/v1",
                   struct.pack("<QQ", value["selected_coins"], value["selected_history"]),
                   bytes.fromhex(value["coins_commitment"]), bytes.fromhex(value["history_commitment"])).hex()
    require(value["state_commitment"] == state, f"{context}: selected-state commitment differs")


def index_stats(value, context):
    for key in ("nodes", "page_count", "freelist_count", "logical_file_bytes", "reusable_bytes",
                "connection_cache_bytes_current", "connection_cache_writes_cumulative"):
        number(value, key, context)
    size = number(value, "page_size", context, 1)
    require(value["freelist_count"] <= value["page_count"] and
            value["logical_file_bytes"] == value["page_count"] * size and
            value["reusable_bytes"] == value["freelist_count"] * size,
            f"{context}: SQL page/free-byte accounting differs")
    require(type(value.get("auto_vacuum")) is int and value["auto_vacuum"] in (0, 1, 2),
            f"{context}: invalid auto_vacuum")
    require(type(value.get("main_cache_size_setting")) is int and
            -(1 << 63) <= value["main_cache_size_setting"] < (1 << 63),
            f"{context}: invalid cache setting")


def extent_snapshot(value, context):
    require(isinstance(value, dict), f"{context}: missing VFS object")
    for key in EXTENTS:
        number(value, key, context)
    require(value["temporary_and_journal"] == value["temporary_database"] + value["rollback_journal"] and
            value["all_tracked"] == value["temporary_and_journal"] + value["wal"] + value["main_database"],
            f"{context}: VFS live sums differ")


def measurement(value, before, after, context):
    for key in ("combined_pause_ns", "peak_live_requested_cpp_bytes", "cpp_allocation_calls",
                "cpp_requested_bytes", "own_cpp_bytes_live_at_return", "process_lifetime_peak_rss_bytes_after_call"):
        number(value, key, context)
    require(all(value[key] > 0 for key in ("cpp_allocation_calls", "cpp_requested_bytes", "peak_live_requested_cpp_bytes")),
            f"{context}: this collector's required C++ allocations were not observed")
    require(value["own_cpp_bytes_live_at_return"] <= value["peak_live_requested_cpp_bytes"] <= value["cpp_requested_bytes"],
            f"{context}: inconsistent allocation counters")
    require(before["process_lifetime_peak_rss_bytes"] <= value["process_lifetime_peak_rss_bytes_after_call"] <=
            after["process_lifetime_peak_rss_bytes"], f"{context}: collection lifetime RSS is outside its observation endpoints")
    for first, last, peak in SQLITE_COUNTERS:
        if any(key in value for key in (first, last, peak)):
            require(number(value, peak, context) >= max(number(value, first, context), number(value, last, context)),
                    f"{context}: SQLite highwater is below an endpoint")
    for key in ("temp_file_peak_bytes", "journal_peak_bytes"):
        require(key in value, f"{context}: missing {key}")
        if value[key] is not None:
            unsigned(value[key], context + "/" + key)
    extents = value.get("vfs_logical_extents")
    if extents is None:
        return
    require(isinstance(extents, dict), f"{context}: invalid VFS extents")
    for key in ("observer_size_queries", "tracked_files_before", "tracked_files_after",
                "persisted_closed_files_before", "persisted_closed_files_after"):
        number(extents, key, context + "/VFS")
    for name in EXTENTS:
        entry = extents.get(name)
        for key in ("before_bytes", "after_bytes", "peak_bytes"):
            number(entry, key, context + "/" + name)
        require(entry["peak_bytes"] >= max(entry["before_bytes"], entry["after_bytes"]),
                f"{context}/{name}: VFS peak is below an endpoint")
    for suffix in ("before_bytes", "after_bytes"):
        extent_snapshot({name: extents[name][suffix] for name in EXTENTS}, context + "/" + suffix)
        phase = suffix.removesuffix("_bytes")
        tracked = extents["tracked_files_" + phase]
        require(extents["persisted_closed_files_" + phase] <= tracked and
                (tracked > 0 or extents["all_tracked"][suffix] == 0),
                f"{context}: VFS file counts disagree with tracked extents")
    for combined, members in (("temporary_and_journal", ("temporary_database", "rollback_journal")),
                              ("all_tracked", ("temporary_database", "rollback_journal", "wal", "main_database"))):
        peak = extents[combined]["peak_bytes"]
        require(max(extents[name]["peak_bytes"] for name in members) <= peak <=
                sum(extents[name]["peak_bytes"] for name in members),
                f"{context}: impossible simultaneous VFS peak")
    require(value["temp_file_peak_bytes"] == extents["temporary_database"]["peak_bytes"] and
            value["journal_peak_bytes"] == extents["rollback_journal"]["peak_bytes"],
            f"{context}: VFS compatibility aliases differ")
    for row, suffix in ((before, "before_bytes"), (after, "after_bytes")):
        observed = row.get("vfs_current_logical_extents")
        if observed is not None:
            extent_snapshot(observed, context + "/" + suffix)
            require(observed == {name: extents[name][suffix] for name in EXTENTS},
                    f"{context}: VFS endpoints differ from checkpoint observations")


def collection(before, after, phase):
    context = f"{phase} at {after['identity']['height']}"
    value = after.get("collection")
    require(isinstance(value, dict), f"{context}: missing collection result")
    counts = {"owner": 2 * after["identity"]["selected_coins"] - 1,
              "metadata": 6 * after["identity"]["arrival_count"] - 1}
    for name in ("owner", "metadata"):
        report = value.get(name)
        old, new = before["indexes"][name], after["indexes"][name]
        for key in ("roots_verified", "nodes_retained", "nodes_removed", "file_bytes_before",
                    "file_bytes_after", "reusable_bytes_before", "reusable_bytes_after"):
            number(report, key, context + "/" + name)
        require(report["roots_verified"] == (1 if name == "owner" else 3) and
                new["nodes"] == counts[name] and report["nodes_retained"] == new["nodes"] and
                old["nodes"] >= new["nodes"] and report["nodes_removed"] == old["nodes"] - new["nodes"],
                f"{context}/{name}: root or exact retained/removed count differs")
        for suffix, observed in (("before", old), ("after", new)):
            require(report["file_bytes_" + suffix] == observed["logical_file_bytes"] and
                    report["reusable_bytes_" + suffix] == observed["reusable_bytes"],
                    f"{context}/{name}: report differs from SQL byte accounting")
        require(old["page_size"] == new["page_size"] and old["auto_vacuum"] == new["auto_vacuum"] and
                old["main_cache_size_setting"] == new["main_cache_size_setting"] and
                new["connection_cache_writes_cumulative"] >= old["connection_cache_writes_cumulative"],
                f"{context}/{name}: settings or cumulative cache writes changed inconsistently")
        if phase == "repeat":
            require(report["nodes_removed"] == 0, f"{context}/{name}: unchanged repeat removed nodes")
    measurement(value, before, after, context)


def verify_run(run, mode, source, recorded, require_observed=False):
    require(len(run) >= 3 and run[0].get("kind") == "start" and run[-1].get("kind") == "complete",
            f"{mode}: missing successful start or complete row")
    require(all(row.get("schema") == SCHEMA and row.get("mode") == mode for row in run),
            f"{mode}: mixed schema or mode")
    start, final = run[0], run[-1]
    for row in (start, final):
        require(row.get("input_sha256") == source["sha256"] and row.get("input_bytes") == source["bytes"] and
                row.get("blocks") == source["blocks"], f"{mode}: source identity differs")
    interval = number(start, "interval", mode, 1)
    require(interval <= source["blocks"] and start.get("network") == source["network"] and
            start.get("genesis") == source["genesis"] and start.get("coinbase_maturity") == source["maturity"] and
            start.get("halving_interval") == source["halving"] and start.get("fee_atomic_units") == 2000 and
            start.get("selected_coins_after_height_two") == 2, f"{mode}: fixture settings differ")
    for key in ("compiler", "build_type", "openssl", "sqlite"):
        require(isinstance(start.get(key), str) and start[key], f"{mode}: missing {key}")
    require(type(start.get("sanitizers_enabled")) is bool and isinstance(start.get("measurement_limits"), list) and
            start["measurement_limits"], f"{mode}: missing measurement context")
    enhanced = "vfs_observer" in start
    require(not require_observed or enhanced, f"{mode}: observed VFS/SQLite metrics are required")
    if enhanced:
        descriptor = start["vfs_observer"]
        require(isinstance(descriptor, dict) and descriptor.get("enabled") is True,
                f"{mode}: VFS observer is not enabled")
        require(isinstance(descriptor.get("underlying_name"), str) and descriptor["underlying_name"] and
                descriptor.get("sqlite_counter_probe_verified") is True and descriptor.get("mapped_fetches_allowed") is False and
                descriptor.get("named_delete_on_close_allowed") is False,
                f"{mode}: missing VFS backend or probe policy")
        for key in ("underlying_version", "max_tracked_files", "max_path_bytes", "fixed_observer_bytes"):
            number(descriptor, key, mode + "/VFS", 1)
    heights = sorted({1, source["blocks"], *range(interval, source["blocks"] + 1, interval)})
    phases = ("before", "after", "repeat") if mode == "collect" else ("before",)
    expected = [(height, phase) for height in heights for phase in phases]
    checkpoints = run[1:-1]
    require(len(checkpoints) == len(expected), f"{mode}: incomplete or additional checkpoints")
    previous, by_height, last_rss = None, {}, 0
    for row, (height, phase) in zip(checkpoints, expected):
        context = f"{mode}/{height}/{phase}"
        require(row.get("kind") == "checkpoint" and row.get("phase") == phase and
                row.get("input_sha256") == source["sha256"] and row.get("independent_state_verified") is True,
                f"{context}: invalid checkpoint")
        identity(row.get("identity"), height, source)
        require(row.get("consumed_frame_commitment") == source["frames"][height]["commitment"],
                f"{context}: consumed frame commitment differs")
        require(row.get("expected_current_owner_nodes") == 2 * row["identity"]["selected_coins"] - 1 and
                row.get("expected_current_metadata_nodes") == 6 * height - 1, f"{context}: expected tree size differs")
        require(isinstance(row.get("indexes"), dict) and set(row["indexes"]) == {"owner", "metadata"},
                f"{context}: missing private index observations")
        for name, stats in row["indexes"].items():
            index_stats(stats, context + "/" + name)
            require(stats["nodes"] >= row["expected_current_" + name + "_nodes"],
                    f"{context}/{name}: fewer SQL nodes than the live tree requires")
            if previous is not None:
                require(all(stats[key] == previous["indexes"][name][key] for key in INDEX_SETTINGS),
                        f"{context}/{name}: index settings changed within a replay")
        rss = number(row, "process_lifetime_peak_rss_bytes", context)
        require(rss >= last_rss, f"{context}: process-lifetime peak RSS decreased")
        last_rss = rss
        if "vfs_current_logical_extents" in row:
            extent_snapshot(row["vfs_current_logical_extents"], context)
        elif enhanced:
            raise InvalidEvidence(f"{context}: enabled VFS observer has no checkpoint")
        growth = row.get("since_previous_checkpoint")
        if phase == "before":
            require(row.get("collection") is None, f"{context}: unexpected collection")
            if previous is None:
                require(growth is None, f"{context}: first checkpoint has prior growth")
            else:
                require(isinstance(growth, dict) and set(growth) == {"owner", "metadata"},
                        f"{context}: missing checkpoint growth")
                for name in ("owner", "metadata"):
                    old, new = previous["indexes"][name], row["indexes"][name]
                    expected_growth = {"page_count_change": new["page_count"] - old["page_count"],
                                       "freelist_count_change": new["freelist_count"] - old["freelist_count"],
                                       "reusable_pages_decrease": max(0, old["freelist_count"] - new["freelist_count"])}
                    require(growth[name] == expected_growth, f"{context}/{name}: checkpoint growth differs")
            by_height[height] = row
        else:
            require(growth is None and row["identity"] == by_height[height]["identity"],
                    f"{context}: maintenance changed the complete identity")
            if enhanced:
                require(isinstance(row.get("collection"), dict) and
                        isinstance(row["collection"].get("vfs_logical_extents"), dict) and
                        all(key in row["collection"] for triple in SQLITE_COUNTERS for key in triple),
                        f"{context}: enabled observer has incomplete VFS/SQLite evidence")
                for suffix in ("before", "after"):
                    require(number(row["collection"]["vfs_logical_extents"], "tracked_files_" + suffix, context) <=
                            descriptor["max_tracked_files"], f"{context}: VFS tracker capacity exceeded")
            collection(previous, row, phase)
        previous = row
    identity(final.get("identity"), source["blocks"], source)
    require(final["identity"] == recorded["identity"] == by_height[source["blocks"]]["identity"] and
            final.get("frame_commitment") == source["commitment"] and
            final.get("independent_state_verified") is True and final.get("reopened_state_verified") is True and
            number(final, "checkpoints", mode) == len(heights) and
            number(final, "collections", mode) == (2 * len(heights) if mode == "collect" else 0) and
            number(final, "process_lifetime_peak_rss_bytes", mode) >= last_rss,
            f"{mode}: incomplete or inconsistent final/reopen evidence")
    return by_height


def verify_case(payload, recorded_rows, off, collected, require_observed=False):
    source = fixture(payload)
    require(len(recorded_rows) == 1, "record: expected one completed record")
    recorded = recorded_rows[0]
    require(recorded.get("schema") == SCHEMA and recorded.get("kind") == "recorded" and
            recorded.get("blocks") == source["blocks"] and recorded.get("input_sha256") == source["sha256"] and
            recorded.get("input_bytes") == source["bytes"] and recorded.get("frame_commitment") == source["commitment"] and
            recorded.get("independent_state_verified") is True, "record: signed input or completion differs")
    identity(recorded.get("identity"), source["blocks"], source)
    left = verify_run(off, "off", source, recorded, require_observed)
    right = verify_run(collected, "collect", source, recorded, require_observed)
    for key in ("interval", "compiler", "build_type", "sanitizers_enabled", "openssl", "sqlite",
                "vfs_observer", "measurement_limits", "limits"):
        require(off[0].get(key) == collected[0].get(key), f"off/collect: start context differs for {key}")
    require(left.keys() == right.keys(), "off/collect: checkpoint height sets differ")
    shared = sorted(left.keys() & right.keys())
    for height in shared:
        require(left[height]["identity"] == right[height]["identity"] and
                left[height]["consumed_frame_commitment"] == right[height]["consumed_frame_commitment"],
                f"off/collect: complete checkpoint identity differs at {height}")
        for name in ("owner", "metadata"):
            require(all(left[height]["indexes"][name][key] == right[height]["indexes"][name][key] for key in INDEX_SETTINGS),
                    f"off/collect: {name} settings differ at {height}")
    return source, len(shared)


def read_payload(path):
    with (gzip.open(path, "rb") if path.suffix == ".gz" else path.open("rb")) as stream:
        result = stream.read(MAX_INPUT_BYTES + 1)
    require(len(result) <= MAX_INPUT_BYTES, f"{path}: decompressed input exceeds limit")
    return result


def safe_path(root, name):
    value = PurePosixPath(name.replace("\\", "/"))
    require(not value.is_absolute() and ".." not in value.parts and ":" not in name and value.parts,
            f"manifest: unsafe relative path {name}")
    target = (root / Path(*value.parts)).resolve()
    require(target.is_relative_to(root.resolve()), f"manifest: path escapes root: {name}")
    return target


def hash_file(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for part in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(part)
    return digest.hexdigest()


def root_mappings(arguments, manifests, option):
    result = {}
    for argument in arguments:
        if "=" in argument:
            name, root = argument.split("=", 1)
        else:
            require(len(manifests) == 1, f"{option}: use MANIFEST=ROOT when there is not exactly one manifest")
            name, root = manifests[0].name, argument
        require(name in {path.name for path in manifests} and name not in result,
                f"{option}: unknown or repeated manifest {name}")
        result[name] = Path(root)
    return result


def manifests(archive, source_arguments, binary_arguments, check_dependencies):
    candidates = sorted(set(archive.glob("*.sha256")) | set(archive.glob("*sha256.txt")) |
                        ({archive / "SHA256SUMS"} if (archive / "SHA256SUMS").exists() else set()))
    source_maps = root_mappings(source_arguments, [p for p in candidates if "source" in p.name], "--source-root")
    binary_maps = root_mappings(binary_arguments, [p for p in candidates if "binary" in p.name], "--binary-root")
    summaries = []
    for path in candidates:
        root = source_maps.get(path.name) if "source" in path.name else (
            binary_maps.get(path.name) if "binary" in path.name else archive)
        dependencies = "dependenc" in path.name
        parsed = []
        for line in path.read_text(encoding="utf-8").splitlines():
            match = re.fullmatch(r"([0-9a-fA-F]{64}) [ *](.+)", line)
            require(match is not None, f"{path}: invalid SHA-256 manifest row")
            parsed.append((match[1].lower(), match[2]))
        require(parsed and len({name for _, name in parsed}) == len(parsed), f"{path}: empty or duplicate manifest")
        if root is None or (dependencies and not check_dependencies):
            summaries.append(f"{path.name}: catalog parsed; files not checked (supply the corresponding root/option)")
            continue
        names = set()
        for expected, name in parsed:
            target = Path(name) if dependencies and Path(name).is_absolute() else safe_path(root, name)
            if not target.exists() and root == archive and target.suffix == ".bin" and target.with_suffix(".bin.gz").exists():
                actual = hashlib.sha256(read_payload(target.with_suffix(".bin.gz"))).hexdigest()
            else:
                require(target.is_file(), f"{path.name}: missing {name}")
                actual = hash_file(target)
            require(actual == expected, f"{path.name}: SHA-256 differs for {name}")
            names.add(PurePosixPath(name.replace("\\", "/")).as_posix())
        if path.name == "SHA256SUMS":
            retained = {p.relative_to(archive).as_posix() for p in archive.rglob("*") if p.is_file() and
                        p != path and "__pycache__" not in p.parts}
            require(names == retained, "SHA256SUMS: retained-file coverage differs")
        summaries.append(f"{path.name}: verified {len(parsed)} file hashes")
    return summaries


def process_status(archive, stem):
    prefix = archive / "runs" / stem
    code = prefix.with_suffix(".exit.txt")
    error = prefix.with_suffix(".stderr.txt")
    require(code.is_file() and error.is_file(), f"{prefix}: missing process status or stderr evidence")
    require(code.read_text(encoding="utf-8").strip() == "0", f"{prefix}: process did not exit successfully")
    require(error.read_bytes() == b"", f"{prefix}: unexpected stderr")


def verify_vfs_self_check(results):
    require(len(results) == 1 and results[0].get("schema") == SCHEMA and results[0].get("kind") == "vfs-self-check",
            "VFS self-check: missing completed result")
    row, context = results[0], "VFS self-check"
    expected = {"overlap_peak_bytes": 300, "closed_journal_bytes": 200, "reset_baseline_bytes": 240,
                "separate_maxima_sum_bytes": 800, "simultaneous_peak_bytes": 500, "unlink_recreate_peak_bytes": 96,
                "cpp_allocations_in_observed_raw_operations": 0,
                "observation_failures_rejected_with_original_return_codes": 7}
    for key, value in expected.items():
        require(number(row, key, context) == value, f"{context}: unexpected {key}")
    number(row, "size_hint_extent_bytes", context, 12345)
    rounded = number(row, "chunk_rounded_extent_bytes", context, 18)
    require(rounded % 4096 == 0, f"{context}: chunk-rounded extent differs")
    number(row, "sql_persist_journal_bytes_after_close", context, 1)
    probe = row.get("sqlite_heap_probe")
    before = number(probe, "before_bytes", context)
    allocated = number(probe, "allocated_bytes", context)
    released = number(probe, "after_free_bytes", context)
    size = number(probe, "allocation_size_bytes", context, 4096)
    require(allocated - before == size and released == before,
            f"{context}: SQLite allocation probe did not observe and release the exact request")


def fixture_manifest(archive, sources):
    path = archive / "fixture-manifest.json"
    if not path.exists():
        return
    manifest = parse_json(path.read_text(encoding="utf-8"), str(path))
    require(isinstance(manifest, dict) and isinstance(manifest.get("fixtures"), list), "invalid fixture manifest")
    for case, source in sources.items():
        matches = [row for row in manifest["fixtures"] if isinstance(row, dict) and
                   (str(row.get("name")) in (str(case), f"{case}.bin") or row.get("blocks") == case)]
        require(len(matches) == 1, f"fixture manifest: missing or duplicate case {case}")
        row = matches[0]
        require(row.get("sha256") == source["sha256"] and row.get("uncompressed_bytes") == source["bytes"],
                f"fixture manifest: signed bytes differ for {case}")
        compressed = archive / "fixtures" / f"{case}.bin.gz"
        if "gzip_sha256" in row:
            require(compressed.is_file() and row["gzip_sha256"] == hash_file(compressed) and
                    row.get("gzip_bytes") == compressed.stat().st_size, f"fixture manifest: gzip differs for {case}")


def synthetic_case():
    """Small framing/log fixture for verifier tests; it is not a valid cryptocurrency chain."""
    blocks, network, bits = 4, 0x43555052, 0x207fffff
    genesis = bytes([17]) * 48
    payload = struct.pack("<8sIIQQQ48s48s48s", b"CUPIGC01", network, bits, 1, 150, blocks,
                          genesis, bytes([34]) * 48, bytes([51]) * 48)
    previous = genesis
    for height in range(1, blocks + 1):
        header = struct.pack("<II48s48sQIQQ", 1, network, previous, bytes(48), height, bits, height, 0)
        transactions = 1 if height == 1 else 2
        body = header + struct.pack("<I", transactions) + (struct.pack("<I", 1) + b"x") * transactions
        payload += struct.pack("<I", len(body)) + body
        previous = tagged("CupidCoin/block/v1", header)
    source = fixture(payload)
    def state(height):
        result = {"tip": source["frames"][height]["tip"], "work": "01" * 64, "height": height,
                  "entry_count": height, "arrival_count": height, "active_count": height + 1,
                  "selected_coins": 1 if height == 1 else 2, "selected_history": 2 * height - 1}
        for key in HASH_FIELDS:
            result[key] = hashlib.sha3_384(f"{height}/{key}".encode()).hexdigest()
        result["state_commitment"] = tagged("CupidCoin/private-index-bench/state/v1",
            struct.pack("<QQ", result["selected_coins"], result["selected_history"]),
            bytes.fromhex(result["coins_commitment"]), bytes.fromhex(result["history_commitment"])).hex()
        return result
    record = {"schema": SCHEMA, "kind": "recorded", "blocks": blocks, "input_sha256": source["sha256"],
              "input_bytes": len(payload), "frame_commitment": source["commitment"], "identity": state(blocks),
              "independent_state_verified": True}
    def stats(nodes, removed=0):
        return {"nodes": nodes, "page_count": 20, "page_size": 4096, "freelist_count": 2 + removed,
                "logical_file_bytes": 81920, "reusable_bytes": (2 + removed) * 4096, "auto_vacuum": 0,
                "main_cache_size_setting": -1024, "connection_cache_bytes_current": 65536,
                "connection_cache_writes_cumulative": 100}
    runs = {}
    for mode in ("off", "collect"):
        run = [{"schema": SCHEMA, "kind": "start", "mode": mode, "blocks": blocks, "interval": 2,
                "input_sha256": source["sha256"], "input_bytes": len(payload), "network": network,
                "genesis": genesis.hex(), "coinbase_maturity": 1, "halving_interval": 150,
                "fee_atomic_units": 2000, "selected_coins_after_height_two": 2, "compiler": "self-test",
                "build_type": "synthetic", "openssl": "none", "sqlite": "none",
                "sanitizers_enabled": False, "measurement_limits": ["synthetic verifier control"]}]
        previous = None
        for height in (1, 2, 4):
            ident = state(height)
            minimum = {"owner": 2 * ident["selected_coins"] - 1, "metadata": 6 * height - 1}
            before = {"schema": SCHEMA, "kind": "checkpoint", "mode": mode, "phase": "before",
                "input_sha256": source["sha256"], "consumed_frame_commitment": source["frames"][height]["commitment"],
                "identity": ident, "expected_current_owner_nodes": minimum["owner"],
                "expected_current_metadata_nodes": minimum["metadata"],
                "indexes": {name: stats(count + 5) for name, count in minimum.items()},
                "collection": None, "process_lifetime_peak_rss_bytes": 1000000,
                "since_previous_checkpoint": None, "independent_state_verified": True}
            if previous:
                before["since_previous_checkpoint"] = {name: {
                    "page_count_change": 0,
                    "freelist_count_change": before["indexes"][name]["freelist_count"] - previous["indexes"][name]["freelist_count"],
                    "reusable_pages_decrease": max(0, previous["indexes"][name]["freelist_count"] - before["indexes"][name]["freelist_count"])}
                    for name in minimum}
            run.append(before)
            previous = before
            if mode == "collect":
                for phase in ("after", "repeat"):
                    row = copy.deepcopy(before)
                    row["phase"], row["since_previous_checkpoint"] = phase, None
                    row["indexes"] = {name: stats(count, 5) for name, count in minimum.items()}
                    value = {"combined_pause_ns": 100, "peak_live_requested_cpp_bytes": 40,
                        "cpp_allocation_calls": 1, "cpp_requested_bytes": 40, "own_cpp_bytes_live_at_return": 0,
                        "process_lifetime_peak_rss_bytes_after_call": 1000000,
                        "temp_file_peak_bytes": None, "journal_peak_bytes": None}
                    for name in minimum:
                        old, new = previous["indexes"][name], row["indexes"][name]
                        value[name] = {"roots_verified": 1 if name == "owner" else 3,
                            "nodes_retained": new["nodes"], "nodes_removed": old["nodes"] - new["nodes"],
                            "file_bytes_before": old["logical_file_bytes"], "file_bytes_after": new["logical_file_bytes"],
                            "reusable_bytes_before": old["reusable_bytes"], "reusable_bytes_after": new["reusable_bytes"]}
                    row["collection"] = value
                    run.append(row)
                    previous = row
        run.append({"schema": SCHEMA, "kind": "complete", "mode": mode, "input_sha256": source["sha256"],
            "input_bytes": len(payload), "frame_commitment": source["commitment"], "blocks": blocks,
            "checkpoints": 3, "collections": 6 if mode == "collect" else 0, "identity": state(blocks),
            "process_lifetime_peak_rss_bytes": 1000000, "independent_state_verified": True,
            "reopened_state_verified": True})
        runs[mode] = run
    return payload, [record], runs["off"], runs["collect"]


def self_test():
    original = synthetic_case()
    verify_case(*original)
    def change_shared_identity(value):
        for row in value[3]:
            if row.get("kind") == "checkpoint" and row["identity"]["height"] == 2:
                row["identity"]["work"] = "02" * 64
        verify_run(value[3], "collect", fixture(value[0]), value[1][0])
    def change_cadence(value):
        value[2][0]["interval"] = 4
        value[2].pop(2)
        value[2][-1]["checkpoints"] = 2
        verify_run(value[2], "off", fixture(value[0]), value[1][0])
    def change_index_setting(value, key, setting):
        for row in value[2][1:-1]:
            stats = row["indexes"]["metadata"]
            stats[key] = setting
            stats["logical_file_bytes"] = stats["page_size"] * stats["page_count"]
            stats["reusable_bytes"] = stats["page_size"] * stats["freelist_count"]
        verify_run(value[2], "off", fixture(value[0]), value[1][0])
    mutations = [
        ("missing complete", lambda v: v[3].pop()),
        ("wrong digest", lambda v: v[2][0].update(input_sha256="00" * 32)),
        ("wrong frame commitment", lambda v: v[2][1].update(consumed_frame_commitment="00" * 48)),
        ("wrong identity", lambda v: v[3][4]["identity"].update(work="02" * 64)),
        ("different modes", change_shared_identity),
        ("wrong final identity", lambda v: v[1][0]["identity"].update(work="03" * 64)),
        ("missing repeat", lambda v: v[3].pop(3)),
        ("wrong retained count", lambda v: v[3][2]["collection"]["owner"].update(nodes_retained=999)),
        ("repeat removed nodes", lambda v: v[3][3]["collection"]["metadata"].update(nodes_removed=1)),
        ("wrong free bytes", lambda v: v[3][2]["indexes"]["owner"].update(reusable_bytes=1)),
        ("impossible free pages", lambda v: v[2][1]["indexes"]["metadata"].update(freelist_count=100)),
        ("wrong report bytes", lambda v: v[3][2]["collection"]["metadata"].update(file_bytes_after=0)),
        ("boolean counter", lambda v: v[3][2]["collection"]["owner"].update(roots_verified=True)),
        ("missing independent check", lambda v: v[3][1].update(independent_state_verified=False)),
        ("missing reopen check", lambda v: v[3][-1].update(reopened_state_verified=False)),
        ("wrong collection count", lambda v: v[3][-1].update(collections=5)),
        ("different compiler", lambda v: v[3][0].update(compiler="different")),
        ("independently valid different cadence", change_cadence),
        ("different cache setting", lambda v: change_index_setting(v, "main_cache_size_setting", -2048)),
        ("different page size", lambda v: change_index_setting(v, "page_size", 8192)),
        ("different auto-vacuum mode", lambda v: change_index_setting(v, "auto_vacuum", 2)),
        ("changed settings within replay", lambda v: v[2][2]["indexes"]["metadata"].update(main_cache_size_setting=-2048)),
        ("wrong checkpoint growth", lambda v: v[3][4]["since_previous_checkpoint"]["owner"].update(page_count_change=1)),
        ("wrong allocation accounting", lambda v: v[3][2]["collection"].update(peak_live_requested_cpp_bytes=41)),
        ("inactive allocation observer", lambda v: v[3][2]["collection"].update(cpp_allocation_calls=0, cpp_requested_bytes=0,
                                                                              peak_live_requested_cpp_bytes=0, own_cpp_bytes_live_at_return=0)),
        ("collection RSS below prior lifetime peak", lambda v: v[3][2]["collection"].update(process_lifetime_peak_rss_bytes_after_call=999999)),
        ("trailing signed bytes", lambda v: v.__setitem__(0, v[0] + b"x")),
        ("truncated signed bytes", lambda v: v.__setitem__(0, v[0][:-1])),
        ("changed signed bytes", lambda v: v.__setitem__(0, v[0][:-1] + b"y")),
    ]
    for label, mutate in mutations:
        value = list(copy.deepcopy(original))
        mutate(value)
        try:
            verify_case(*value)
        except InvalidEvidence:
            continue
        raise InvalidEvidence(f"self-test accepted {label}")
    enhanced = list(copy.deepcopy(original))
    endpoints = dict(zip(EXTENTS, (100, 20, 0, 1000, 120, 1120)))
    peaks = dict(zip(EXTENTS, (110, 50, 0, 1000, 130, 1130)))
    for run in enhanced[2:]:
        run[0]["vfs_observer"] = {"enabled": True, "underlying_name": "synthetic", "underlying_version": 3,
                                "max_tracked_files": 64, "max_path_bytes": 1024, "fixed_observer_bytes": 100000,
                                "sqlite_counter_probe_verified": True, "mapped_fetches_allowed": False,
                                "named_delete_on_close_allowed": False}
        for row in run[1:-1]:
            row["vfs_current_logical_extents"] = endpoints.copy()
            if row["collection"] is None:
                continue
            measured = row["collection"]
            measured["temp_file_peak_bytes"], measured["journal_peak_bytes"] = 110, 50
            measured["vfs_logical_extents"] = {
                name: {"before_bytes": endpoints[name], "after_bytes": endpoints[name], "peak_bytes": peaks[name]}
                for name in EXTENTS}
            measured["vfs_logical_extents"].update(observer_size_queries=4, tracked_files_before=3,
                tracked_files_after=3, persisted_closed_files_before=0, persisted_closed_files_after=0)
            for first, last, peak in SQLITE_COUNTERS:
                measured[first], measured[last], measured[peak] = 10, 20, 30
    verify_case(*enhanced, require_observed=True)
    def change_observers(value, key, setting):
        for run in value[2:]:
            run[0]["vfs_observer"][key] = setting
    def remove_observer_field(value, key):
        for run in value[2:]:
            del run[0]["vfs_observer"][key]
    vfs_mutations = [
        ("peak below endpoint", lambda v: v[3][2]["collection"]["vfs_logical_extents"]["main_database"].update(peak_bytes=999)),
        ("sum of unrelated peaks", lambda v: v[3][2]["collection"]["vfs_logical_extents"]["all_tracked"].update(peak_bytes=2000)),
        ("incorrect VFS alias", lambda v: v[3][2]["collection"].update(temp_file_peak_bytes=109)),
        ("incorrect VFS endpoint", lambda v: v[3][2]["vfs_current_logical_extents"].update(main_database=999)),
        ("negative observer count", lambda v: v[3][2]["collection"]["vfs_logical_extents"].update(observer_size_queries=-1)),
        ("closed files exceed tracked files", lambda v: v[3][2]["collection"]["vfs_logical_extents"].update(persisted_closed_files_before=4)),
        ("nonzero extents without tracked files", lambda v: v[3][2]["collection"]["vfs_logical_extents"].update(tracked_files_after=0)),
        ("tracker capacity exceeded", lambda v: v[3][2]["collection"]["vfs_logical_extents"].update(tracked_files_after=65)),
        ("SQLite peak below baseline", lambda v: v[3][2]["collection"].update(sqlite_heap_peak_bytes=1)),
        ("different VFS context", lambda v: v[3][0]["vfs_observer"].update(underlying_name="different")),
        ("missing VFS probe", lambda v: remove_observer_field(v, "sqlite_counter_probe_verified")),
        ("unsupported named delete-on-close policy", lambda v: change_observers(v, "named_delete_on_close_allowed", True)),
        ("missing named delete-on-close policy", lambda v: remove_observer_field(v, "named_delete_on_close_allowed")),
    ]
    for label, mutate in vfs_mutations:
        value = copy.deepcopy(enhanced)
        mutate(value)
        try:
            verify_case(*value, require_observed=True)
        except InvalidEvidence:
            continue
        raise InvalidEvidence(f"self-test accepted {label}")
    observer_check = {"schema": SCHEMA, "kind": "vfs-self-check", "overlap_peak_bytes": 300,
        "closed_journal_bytes": 200, "reset_baseline_bytes": 240, "separate_maxima_sum_bytes": 800,
        "simultaneous_peak_bytes": 500, "unlink_recreate_peak_bytes": 96, "size_hint_extent_bytes": 12345,
        "chunk_rounded_extent_bytes": 4096, "sql_persist_journal_bytes_after_close": 512,
        "cpp_allocations_in_observed_raw_operations": 0,
        "observation_failures_rejected_with_original_return_codes": 7,
        "sqlite_heap_probe": {"before_bytes": 10, "allocated_bytes": 4106, "after_free_bytes": 10, "allocation_size_bytes": 4096}}
    verify_vfs_self_check([observer_check])
    observer_mutations = [
        ("summed per-file maxima", lambda v: v.update(simultaneous_peak_bytes=800)),
        ("unreached observation faults", lambda v: v.update(observation_failures_rejected_with_original_return_codes=0)),
        ("missing extent hint", lambda v: v.update(size_hint_extent_bytes=0)),
        ("missing chunk rounding", lambda v: v.update(chunk_rounded_extent_bytes=17)),
        ("missing closed SQL journal", lambda v: v.update(sql_persist_journal_bytes_after_close=0)),
        ("observer C++ allocation", lambda v: v.update(cpp_allocations_in_observed_raw_operations=1)),
        ("inactive SQLite heap probe", lambda v: v["sqlite_heap_probe"].update(allocated_bytes=10)),
        ("unreleased SQLite allocation", lambda v: v["sqlite_heap_probe"].update(after_free_bytes=4106)),
    ]
    for label, mutate in observer_mutations:
        value = copy.deepcopy(observer_check)
        mutate(value)
        try:
            verify_vfs_self_check([value])
        except InvalidEvidence:
            continue
        raise InvalidEvidence(f"self-test accepted {label}")
    try:
        verify_case(*original, require_observed=True)
    except InvalidEvidence:
        pass
    else:
        raise InvalidEvidence("self-test accepted removal of all required observer evidence")
    try:
        parse_json('{"a":1,"a":2}', "self-test")
    except InvalidEvidence:
        pass
    else:
        raise InvalidEvidence("self-test accepted a duplicate JSON key")
    print(f"Self-test passed: valid legacy/enhanced synthetic evidence and {len(mutations) + len(vfs_mutations) + len(observer_mutations) + 2} rejected negative controls.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", nargs="?", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--cases", nargs="+", type=int, default=[256, 1024])
    parser.add_argument("--source-root", action="append", default=[], metavar="MANIFEST=ROOT")
    parser.add_argument("--binary-root", action="append", default=[], metavar="MANIFEST=ROOT")
    parser.add_argument("--check-dependencies", action="store_true", help="Hash explicitly recorded dependency paths")
    parser.add_argument("--require-observed-metrics", action="store_true",
                        help="Require complete VFS and SQLite status measurements in every replay")
    parser.add_argument("--allow-incomplete-manifests", action="store_true",
                        help="Permit early local evidence without SHA256SUMS or fixture-manifest.json")
    parser.add_argument("--self-test", action="store_true", help="Run synthetic negative controls instead of reading the archive")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    archive = args.archive.resolve()
    require(archive.is_dir() and len(set(args.cases)) == len(args.cases) and
            all(2 <= case <= MAX_BLOCKS for case in args.cases), "invalid archive or case list")
    if not args.allow_incomplete_manifests:
        require((archive / "SHA256SUMS").is_file() and (archive / "fixture-manifest.json").is_file(),
                "final archive requires SHA256SUMS and fixture-manifest.json")
    summaries = manifests(archive, args.source_root, args.binary_root, args.check_dependencies)
    observer_check = archive / "runs" / "vfs-self-check.jsonl"
    if args.require_observed_metrics or observer_check.exists():
        process_status(archive, "vfs-self-check")
        verify_vfs_self_check(rows(observer_check))
        print("VFS self-check: completed overlap, extent, allocation and reached-failure controls.")
    sources = {}
    for case in args.cases:
        path = archive / "fixtures" / f"{case}.bin.gz"
        if not path.exists():
            path = path.with_suffix("")
        require(path.is_file(), f"missing signed fixture for {case}")
        payload = read_payload(path)
        uncompressed = archive / "fixtures" / f"{case}.bin"
        if path.suffix == ".gz" and uncompressed.exists():
            require(payload == read_payload(uncompressed), f"{case}: compressed and raw fixtures differ")
        runs = {}
        for variant in ("record", "off", "collect"):
            process_status(archive, f"{case}-{variant}")
            runs[variant] = rows(archive / "runs" / f"{case}-{variant}.jsonl")
        source, shared = verify_case(payload, runs["record"], runs["off"], runs["collect"], args.require_observed_metrics)
        require(source["blocks"] == case, f"{case}: fixture block count differs from its filename")
        sources[case] = source
        print(f"{case} blocks: identical signed input; {shared} shared checkpoint identities; exact collection accounting; verified reopen.")
    fixture_manifest(archive, sources)
    for summary in summaries:
        print(summary)
    if not summaries:
        print("No SHA-256 file manifests supplied; fixture bytes were checked against all completed runs.")
    if args.allow_incomplete_manifests:
        print("Incomplete-manifest mode was explicitly enabled; this is not final archive qualification.")
    print("Archive verification passed. This checks retained evidence, not consensus or signature validity independently.")


if __name__ == "__main__":
    try:
        main()
    except (InvalidEvidence, OSError, KeyError, TypeError, struct.error) as error:
        print(f"Archive verification failed: {error}", file=sys.stderr)
        sys.exit(1)
