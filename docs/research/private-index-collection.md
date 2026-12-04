# Private index collection

This change addresses [issue #151](https://github.com/cupidthecat/cupidcoin/issues/151)
under the [storage milestone](https://github.com/cupidthecat/cupidcoin/issues/3).
It adds explicit collection to the experimental owner and chain metadata indexes.
Implementation `1faee1546e511a0e518fd0f0726521a15dfeac64` passed the selected
GCC and Clang sanitizer gates below. Benchmark revision
`40916c19b984c8654da11f1278bba14a51fc35f1` supplies the retained signed-input
measurements and separately qualified file and allocation observations.

The [phase-timing follow-up](private-index-phases.md) reuses these exact signed
inputs to separate setup, marking, sweeping, independent rechecking and
finalization. Its control and profiling observations have their own
[evidence archive](data/private-index-phases-2026-12-03/README.md); the measurements
below remain those of the original collection study.

## Scope and authority

Live updates create immutable paths in two private SQLite workspaces. Before this
change, superseded paths remained until the process closed those workspaces.
Reopening rebuilt the indexes, but restarting solely to reclaim their obsolete
nodes interrupted operation and repeated startup work.

`Chainstate::collect_private_indexes` collects the enabled indexes on their
serialized owner. `Node` exposes the same operation. Owner-only, metadata-only
and combined opens are supported. An open with neither private index rejects
the request before SQL. This operation does not remove accepted blocks, undo,
transaction history or persistent branch roots. Durable branch collection
remains a separate administrative operation.

The trusted roots remain in process memory. A mutable database row does not
choose which state survives collection. The owner descriptor binds its root to
the selected tip, authenticated primary root and selected coin count. Metadata
descriptors belong to the published version and every live version lease.
Each descriptor identifies the entry, arrival or active-height domain and its
cardinality; active-height descriptors also bind height zero to the expected
genesis identity.

The store checks both indexes for active work before collecting either one. It
then checks owning-store identity, representation, consensus parameters and the
current metadata generation. A primary read transaction pins the selected tip
through collection, and its mutation counter must remain unchanged. The private
files commit separately. Owner collection can finish before metadata collection
fails; the API does not promise a transaction across the two private files.

## Metadata ownership

An immutable `MetadataLease` contains one complete snapshot descriptor, its
expected genesis and an index-instance identity token. A `Chain` owns its index
and one shared lease. Copy construction and assignment share that lease; moves
transfer ownership. A copied version remains readable after a later block or
reorganization publishes a new version. Its metadata can also outlive the
original `Node`. Acquiring a new historical undo handle still requires the
original persistent store, as before.

The index keeps weak registrations. Copies of a version do not create another
registration. Expired registrations are removed at the next preparation or
collection boundary. The vector's capacity retains its previous high-water
mark; releasing many externally held versions therefore does not promise an
immediate reduction of all registry memory. Ordinary appends and abandoned
attempts must not accumulate expired entries with accepted history.

An exclusive `Preparation` guard spans raw intermediate roots, private startup,
speculative parent-path construction and the persistence callback. Temporary
parent-active roots and prepared final snapshots receive leases before they can
outlive that guard. Raw reads are confined to the private startup builder.
Borrowed metadata paths hold their lease and a path guard. Reader guards cover
the whole visitor call, including empty ranges and visitors on older copies.

Collection refuses active builders, preparations, borrowed reads and paths.
Those refusals occur before SQL and preserve a healthy outer operation. A copied
snapshot remains unable to publish after a newer metadata generation exists,
even if the selected tip has not changed because the new block lost chain
selection. Leases preserve lifetime; they do not make concurrent index access
thread-safe.

Lease allocation and registration happen before the durable callback.
Publication moves prepared shared ownership and assigns fixed-size descriptors.
Lease and guard destruction perform no SQL, tree walk, workspace close or new
allocation. These constraints apply when publication releases the last owning
reference to an old version.

## Complete marking and independent verification

Let `D` be the trusted live descriptor set, and let `Reach(d)` be the node hashes
reachable from descriptor `d` after validating its domain, bounds and node
encodings. The retained set is

\[
M = \bigcup_{d \in D} \operatorname{Reach}(d).
\]

Collection removes only stored nodes outside `M`. A shared hash avoids duplicate
mark rows, but it does not skip validation under another descriptor. Each root
is traversed completely in both passes so a shared subtree must satisfy every
context in which it is used.

For the owner index, there is one published descriptor. A fixed 801-frame stack
is sufficient for its 800-bit key space: each child adds a prefix constraint.
Every node's content hash and canonical encoding are checked, as are owner and
outpoint bindings. Leaf count must match the independently published selected
coin count. A complete binary tree with `n` leaves has `2*n-1` nodes when `n` is
nonzero; an empty tree has no nodes. This follows by induction because every
internal node has exactly two nonempty children.

Owner marks use a file-backed TEMP table with a separate 1 MiB cache request.
Each insertion and the sweep have exact affected-row and total-change checks.
After deletion, a second complete walk reconstructs node and coin counts from
the published root without consulting marks to skip any path. The mark table is
dropped before the private commit.

Metadata collection first allocates one fixed traversal workspace, containing
385 frames and a maximum-size node buffer. Its root and mark tables share the
metadata workspace's existing 1 MiB cache request. Capturing the distinct root
descriptors also builds a fixed-size SHA3-384 transcript commitment in memory.
The database root table must reproduce its exact ordinal sequence, descriptor
count and commitment during both traversals. This uses the existing tagged-hash
construction for local scratch integrity; it is not a new consensus commitment.

Each metadata walk validates node hashes, canonical prefixes, leaf domains and
exact cardinality. Ordered leaves must enumerate every ordinal from zero through
the declared boundary, and active height zero must equal the expected genesis.
After the sweep, the second walk marks each independently reached hash as
verified. Missing marks, unverified extra marks, unreachable retained rows and
unexpected mutations fail before commit. The root and mark tables are cleared
with checked row counts before publication of the report.

Under the existing hash assumption and complete trusted root capture, deleting
nodes outside `M` leaves every live query path intact. This is a preservation
argument for already validated private state. It is not an independent proof of
consensus correctness or a replacement for validating newly accepted blocks.

## Failure boundaries

Caller refusals such as busy state, a foreign index or a superseded metadata
version leave the current operation usable. Ordinary visitor exceptions and
early termination keep their existing behavior.

Owner collection distinguishes a C++ allocation failure at the node-byte copy
from an allocation failure while reporting a storage error. A node-buffer
failure during marking may retry only after statement reset, binding cleanup,
successful rollback, idle main and TEMP transaction state, and an unchanged
published descriptor. The code never clears an existing failure latch. Once the
sweep begins, allocation failures require reopening.

Metadata collection's ordinary C++ workspace allocation precedes collection
SQL. Failure at that point leaves roots and rows intact. Normal traversal uses
fixed-size buffers; OpenSSL and SQLite C allocations are outside that C++
allocation statement. SQL errors, authentication failures, unexpected changes,
commit failures and failed cleanup retain the existing reopen policy. Failure
while reading a post-commit report also requires reopening rather than guessing
that the private file is usable.

Successful private collection does not resolve a later ambiguous primary
commit. A primary veto or lost acknowledgment still follows the owning store's
existing recovery rules. Reopening rebuilds private authority from the durable
history through the normal validation path.

## Operating the live node

Start an already activated schema-v3 directory with the required storage
options and local RPC. For example, an existing disposable regtest directory can
be opened with:

```sh
cupidcoin --network regtest --datadir /path/to/existing-regtest \
  --disk-selected-state --indexed-chain-metadata \
  run --listen 127.0.0.1:19333 --local-rpc
```

From another local process owned by the same user:

```sh
cupidcoin --network regtest --datadir /path/to/existing-regtest \
  rpc-collect-private-indexes
```

The optional argument is a client wait of 1 through 300 seconds; the default is
300 seconds. The command uses the running node's enabled indexes. The client
does not select another storage representation. Standalone `rpc-serve` opens a
normal node and therefore rejects collection because it has neither private
index. A mining-only socket also rejects the operation.

RPC operation 18 has no request fields beyond the existing protocol and profile
scope. Named test profiles bind their network and genesis. Same-user socket
authentication, complete frame and EOF checks all precede maintenance. A success
reply carries two presence flags and seven unsigned 64-bit counters per present
index. Its payload is bounded to 117 bytes, excluding the four-byte framing
prefix and the optional 52-byte named-profile scope. Malformed
flags, trailing data, counter overflow and impossible page relationships are
rejected by the client before JSON is printed.

The JSON object has `owner` and `metadata` members. A disabled index is `null`.
Each present report contains:

| Field | Meaning |
| --- | --- |
| `roots_verified` | Verified descriptors, including an empty owner descriptor and empty metadata entry/arrival trees; metadata counts distinct domain/root/cardinality/genesis descriptors. |
| `nodes_retained` | Private node rows remaining after successful collection. |
| `nodes_removed` | Private node rows removed in this operation. |
| `file_bytes_before`, `file_bytes_after` | SQLite logical page count multiplied by page size for the private main database. |
| `reusable_bytes_before`, `reusable_bytes_after` | SQLite freelist pages multiplied by page size for that database. |

Collection runs synchronously on the serialized node owner and pauses its other
work. Request framing keeps its normal short deadline. After maintenance, the
bounded reply gets a fresh I/O deadline. A client timeout does not cancel work
or roll back a completed private commit. An interrupted or failed response can
leave one or both indexes collected, without a report reaching the client.
There is no automatic retry. A clean C++ allocation failure drops only that
request's connection, followed by the usual node health check; a latched storage
failure still stops the owner.

## Disk and memory interpretation

SQLite distinguishes reusable pages from a smaller file. With auto-vacuum
disabled, deleted pages join the freelist and can serve later inserts without
shrinking the file. Metadata explicitly selects that mode; owner reports retain
the actual library mode in component measurements. Physical compaction is a
separate operation and is not introduced here.
See [SQLite's auto-vacuum documentation](https://www.sqlite.org/pragma.html#pragma_auto_vacuum)
and [VACUUM](https://www.sqlite.org/lang_vacuum.html).

The report's file counters are logical page accounting, not filesystem allocated
blocks or the peak footprint of rollback journals and TEMP storage. SQLite can
cache small temporary tables before spilling them to disk, even when file-backed
temporary storage is requested. Its temporary-file implementation is version
dependent; see [SQLite temporary files](https://www.sqlite.org/tempfiles.html).

Logical page ranges include pages still held in SQLite's cache. They can be
nonzero before a private temporary database has opened or extended its
underlying file. The measurement tool separately observes that file's actual
logical length through the VFS interface.

`SQLITE_DBSTATUS_CACHE_USED` reports an approximate current sum of pager caches
for a connection; its high-water output is always zero. It is not a process
memory measurement. The benchmark keeps that counter separate from scoped C++
requests and process peak RSS, following the
[SQLite status interface](https://www.sqlite.org/c3ref/c_dbstatus_options.html).

Full collection still reads live trees and writes scratch marks. Pause duration,
disk work and rollback space can grow with live history and retained versions.
The implementation does not collect automatically, compact files, prune
accepted history, persist reusable indexes across restart, or reclaim paths
inside a single deep reorganization. The source of current authority, the
durable schema, consensus rules, monetary parameters and node defaults are
unchanged.

## Measurement method

Benchmark source `40916c19b984c8654da11f1278bba14a51fc35f1` adds direct
file and SQLite allocation observation to the signed-input tool. Relative to
the qualified implementation, it changes only that benchmark, its new VFS
header and optional CTest registration. Production and existing test sources
are unchanged.

Each recording uses real ML-DSA signatures in disposable regtest blocks.
Payments consolidate the previous coins so that two selected UTXOs remain
after height two, while accepted metadata and transaction history grow.
The normal regtest halving schedule remains active. A fixed fee is returned
through the next reward. Fixed test seeds do not make randomized signatures
byte-reproducible; each comparison replays one retained signed file.

Both modes use a fresh process and the same observer. At height one, every
64 blocks and the final height, the tool checks the complete selected ledger,
history, entries, arrivals, active heights and owner range against a resident
reference Chain and a separately maintained ledger. The collection mode calls
maintenance twice at each checkpoint. The second call must remove zero rows.
Both modes close and reopen the Node and check its complete state again.

The measured call includes both collectors, marking, sweeps, independent
verification, private commits and reports. It excludes input parsing, full
reference comparisons, independent SQL observation queries and JSON output.
Those reads warm the indexes before collection. Each pause is a single observed duration;
the experiment does not control host load or evict OS caches.

The forwarding VFS tracks simultaneous file lengths through original
`xOpen`, `xWrite`, `xTruncate`, `xFileSize`, `xFileControl`, `xClose` and
`xDelete` operations. It preserves the underlying return codes and methods,
queries actual sizes after operations that can change them, retains closed
PERSIST journals until deletion, and retains unlinked files until their last
handle closes. The fixed tracker holds 256 records and paths up to 4,096
bytes. Overflow, uncertain observations, mapped fetches and named
`DELETEONCLOSE` files invalidate the result. The last case can hide an unlink
inside a platform VFS open. Ordinary unnamed temporary files are supported.
See the [VFS contract](https://www.sqlite.org/c3ref/vfs.html) and
[file methods](https://www.sqlite.org/c3ref/io_methods.html).

Temporary-database extents include all observed private workspaces, not just
mark tables. Rollback, temporary, statement and super journals form another
category; WAL and ordinary database files are reported separately. Combined
peaks are maxima of simultaneous live sums. Adding category maxima can
overstate space when those maxima occur at different times. RAM journals,
shared-memory regions, allocated filesystem blocks and device traffic remain
outside this file-length measurement.

SQLite's process-global `MEMORY_USED`, `PAGECACHE_OVERFLOW` and
`PAGECACHE_USED` high-water counters are reset immediately before collection.
They report the heap, page-cache bytes obtained through that heap, and pages
from any configured external cache buffer. These overlapping counters cover
all SQLite connections and must not be added together. The heap counter
includes SQLite's own allocation overhead but excludes underlying allocator
overhead and external configured cache buffers. A malloc/free probe proves
that the memory counter is active before replay.
See [runtime status](https://www.sqlite.org/c3ref/status.html) and
[status meanings](https://www.sqlite.org/c3ref/c_status_malloc_count.html).

Scoped ordinary and aligned C++ allocation remains a separate measurement.
It excludes preexisting buffers, allocation headers, padding, stack and C
allocators. Process peak RSS includes the observer, reference Chain, input
buffers, verification, allocator retention and reopen. It does not isolate
the Node. The observer's extra size queries and allocation instrumentation
contribute to the measured pause.

## Recorded results

The retained comparison uses 256 and 1,024 signed blocks, with collection at
height one and every 64 blocks. The two modes reached identical public
identities at all five and seventeen shared checkpoints respectively, and
both reproduced the same complete state after reopen. These are fresh-process
controls on the same inputs, not before/after sizes from one collection.

| Blocks | Mode | Final owner nodes | Final metadata nodes | Owner logical page bytes | Metadata logical page bytes |
| ---: | --- | ---: | ---: | ---: | ---: |
| 256 | Collection off | 766 | 4,568 | 217,088 | 1,130,496 |
| 256 | Collection every 64 blocks | 3 | 1,535 | 61,440 | 716,800 |
| 1,024 | Collection off | 3,070 | 22,407 | 872,448 | 5,378,048 |
| 1,024 | Collection every 64 blocks | 3 | 6,143 | 61,440 | 2,240,512 |

The compact owner count is `2*2-1`. The three current metadata trees have
`(2*N-1) + (2*N-1) + (2*(N+1)-1) = 6*N-1` nodes. Accepted history remains
live, so metadata storage still grows. Every unchanged repeat removed zero
rows. All 44 collection calls returned their own C++ allocations to zero.

Later acceptance consumed freelist space in three observed intervals per
index in the 256-block run and fifteen per index in the 1,024-block run.
Summed net freelist decreases were 38/103 owner/metadata pages and 187/490
pages respectively. These are observed reuse events and net changes, not
identities or a count of distinct pages. Both indexes used 4,096-byte pages,
auto-vacuum mode zero and `cache_size=-1024`, a 1 MiB request.

The final collected owner index had 53,248 reusable bytes in both runs.
Metadata had 163,840 and 405,504 reusable bytes. A collection itself can
extend its page range while making room for scratch marks: the last
256-block collection grew metadata from 152 to 175 pages, and the last
1,024-block collection from 512 to 547. Deleting obsolete nodes and
shrinking the file are separate properties.

| Blocks | Maximum first collection pause | Maximum repeat pause | C++ requested-live peak in every call | Maximum SQLite heap peak | Maximum observed temporary-plus-journal extent |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 256 | 7.672537 ms | 6.708128 ms | 40,392 B | 6,294,768 B | 562,760 B |
| 1,024 | 36.794599 ms | 34.349027 ms | 40,392 B | 10,716,232 B | 4,005,744 B |

The larger run's longest first and repeat calls occurred at height 960.
The final height-1,024 calls took 35.102744 and 32.045156 ms. These single
samples include observer overhead and do not establish a latency bound or
a speed improvement. The scoped C++ counter recorded 23-27 calls and
41,846-42,580 total requested bytes per collection. SQLite's heap high-water
increase above the entry baseline ranged from 232,496 to 331,864 bytes in
both cases; its absolute peak includes the existing memory of all connections.

The largest `PAGECACHE_OVERFLOW` high-water values were 5,381,720 and
9,741,256 bytes. `PAGECACHE_USED` remained zero pages: this build used no
configured external page-cache buffer. Among the collection checkpoints,
the largest current owner-cache sample was 84,896 bytes in both workloads;
metadata samples reached 767,056 and 1,076,048 bytes. These sampled current
values are not continuously observed per-connection cache peaks.

The 256-block collection run recorded zero underlying temporary-database
file length even though its metadata page range was 716,800 bytes. Those
pages remained cache resident. Its rollback-journal peak still reached
562,760 bytes. At 1,024 blocks, temporary-database and journal peaks reached
2,240,512 and 1,765,232 bytes, with a simultaneous combined peak of
4,005,744 bytes. All checkpoint journal extents were zero; reading endpoints
alone would have missed the journal cost.

The largest increase of all tracked file lengths above collection entry
was 562,760 bytes and 1,908,592 bytes. Whole observed peaks were 9,009,392
and 26,837,936 bytes, including the already existing primary database and
WAL. These file lengths do not count RAM journals or physical filesystem
allocation. The uncollected 1,024-block metadata page range was 5,378,048
bytes while the observed temporary-file length was 5,361,664 bytes, another
reason to keep the two counters separate.

A separate owner fixture alternated 1,024 coins through six replacement
cycles. It ended with exactly 2,047 live nodes, a 4,591,616-byte logical
page range and 3,952,640 reusable bytes, and detected reuse during later
updates. A 12,288-coin fixture reached actual disk writes, retained 24,575
nodes and reported 2,150,944 current cache bytes. The metadata lease fixture
retired old registrations to one live lease while retaining capacity for
32 registrations. These finite component observations do not establish
long-duration process-memory or physical-disk bounds.

The [archive](data/private-index-collection-2026-12-03/README.md) retains
signed fixtures, original and compressed hashes, raw outputs, process
statuses, source and binary identities, qualification logs and reproduction
commands. Its verifier checks complete checkpoint sequences, canonical input
framing and commitments, exact node/page/report accounting, settings,
observation ranges and the instrument self-check. Synthetic controls are
labeled as verifier tests and are not presented as cryptocurrency transactions.
Final verification passed for both workloads, all 44 collection calls and
the supplied source, source-archive, binary and dependency catalogs. All
52 negative controls were rejected. The [comparison](data/private-index-collection-2026-12-03/comparison.json),
[environment](data/private-index-collection-2026-12-03/environment.json) and
[qualification summary](data/private-index-collection-2026-12-03/validation-summary.json)
record the measured values and exact scope of each check.

## Qualification and reproducibility

Fresh builds from a Git archive of
`1faee1546e511a0e518fd0f0726521a15dfeac64` passed all 49 selected CTest
suites. Both used two build and test jobs on WSL x86-64, OpenSSL 3.5.10
and SQLite 3.54.1. Both 251-file source manifests matched again after each run.

| Configuration | Selected suites | Result | CTest elapsed time |
| --- | ---: | --- | ---: |
| GCC 13.3.0, Release | 49 | All passed | 99.70 s |
| Clang 18.1.3, Debug, ASan/UBSan | 49 | All passed | 204.99 s |

The Clang run set `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`. Qt, optional independent
cryptographic interoperability and fuzz targets were disabled in these local
builds. This is a selected-suite result, not full-project or mainnet qualification.

The five new suites cover owner collection, metadata leases and collection,
store integration, socket behavior and CLI framing. They compare complete
independent ledgers and metadata, preserve copies after later publication and
Node closure, and release temporary and historical versions in controlled
order. A parent-active lease owns nodes absent from every other retained tree;
those nodes survive until that lease alone is released.

Fault cases reach missing or corrupt nodes, incomplete and excessive marks,
overbroad deletion, page exhaustion, SQL denial, commit veto and failed
rollback. Other cases collect abandoned preparation before an identical
retry, then exercise primary veto and lost acknowledgment. Publication guards
deny ordinary and aligned C++ allocation and SQLite operations after WAL
acknowledgment through core publication. They do not cover the later separate
pending-file write.

The RPC fixture delays actual collection beyond the ordinary five-second
request deadline, receives the completed reply with a longer client wait, and
checks that a shorter client timeout leaves completed maintenance usable.
An allocation fault after several owner marks must roll back cleanly, close
only that peer, and allow later info and collection requests. CLI fixtures
cover all four index-mode combinations, named-profile scope, complete replies
and malformed bounded frames.

The first qualification launcher stopped before configuration because its
dependency-hash command used `lib64/libcrypto.a`; the installed library is
`lib/libcrypto.a`. That failed preflight is retained separately. The corrected
fresh runs above both exited zero. Earlier development tests and the signed
16-block smoke are not substituted for those committed-source gates.

Fresh GCC Release and Clang ASan/UBSan builds of benchmark revision
`40916c19b984c8654da11f1278bba14a51fc35f1` separately passed the observer CTest,
standalone VFS self-check and signed 16-block recording with both replay
modes. The CTest runs took 0.03 and 0.05 seconds. Their 252-file source
manifests match each other; compared with the core qualification, only
`CMakeLists.txt`, the benchmark source and its new VFS header differ.
Production and existing test sources are byte-identical.

An earlier development self-check failed because its raw journal fixture had
not created the parent database needed by the Unix VFS permission check.
The corrected fixture creates that parent and uses the required exclusive
open flag for unnamed temporary files. The failed run and corrected
development run are retained separately from the fresh benchmark gates.
The final self-check covers overlapping files, closed PERSIST journals,
unlink and recreation, size hints, chunk rounding, baseline reset and seven
reached failure or unsupported-operation controls.

These are internal regression and review results. Independent security review,
long-running public operation and production release approval remain separate
requirements.
