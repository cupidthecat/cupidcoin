#!/usr/bin/env python3
"""Compare wallet range queries on identical disposable chainstate coin tables."""

import argparse
import hashlib
import heapq
import json
import platform
import shutil
import sqlite3
import statistics
import struct
import tempfile
import time
import tracemalloc
from pathlib import Path


OWNER = bytes.fromhex("47" * 48)
OTHER = bytes.fromhex("a8" * 48)
OWNER_EXPR = "substr(value,11,48)"
# Hex each byte before concatenation so the expression never treats binary
# amounts as text. The result is an eight-byte, lexicographically ordered key.
AMOUNT_EXPR = "unhex(" + "||".join(f"hex(substr(value,{i},1))" for i in range(8, 0, -1)) + ")"
INDEX = "coins_by_owner"
SOURCE = f" FROM coins INDEXED BY {INDEX} WHERE {OWNER_EXPR}=?"
ROWS = "SELECT outpoint,value,checksum" + SOURCE
SUFFICIENT = f"{ROWS} AND {AMOUNT_EXPR}>=? ORDER BY {AMOUNT_EXPR} ASC,outpoint DESC"
TIE = f"{ROWS} AND {AMOUNT_EXPR}=? AND outpoint<? ORDER BY outpoint ASC"
SMALLER = f"{ROWS} AND {AMOUNT_EXPR}<? ORDER BY {AMOUNT_EXPR} DESC,outpoint ASC"
VALUE = struct.Struct("<QH48sQB")
TAG = b"CupidCoin/chainstate-coin/v1"
PREFIX = struct.pack("<I", len(TAG)) + TAG
LIMIT = 128
VALUES = (1, 2, 3, 17, 127, 128, 254, 255, 256, 511, 512, 4095, 65535, 65536)


def checksum(point, value):
    return hashlib.sha3_384(PREFIX + point + value).digest()


def open_database(path):
    db = sqlite3.connect(path, isolation_level=None)
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("PRAGMA synchronous=FULL")
    db.execute("PRAGMA wal_autocheckpoint=0")
    db.execute("PRAGMA cache_size=-8192")
    return db


def commit_rows(db, rows):
    db.execute("BEGIN IMMEDIATE")
    try:
        db.executemany("INSERT INTO coins VALUES(?,?,?)", rows)
        db.execute("COMMIT")
    except BaseException:
        db.execute("ROLLBACK")
        raise


def fixture(db, count):
    db.execute("CREATE TABLE coins(outpoint BLOB PRIMARY KEY NOT NULL CHECK(length(outpoint)=52),"
               "value BLOB NOT NULL CHECK(length(value)=67),"
               "checksum BLOB NOT NULL CHECK(length(checksum)=48)) WITHOUT ROWID")
    db.execute(f"CREATE INDEX {INDEX} ON coins({OWNER_EXPR})")
    ledger = {}
    rows = []
    for i in range(count * 2):
        point = hashlib.sha3_384(i.to_bytes(8, "little")).digest() + bytes(4)
        index = i // 2
        amount = 100000 + index if index % 4 == 3 else VALUES[index % len(VALUES)]
        owner = OTHER if i % 2 else OWNER
        # Height 201 is the next validation height. Some coinbases are just
        # short of a 100-block maturity interval.
        value = VALUE.pack(amount, 1, owner, 102 if i % 6 == 0 else 1, int(i % 4 == 0))
        ledger[point] = value
        rows.append((point, value, checksum(point, value)))
    commit_rows(db, rows)
    return ledger, rows


