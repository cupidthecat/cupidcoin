# Cached startup storage accounting

This record describes the December 3 baseline measured below. Later optional
representations and their startup costs are documented in the
[indexed storage qualification](indexed-storage-qualification.md).

Normal cached startup reads every retained block body and undo record, including
inactive branches. It checks the SQLite database and owner index, reconstructs
the selected ledger, then compares its coins and transaction IDs with the
independently stored rows. Historical signatures are checked separately by
`verify` and `reindex`. See [issue #3](https://github.com/cupidthecat/cupidcoin/issues/3)
for the outstanding storage requirements.

`Node::startup_storage_report()` records the selected tip at startup, the
number of scanned non-genesis block records, the sums of canonical body and undo
BLOB lengths, the largest combined body/undo payload in one row, and the
verified selected coin and transaction ID counts. This report is available only
after successful cached restoration, including a successful schema upgrade.
An empty restored chain has zero counts; an initial legacy import or explicit
reindex has no report. A later block or reorganization does not change it.
The counters use constant additional storage and the existing restoration scan,
without another database traversal, schema change or verification shortcut.

The `chainstate_bench` JSON output includes these counters under
`cached_scan`. It verifies the body byte count against the generated canonical
blocks and compares the report across three independent opens of its
disposable regtest fixture. The storage regression compares the byte and row
counts with independent SQL queries over a fixture that includes a signed
payment and an inactive branch.

For example, after building the pinned dependencies, configure with
`-DCUPID_BENCHMARKS=ON`, build `chainstate_bench`, and run:

```sh
./build-gcc/chainstate_bench 100
./build-gcc/chainstate_bench 1000
```

Both invocations create their own temporary directories. The measurements are
logical payload sizes, not bytes read from disk, total database size, SQLite
cache occupancy, or application allocation peaks. The maximum combined
payload is limited by the existing 4 MiB body and 16 MiB undo decoding limits.
Additional memory is used for decoded records, checksums, SQLite pages and
resident chain state. The earlier
[block-body allocation measurements](../benchmarks/block-bodies-2026-12-02.md)
describe their separate instrumented workload.

Validation against the December 3, 2026 base (`4f47b7a`) used GCC 13.3.0
and Clang 18.1.3 Debug builds with address and undefined-behavior sanitizers,
OpenSSL 3.5.10 and SQLite 3.54.1 on WSL2. Both storage suites passed 394
checks, and both benchmark builds completed the 100- and 1,000-block
workloads, including full verification and reindex. The 1,000-block runs
each confirmed 225 signed payments and reported the following identical
logical scan quantities:

| Quantity | 100 blocks | 1,000 blocks |
| --- | ---: | ---: |
| Stored block records | 100 | 1,000 |
| Body payload bytes | 23,900 | 1,473,350 |
| Undo payload bytes | 18,300 | 274,125 |
| Largest combined payload, bytes | 422 | 6,313 |
| Selected coins | 100 | 1,225 |
| Selected transaction IDs | 100 | 1,225 |

The synthetic workloads and sanitizer builds are diagnostic checks; their
elapsed times do not establish production capacity or comparative database
performance. Randomized payment selection can change input counts and byte
totals in later runs.

The 8 MiB SQLite page-cache target does not bound the application's resident
index and ledger. The current startup also uses SQLite integrity checks and
permits temporary structures in memory. WAL checkpointing, index construction,
deep forks, accumulated UTXOs, historical transaction IDs and undo data still
need independent resource bounds and larger-scale measurements.

The startup report is not a pruning decision. Inactive branches may become
selected, and even older selected bodies remain necessary for complete
verification, reindex, serving history and wallet recovery. Removing any of
those records would require an explicit recovery and integrity design.
