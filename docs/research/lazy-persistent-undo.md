# Lazy persistent undo

The normal node no longer retains a decoded ledger delta for every accepted
block. It retains each header, work, body checksum, undo checksum and the
number of items in its checked undo record. The selected ledger, transaction-ID
history, arrival order and active-chain index remain resident.

The change uses the existing `blocks.undo` and `blocks.state_hash` columns.
There is no new table, schema version, archive authority or consensus rule.
The canonical block bodies and undo bytes remain in SQLite, including those
for inactive branches.

## Read and publication boundaries

`Chain::delta(id)` returns an immutable owning handle. A standalone chain used
for consensus validation returns its resident delta. A persistent chain reads
one canonical record using the existing connection and checks its work,
stored state hash and recomputed state hash against the retained index
commitment. The decoder retains the existing byte and structural bounds.
The result must also match the retained item count. No decoded history cache
is kept by the provider. A caller can keep an acquired handle after closing
the store, but a copied persistent chain cannot obtain another handle after
the original store closes.

During normal cached startup, the first ordered scan verifies every body,
header, work and canonical undo, including inactive branches. The scan
retains the checked commitment and item count rather than the decoded maps.
The reference format reconstructs the selected ledger with a second pass over
selected undo records within the same pinned read transaction (or owned
schema-upgrade write transaction). Activated version-3 stores now
[walk the freshly verified selected root](selected-root-restart.md) for resident
restoration. Both paths compare complete coin and historical-ID sets with
the independent selected tables. This follow-up does not alter the historical
measurements below or the startup storage report's meaning: it counts the
ordered scan's logical payload, excluding any anchored prefix.

Ordinary block acceptance and staged sync prepare the new entry and its
commitment before commit. Existing historical deltas are acquired within the
same owned write transaction used by the coin view. A winning reorganization
reads the disconnected and connected records again when applying the SQL
changes. Successful acknowledgement publishes the prepared metadata and
releases the decoded deltas without another SQL operation or allocation.
The existing staged budget is checked using previously validated item
counts before materializing the branch overlay. An ineligible batch still
falls back to ordinary acceptance; no fork-depth limit is introduced.

Missing, malformed or changed undo records fail with a storage error.
Recomputing the checksum of a modified row cannot make it agree with the
already loaded commitment. Ownership failures make the store unavailable
until reopened; clean precommit failures retain the existing rollback and
retry behavior. These checks are local integrity checks, not authentication
of a database controlled by an attacker before startup.

Full verification still independently validates every historical block and
compares each resulting delta with its checked persistent record. Reindex
still replays the bodies independently and rewrites derived state atomically.
The replay's standalone chain temporarily retains decoded deltas, then
releases them when adopted by the persistent index. Legacy journal import
also publishes only the completed persistent chain. The verified history
archive continues to use independent validation and exact derived-state
comparison. Wallet history, archive digest construction and fee estimation
acquire owning handles as needed; confirmation-fee recovery groups lookups
by block height rather than repeatedly reading the same block for each
transaction.

## Fault coverage

The lazy-undo regression covers signed competing branches, staged acceptance,
restart, a winning fork and reverse reorganization, and reindex. It verifies
that persistent entries lack resident decoded maps, separate reads return
separate handles, and retained handles survive store closure. It exercises
live SQL corruption with recomputed checksums, changed work, missing records
and authorizer-denied reads. Rejected reorganization leaves no durable block
prefix; exact repair permits retry. A WAL writer changes an undo row between
startup's two passes to demonstrate the original snapshot stays pinned and
subsequent reads reject the changed row. A child process exits at the
committed WAL boundary before live publication; restart recovers the entire
committed selection and checked cold index.

The code revision `439749716d58ff54c3aeb332fe379635603d9dd1` was built
with GCC 13.3.0 and Clang 18.1.3, address and undefined-behavior sanitizers
enabled, OpenSSL 3.5.10 and SQLite 3.54.1, on x86-64 WSL2. The 16 targeted
suites cover consensus, node, network, storage, history archive, lazy undo,
network runtime/download, persistent tip, wallet history/index, both fee
estimators, branch, staged fork and staged sync. Clang passed all 16. GCC
passed 15 within CTest; the branch suite exceeded the configured 120-second
timeout during concurrent workloads. Running the same GCC branch executable
directly subsequently completed with 79,740 checks passed.

## Measured residency and read cost

The [raw measurements](../benchmarks/lazy-undo-2026-12-03.json) compare the
code revision above against the exact integrated baseline
`91b10a0bb5325a762e28bcd517f730eb7deb9e49`. Both are GCC 13.3.0 Release
builds with the same pinned dependencies on WSL2. The existing
block-body benchmark generates a signed regtest fixture with one live UTXO
and eight chained payments per regular block, plus two initial blocks.
Each invocation uses a fresh process and a separate copy of the same closed
fixture. All runs check fixture identity, tip, work, body commitments,
historical IDs and the selected UTXO. The candidate also checks that
every persistent entry is cold after normal open and reindex.