def select(db, ledger, reserved, target, ranked):
    visits = 0
    accepted = []
    total = 0

    def eligible(row):
        nonlocal visits
        point, raw, stored_checksum = row
        visits += 1
        amount, scheme, owner, height, coinbase = VALUE.unpack(raw)
        if checksum(point, raw) != stored_checksum or raw != ledger[point] or owner != OWNER or scheme != 1:
            raise ValueError("inconsistent coin")
        return point not in reserved and (not coinbase or 201 - height >= 100), amount, point

    if not ranked:
        def candidates():
            for row in db.execute(ROWS, (OWNER,)):
                ok, amount, point = eligible(row)
                if ok:
                    yield (amount, point)

        def rank(item):
            amount, point = item
            return (0, amount, point) if amount >= target else (1, -amount, point)

        best = heapq.nsmallest(LIMIT, candidates(), key=rank)
        for amount, point in best:
            accepted.append(point)
            total += amount
            if total >= target:
                break
        peak_candidates = len(best)
    else:
        for row in db.execute(SUFFICIENT, (OWNER, target.to_bytes(8, "big"))):
            ok, amount, point = eligible(row)
            if not ok:
                continue
            for prior in db.execute(TIE, (OWNER, amount.to_bytes(8, "big"), point)):
                earlier_ok, earlier_amount, earlier_point = eligible(prior)
                if earlier_amount != amount or earlier_point >= point:
                    raise ValueError("invalid tie range")
                if earlier_ok:
                    return [earlier_point], visits, 1
            return [point], visits, 1
        for row in db.execute(SMALLER, (OWNER, target.to_bytes(8, "big"))):
            ok, amount, point = eligible(row)
            if ok:
                accepted.append(point)
                total += amount
                if total >= target or len(accepted) == LIMIT:
                    break
        peak_candidates = len(accepted)
    return (accepted if total >= target else []), visits, peak_candidates


def selection_sample(db, ledger, reserved, target, ranked, repeats, expected):
    def run():
        db.execute("BEGIN")
        try:
            result = select(db, ledger, reserved, target, ranked)
        finally:
            db.execute("ROLLBACK")
        if result[0] != expected:
            raise ValueError("selected inputs differ from the reference")
        return result

    _, visits, candidates = run()
    times = []
    for _ in range(repeats):
        start = time.perf_counter_ns()
        run()
        times.append((time.perf_counter_ns() - start) / 1000)
    instructions = 0

    def progress():
        nonlocal instructions
        instructions += 1
        return 0

    db.set_progress_handler(progress, 1)
    try:
        run()
    finally:
        db.set_progress_handler(None, 0)
    tracemalloc.start()
    try:
        run()
        _, peak = tracemalloc.get_traced_memory()
    finally:
        tracemalloc.stop()
    return dict(decoded_rows=visits, vm_steps=instructions, peak_candidates=candidates,
                inputs=len(expected), python_peak_bytes=peak, median_us=statistics.median(times),
                samples_us=times)


def used_pages(db):
    return db.execute("PRAGMA page_count").fetchone()[0] - db.execute("PRAGMA freelist_count").fetchone()[0]


def rebuild(db, ranked):
    key = f"{OWNER_EXPR},{AMOUNT_EXPR} DESC,outpoint" if ranked else OWNER_EXPR
    ddl = f"CREATE INDEX {INDEX} ON coins({key})"

    def definition():
        return db.execute("SELECT sql FROM sqlite_schema WHERE type='index' AND name=?", (INDEX,)).fetchone()[0]

    old = definition()
    for commit in (False, True):
        db.execute("BEGIN IMMEDIATE")
        db.execute(f"DROP INDEX {INDEX}")
        db.execute(ddl)
        if db.execute("PRAGMA integrity_check(coins)").fetchall() != [("ok",)]:
            raise ValueError("new index failed integrity check")
        db.execute("COMMIT" if commit else "ROLLBACK")
        if definition() != (ddl if commit else old):
            raise ValueError("unexpected index after schema transaction")
    db.execute(f"REINDEX main.{INDEX}")
    if db.execute("PRAGMA integrity_check(coins)").fetchall() != [("ok",)]:
        raise ValueError("rebuilt index failed integrity check")


def query_plans(db, ranked):
    queries = (SUFFICIENT, TIE, SMALLER) if ranked else (ROWS,)
    parameters = (OWNER, bytes(8), bytes(52))
    plans = []
    for query in queries:
        rows = db.execute("EXPLAIN QUERY PLAN " + query, parameters[:query.count("?")])
        details = [row[3] for row in rows]
        if not any("SEARCH" in detail and INDEX in detail for detail in details):
            raise ValueError(f"missing indexed search: {details}")
        if any("TEMP B-TREE" in detail for detail in details):
            raise ValueError(f"unexpected sort: {details}")
        plans.append(details)
    return plans


