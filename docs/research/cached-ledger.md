# Checking the cached ledger during startup

Earlier releases decoded all selected SQLite rows into a map of unspent outputs and a set of historical transaction identifiers. Core then built the same two containers independently from the selected branch's undo records. A successful comparison discarded one complete copy. The block bodies themselves were already streamed one record at a time.

Core now builds the resident ledger from checked changes on the active branch. A second pass reads the selected tables in primary-key order. Each UTXO row must have the correct checksum, outpoint and coin value. Each historical identifier must match the next identifier derived from the branch. The scan and its corresponding C++ iterator must reach the end together. An extra, missing or substituted row fails the comparison even when both tables have the expected number of rows.

The outpoint key contains a 48-byte transaction identifier followed by a four-byte little-endian output index. SQLite compares BLOBs byte by byte. With 128 outputs at most, the valid indexes are 0 through 127. For these values, the encoded order matches numeric order. A compile-time assertion identifies the storage assumption if a future protocol admits indexes above 255. Hashes alone already have the same order as the historical-ID set. [SQLite comparison and sorting rules](https://www.sqlite.org/datatype3.html#sort_order).

Normal version 2 startup reads the bodies, deltas, coins, history and owner-index integrity results in one WAL snapshot. A second connection can commit between scans without changing what the reader sees. The version 1 upgrade checks the cache and builds its index in the same write transaction. The caller receives the rebuilt chain after the storage checks and transaction cleanup succeed. Reindex still revalidates the canonical blocks. [SQLite isolation](https://www.sqlite.org/isolation.html).

## Reproduction and limits

The comparison used the same Release benchmark object, compiler and pinned dependency archives. One executable linked the old core at `d9e9cac`, the other the core at `6bc0bbf`. With benchmarks enabled, build `block_body_bench` and `block_body_alloc_bench` at both revisions. Prepare the fixture once in a fresh directory and point both allocation executables at it. Run each open command in three fresh processes.

```sh
./after/block_body_bench --mode prepare --directory "$fixture" --blocks 512 --spends 2
./before/block_body_alloc_bench --mode open --directory "$fixture"
./after/block_body_alloc_bench --mode open --directory "$fixture"
```

The 512 regular blocks followed two funding blocks. Each open verified the expected selected state and replayed zero blocks. The fixture retained one unspent output and 1,538 historical identifiers. All three runs per binary produced the following all-size C++ allocation counts during the cached constructor. [Fixture commitment and samples](../benchmarks/cached-ledger-2026-12-02.json).

| Measurement | Earlier core | Streaming comparison |
| --- | ---: | ---: |
| Peak live requested bytes | 884,899 | 762,029 |
| Live requested bytes on return | 761,170 | 761,170 |
| Allocation calls during construction | 127,040 | 125,519 |

This workload measures the history-heavy case. The 122,870-byte peak reduction includes outstanding C++ allocations elsewhere in the constructor. The observer excludes allocator overhead and direct C allocations, including those in SQLite and OpenSSL. A separate correctness fixture exercises every valid output index, and the migration suite checks a populated store with 4,097 outputs. Neither supplies a peak-memory measurement for a large UTXO set. Ordinary startup still traverses all stored blocks and retains the selected ledger, branch metadata and reversible changes.