| Regular blocks | Retained C++ bytes, baseline | Candidate | Reduction | Closed fixture bytes (both) |
| ---: | ---: | ---: | ---: | ---: |
| 256 | 629,040 | 342,042 | 45.6% | 11,715,508 |
| 1,024 | 2,502,970 | 1,355,812 | 45.8% | 46,777,269 |
| 2,048 | 5,001,530 | 2,707,492 | 45.9% | 93,549,494 |

These are live C++ requested-byte counts after the instrumented cached
constructor, not total process memory or allocator reservations. The
ordinary, uninstrumented constructor's RSS after opening the 2,048-block
fixture was 23,728,128 bytes before the change and 20,905,984 bytes after it.
The larger fixture's instrumented full-verify peak C++ allocation fell from
10,187,160 to 8,089,922 bytes. Reindex peak increased from 5,232,104 to
5,429,082 bytes: the temporary standalone replay uses owning delta handles,
before conversion to the cold index.

| Regular blocks | Cached open baseline / candidate (ms) | Full verify baseline / candidate (ms) | Reindex baseline / candidate (ms) |
| ---: | ---: | ---: | ---: |
| 256 | 133 / 151 | 720 / 737 | 759 / 936 |
| 1,024 | 1,078 / 1,055 | 4,594 / 4,039 | 4,881 / 4,281 |
| 2,048 | 1,910 / 1,534 | 6,250 / 9,270 | 6,541 / 8,545 |

Timing is a single instrumented sample per phase, with uncontrolled OS
caches and concurrent workloads. The additional queries and decode work
are real; these noisy timings do not establish a speedup or capacity
guarantee. SQLite allocator occupancy after cached open was approximately
8.75 MB for both variants. Physical disk I/O was not measured.

The existing staged-fork benchmark additionally exercises live competing
imports with wide coinbase deltas. Its timer covers tied or losing imports;
the subsequent winning block is validated outside that timer. The baseline
had no historical undo point queries because its deltas were resident.
The candidate's trace counts executions of its indexed undo query:

| Workload | Mode | Additional undo reads | Retained C++ bytes baseline / candidate | Elapsed ms baseline / candidate |
| --- | --- | ---: | ---: | ---: |
| Adjacent, 32 blocks | Single | 1,520 | 707,328 / 14,592 | 1,353 / 1,677 |
| Adjacent, 32 blocks | Staged | 80 | 707,328 / 14,592 | 186 / 209 |
| Burst churn, 64 blocks | Single | 3,040 | 1,416,192 / 30,720 | 2,577 / 3,108 |
| Burst churn, 64 blocks | Staged | 352 | 1,416,192 / 30,720 | 566 / 566 |
| Alternating, 64 blocks | Staged | 3,040 | 1,416,192 / 30,720 | 2,682 / 3,142 |

Retained bytes here mean the change in live C++ requested bytes across
the import workload, not total chain memory. The raw data also includes
single alternating imports and the staged-budget fallback. The fallback
still accepts valid candidates, and every case checks selected state and
historical deltas against independent standalone acceptance. These
measurements show the memory/read tradeoff, including why avoiding repeated
parent reconstruction remains useful.

Reproduce by building `block_body_bench`, `block_body_alloc_bench` and
`staged_fork_bench` in Release on both revisions with
`-DCUPID_BENCHMARKS=ON`, then running:

```sh
python3 contrib/measure-lazy-undo.py \
    --baseline-source /path/to/baseline --baseline-build /path/to/baseline-build \
    --candidate-source /path/to/candidate --candidate-build /path/to/candidate-build \
    --blocks 256 1024 2048 --output /tmp/lazy-undo-comparison.json
```

The collector generates and deletes only its own temporary fixtures and
requires a new output filename. Explicit revision labels are available for
externally managed worktrees; the report records source and executable
SHA-256 hashes as well.

## Remaining limits

Cached startup still scans all bodies and undo records and now rereads the
selected records by ID. There is no constant-memory claim: headers, digests,
selected UTXOs, transaction IDs and chain paths still grow. Fork overlays
retain touched keys and repeated reconstruction can be quadratic across
competing imports. Full verification, reindex and legacy import still
construct standalone validation state with decoded deltas temporarily.
The change does not prune history, introduce a trusted checkpoint, or
establish physical power-loss durability or production-scale throughput.
Persistent per-parent state is separate work; its integration must preserve
the checked undo and atomic publication contracts above.