def write_sample(db, path, rows):
    if db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone()[0] != 0:
        raise ValueError("could not reset measurement WAL")
    start = time.perf_counter_ns()
    db.execute("BEGIN IMMEDIATE")
    for point, raw, _ in rows[:256]:
        amount, scheme, owner, height, cb = VALUE.unpack(raw)
        updated = VALUE.pack(amount + 1, scheme, owner, height, cb)
        db.execute("DELETE FROM coins WHERE outpoint=?", (point,))
        db.execute("INSERT INTO coins VALUES(?,?,?)", (point, updated, checksum(point, updated)))
    db.execute("COMMIT")
    return dict(replaced=min(len(rows), 256), elapsed_us=(time.perf_counter_ns()-start)/1000,
                wal_bytes=Path(str(path) + "-wal").stat().st_size)


def study(directory, count, repeats):
    path = directory / f"fixture-{count}.sqlite"
    db = open_database(path)
    try:
        ledger, rows = fixture(db, count)
    finally:
        db.close()
    owned = [(point, VALUE.unpack(value)) for point, value in ledger.items() if VALUE.unpack(value)[2] == OWNER]
    eligible = [(point, fields[0]) for point, fields in owned if not fields[4] or 201 - fields[3] >= 100]
    reserved = {point for point, amount in eligible if amount >= 255}
    scenarios = [("exact", 256, set()), ("change", 257, set()), ("multi", 160000, set()),
                 ("fragmented", sum(sorted((a for _, a in eligible), reverse=True)[:32]), set()),
                 ("insufficient", (100000 + count) * LIMIT + 1, set()), ("reserved", 511, reserved)]
    case = dict(owner_coins=count, unrelated_coins=count, cases={})
    for label in ("owner", "amount"):
        copy = directory / f"{label}-{count}.sqlite"
        shutil.copyfile(path, copy)
        db = open_database(copy)
        try:
            original = used_pages(db)
            # Bulk-build both indexes. Comparing an incrementally populated
            # old tree with a newly packed one confounds the space figures.
            rebuild(db, label == "amount")
            db.close()
            db = open_database(copy)
            plans = query_plans(db, label == "amount")
            measurements = {}
            for name, target, unavailable in scenarios:
                pool = [(p, a) for p, a in eligible if p not in unavailable]
                # Independent full-sort reference for exact outpoint order.
                pool.sort(key=lambda x: (x[1] < target, x[1] if x[1] >= target else -x[1], x[0]))
                expected, total = [], 0
                for point, value in pool[:LIMIT]:
                    expected.append(point)
                    total += value
                    if total >= target:
                        break
                measurements[name] = selection_sample(db, ledger, unavailable, target, label == "amount",
                                                       repeats, expected if total >= target else [])
            case["cases"][label] = dict(original_pages=original, used_pages=used_pages(db),
                                        page_bytes=db.execute("PRAGMA page_size").fetchone()[0],
                                        plans=plans, selection=measurements, write=write_sample(db, copy, rows))
        finally:
            db.close()
    return case


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--counts", nargs="+", type=int, default=[128, 1024, 8192])
    parser.add_argument("--repeats", type=int, default=7)
    args = parser.parse_args()
    if min(args.counts) < 16 or max(args.counts) > 65536 or not 1 <= args.repeats <= 100:
        parser.error("use 16..65536 owned coins and 1..100 repeats")
    if len(set(args.counts)) != len(args.counts):
        parser.error("each wallet size must occur once")
    with tempfile.TemporaryDirectory() as scratch:
        results = [study(Path(scratch), count, args.repeats) for count in args.counts]
    print(json.dumps(dict(sqlite=sqlite3.sqlite_version, python=platform.python_version(),
                          system=platform.platform(), results=results), indent=2))


if __name__ == "__main__":
    main()
