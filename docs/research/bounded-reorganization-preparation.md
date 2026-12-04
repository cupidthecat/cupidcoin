# Bounded reorganization preparation

## Scope and motivation

Combining disk-selected state with indexed chain metadata removes the resident
selected ledger and historical metadata vectors. A winning fork previously
still constructed both complete suffix vectors and a `BranchState` map for
every distinct coin and transaction-history key touched by that fork.
Consequently, a long reorganization could retain memory proportional to its
history even when ordinary indexed operation used bounded caches.

The combined mode now represents the suffixes through captured active-height
roots and reconstructs the prospective state in a private file-backed
workspace. This path applies only when both options are enabled, a candidate
has more cumulative work, and its parent differs from the selected tip.
Ordinary extensions, losing/staged imports and the resident reference paths
keep their existing state-preparation representations. No consensus rule, durable database
schema, network parameter, default mode or fork-depth limit changes.

The implementation is in [chain paths](../../src/chain_paths.hpp),
[Chain](../../src/chain.cpp), [the transition interface](../../src/reorg_state.hpp),
[the workspace](../../src/reorg_workspace.cpp) and
[the chainstate comparison/binding helpers](../../src/chainstate_reorg.hpp).
The production change and memory fixture are pinned to
`36f7fc96a16eecdc703b688fa34b10f2a93bf866`. The GCC qualification and
identical-input comparison below cover that source. A subsequent test-only
change adds a shorter higher-work case; the fresh Clang sanitizer
qualification covers that later revision.

**Subsequent implementation — issue #151.** Commit
`1faee1546e511a0e518fd0f0726521a15dfeac64` adds explicit idle collection of
obsolete owner and metadata paths. Captured metadata versions now have shared
leases and preparation/path guards, preserving copied and unpublished parent
roots through collection. [Private index collection](private-index-collection.md)
describes this later work and tracks its qualification. The source identities,
suite results and memory comparison below remain attributed to the original
reorganization implementation and its test-only follow-up.

## Captured suffixes

The chain finds the common ancestor with two header cursors. Each retreat
checks the preceding height. It confirms the common ancestor against the old
active-height root, removes the old suffix from an unpublished copy of that
root, and inserts the candidate parent's ancestry at explicit heights.
The reverse walk checks each header and finishes at the same common ancestor.

This produces a scalar descriptor for each suffix: the captured authenticated
root, starting height, count and traversal direction. An indexed `BlockPath`
returns one owned identifier per lookup. The disconnect path runs from the old
tip toward the common ancestor; the connect path runs from that ancestor toward
the candidate parent. Reading the disconnect path in reverse preserves the
existing ancestor-to-tip priority for reconsidering disconnected payments.

The descriptors never consult a changing published active root. Copied Chains
keep their earlier metadata roots, and the shared index rejects writes from a
superseded snapshot. The current indexed path holds a snapshot lease and a
borrowed-path guard. An exclusive preparation guard protects raw intermediate
roots. The unpublished parent path commits to private scratch storage before
reconstruction or a later policy callback can fail; both parent and final
snapshots acquire leases before the durable callback. Only the final snapshot
is published after primary acknowledgement. Unreachable metadata paths left
by an unsuccessful attempt can be reclaimed once the indexes are idle, while
all live leases remain protected.

The candidate is validated against its authenticated parent before this
speculative path is built. A rejected candidate body therefore does not cause
the whole fork's private preparation. The existing consensus validator remains
the only validator.

## Independent reconstruction

`ReorgWorkspace` starts with the selected tip's independently authenticated
state root and published coin/history counts. It reads a content-addressed
node from its private `reorg_nodes` table if present, otherwise from a borrowed
primary `BranchNodeStore`. Only a completed missing-row result permits that
fallback. An invalid SQL type, malformed bytes, hash or prefix mismatch, or
storage error cannot become absence or be hidden by a second source.

The tree format and updater are the existing local branch-state format. The
new reverse direction swaps each canonical mutation's authenticated before and
after values. This also reverses history membership: an identifier introduced
by a block must exist before its undo removes it. A replacement at the same
outpoint checks the complete current coin and restores the complete previous
coin, including height, owner, amount and coinbase flag.

Reconstruction streams one historical delta at a time; the candidate block and
its delta remain bounded by existing block limits. The tree mutator retains
only the current delta's mutation vector. The compressed tree's key width
bounds traversal depth; no decoded-node cache or set of all touched keys is
retained. Coin and history cardinalities advance
separately with checked subtraction and addition for every block. Root
equality does not itself encode those scalar counts.

Reconstruction applies the old branch's inverse deltas, then the replacement
branch's forward deltas. Its result must equal the independently authenticated
candidate-parent root before the candidate delta is applied. An incomplete
undo can omit a key without violating any local mutation precondition; the
independent expected-root comparison is therefore essential. The final scratch
root is also compared with the root separately computed for the candidate in
the primary database.

This is an implementation consistency check under the existing canonical-tree
and hash assumptions. It is not a new consensus commitment, a peer proof, a
second independent consensus implementation or a proof against every shared
implementation error.

## SQL comparisons and transaction phases

The primary database retains one owned write transaction throughout acceptance.
Before changing selected SQL rows, chainstate compares the old SQL view with
the immutable selected root for a streamed superset of affected keys:

- Spent and created outpoints, plus transaction identifiers, from every
  disconnected and connected historical delta.
- Every candidate transaction identifier, input outpoint and output outpoint.

Repeated keys are checked again rather than accumulated in a deduplication
set. Candidate outputs that are created and spent within the same block remain
in this stream even though they are absent from the net delta.

After SQL applies the selected transition, the same key stream compares the
new materialized SQL state, the sealed independent scratch view and the primary
candidate tree. Policy reads use that comparison as well. Checks of the exact
selected tip, authenticated roots and affected-row count remain in place.

Each borrowed primary store belongs to a particular transaction phase.
`BranchNodeStore::require_readable()` lets the workspace check that capability
before every public coin/history/empty query, including a zero root or a result
available entirely in scratch. A non-null pointer alone is not sufficient.

The workspace seals its private transaction before primary mutation. Before
the parent phase ends, it releases its scratch cursors and drops the borrowed
adapter. A fresh selected-phase adapter is bound for final comparisons and
policy; a scope guard unbinds it before that adapter is destroyed. Exceptional
cleanup only clears the pointer and closes private cursors, so it does not
dereference an expired parent adapter.

## Publication and failure boundaries

The workspace belongs to `Chainstate::Impl`. Its connection remains alive
through primary commit acknowledgement. The next private preparation clears
the previous attempt's rows; ordinary publication does not close the
connection, finalize cursors, clear rows or run another scratch query.

All fallible policy and primary preflight checks finish before the owner
index enters its prepared state. Owner preparation streams the same ordered
deltas, commits its private transaction, and leaves its old root published.
Verified-root authority publication and the primary commit then retain their
existing requirement to reopen after failure. Only after acknowledged primary
durability do the owner root, selected tip/counts and prepared Chain metadata
become visible through nonthrowing assignments.

This no-allocation/no-query publication boundary concerns core state
publication. Node's separate pending-file persistence still happens afterward
and can report that a block was saved while pending-state persistence failed.
The prepared pending pool itself remains bounded by its configured limits.

| Outcome | Required behavior |
| --- | --- |
| Invalid header or candidate body | Reject before speculative fork preparation; publish nothing. |
| Ordinary policy refusal, or workspace allocation failure followed by clean rollback | Preserve the old selected publication and permit retry. |
| Scratch SQL, content authentication, phase or count failure | Mark chainstate unavailable and require reopen. |
| Scratch rollback failure | Keep the failure latched; cleanup may finish after the obstruction is removed. |
| Owner preparation, root-authority publication or primary commit failure | Require reopen; do not infer a durable outcome from a failed acknowledgement. |
| Successful primary acknowledgement | Publish prepared core descriptors without new allocation or SQL. |

The allocation-retry rule is specific to a cleanly discarded workspace attempt.
Existing shared metadata and owner-index failures can invalidate their own
authority and require reopen. A private scratch commit never makes a
value-bearing chain state authoritative. Reopen reconstructs from the primary
database's actual durable outcome.

## Alternatives considered

| Approach | Decision and reason |
| --- | --- |
| Captured ranges in the existing active-height tree | Chosen. They provide both traversal orders without retaining suffix vectors or adding another path index. |
| Reuse the canonical branch tree with reversed authenticated mutations | Chosen. It preserves the existing encoding and exact value/absence checks for both ledger domains. |
| Repeat affected-key scans under one primary transaction | Chosen. It trades repeated reads for bounded retained key state and preserves the original/final comparisons. |
| Keep one private workspace for the store's lifetime | Chosen. It moves retirement and fallible cleanup away from acknowledged publication. |
| Keep resident suffix vectors and touched-key maps | Declined for combined mode because their retained memory grows with fork history. They remain the reference path in other modes. |
| Add a second SQL table of unauthenticated before/after values | Declined for this slice. It would require a separate authenticated completeness design while duplicating a state representation already available in the branch tree. |
| Trust candidate-parent validation alone and remove selected-state reconstruction | Declined. It would discard the independent check connecting the old selected state, retained undo and candidate-parent authority. |
| Split a winning reorganization across primary commits | Declined. It would change the existing atomic selected-state boundary and its failure/retry semantics. |
| Impose a consensus reorganization-depth cutoff | Declined. The resource problem is addressed in local storage and traversal without changing which valid higher-work branch may win. |
| Reclaim shared metadata/owner history or prune accepted blocks in this change | Deferred from the measured reorganization change. Issue #151 subsequently adds collection of obsolete private paths; accepted-history pruning and network recovery remain separate work. |

Bitcoin Core is a useful comparison, not a drop-in transaction model. At
revision [`2f3f6397bb92beccaccce16742f0574d1617fb3e`](https://github.com/bitcoin/bitcoin/blob/2f3f6397bb92beccaccce16742f0574d1617fb3e/src/validation.cpp#L3278),
`ActivateBestChainStep` disconnects toward a fork, uses a bounded disconnected
transaction pool and builds connection batches of at most 32 block pointers.
The design inference for CupidCoin is to avoid retaining a complete suffix.
CupidCoin keeps its existing single primary commit instead of adopting
Bitcoin's activation flow. No Bitcoin code or consensus behavior is imported
by this change.

## Resource limits

The workspace requests a 1 MiB SQLite page cache, enables dirty-page spilling,
disables memory mapping and rejects an always-in-memory temporary-store build.
It uses an unnamed private temporary database. SQLite documents that an empty
filename creates a temporary database whose pages can spill to a file; small
databases can remain cached. See [temporary databases](https://www.sqlite.org/inmemorydb.html#temporary_databases)
and [temporary storage configuration](https://www.sqlite.org/tempfiles.html#the_sqlite_temp_store_compile_time_parameter_and_pragma).

SQLite describes `cache_size` as a suggested cache bound and `cache_spill`
as permission to write dirty pages during a transaction. The setting is not a
bound on every allocator, journal, connection or process mapping.
[SQLite cache settings](https://www.sqlite.org/pragma.html#pragma_cache_size);
[dirty-page spilling](https://www.sqlite.org/pragma.html#pragma_cache_spill).

Private disk use grows with the work done during a fork, and a large attempt
can leave a high-water file allocation. Clearing rows at the next preparation
does not establish physical file shrink. If no later reorganization starts,
the sealed workspace remains until the store closes. Metadata and owner
indexes retain obsolete paths until explicit idle collection or reopen.
Live snapshot leases remain protected, and collection does not run inside a
single deep preparation. Collection does not guarantee physical file shrink
or bounded long-running scratch disk use.

Time and I/O remain proportional to the histories and keys traversed, with
additional repeated proof and SQL reads. The design does not add a total-work
limit, cancellation protocol or scheduler for a very deep valid fork. Ordinary
restart still rebuilds the private indexes. Explicit private-index collection
is a separate idle operation, with no automatic trigger. Accepted-history
pruning, network redownload and the resident full verify/reindex paths remain
separate concerns.

## Qualification

The source at `36f7fc96a16eecdc703b688fa34b10f2a93bf866` passed 44 selected
CTest suites in a fresh GCC 13.3.0 Release build in 88.07 seconds. The build
and CTest run used two parallel jobs on WSL x86-64, with OpenSSL 3.5.10 and
SQLite 3.54.1. All 243 captured source hashes matched again after the run.
Qt, optional independent cryptographic interoperability and fuzz targets
were disabled. This result covers the selected suites, not every project
target.

Commit `6df18e4d1b5f4dfefddb4f7130ea7b4fc3646076` subsequently changed only
`tests/reorg_preparation_tests.cpp` within the captured source/CMake set.
The exact test source at that commit passed an incremental GCC check in
0.53 seconds. Five other files in that development snapshot retained one
extra trailing blank line: `src/reorg_state.hpp`, `src/reorg_workspace.cpp`,
`src/reorg_workspace.hpp`, `tests/reorg_tree_tests.cpp` and
`tests/reorg_workspace_tests.cpp`. The retained targeted-check manifest
preserves those source bytes; that snapshot is not byte-identical to the
commit. The fresh Clang sanitizer run at the committed revision is
recorded separately: Clang 18.1.3 Debug passed the same 44 selected suites
in 181.14 seconds with ASan, UBSan and leak detection. The run used
`ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`; all 243 captured source
hashes matched afterward. The production implementation and memory fixture
are unchanged between the two fresh source snapshots. The GCC 44-suite and
memory results remain attributed to `36f7fc9`.

- [Tree tests](../../tests/reorg_tree_tests.cpp) compare manually encoded small
  roots and independently specified complete ledgers, forward/inverse
  transitions, replacement and history cancellation, omitted undo, malformed
  nodes and deterministic differential transitions.
- [Workspace tests](../../tests/reorg_workspace_tests.cpp) exercise clean
  fallback versus corrupt-present rows, phase binding even at an empty root,
  cardinality failures, SQL denial, commit veto, page exhaustion, rollback
  obstruction, allocation retry and cursor release. A component fixture uses
  8,192 coins and 8,192 history IDs in batches of 64 and measures the private
  cache separately.
- [Integration tests](../../tests/reorg_preparation_tests.cpp) cover policy and
  allocation refusal, invalid candidates before preparation, transient
  candidate keys in both SQL phases, primary commit outcomes, pending order
  and guards around acknowledged publication.
- [Memory tests](../../tests/reorg_memory_tests.cpp) compare signed forward and
  reverse forks with a separate resident Chain, complete selected-state
  streams, active-height mappings and reopen. The default shapes use fork
  depths 64 and 512 with one or eight payment outputs.

The GCC run reported 1,220 tree checks, 139 workspace checks, 726 integration
checks and 28,483 memory-fixture checks. Clang reported 1,220, 139, 798 and
28,483 respectively, including the added integration case. These are
assertion counts within finite fixtures. They do not represent independent
implementations or exhaustive coverage. The retained
[validation summary](data/bounded-reorg-2026-12-03/validation-summary.json),
[GCC results](data/bounded-reorg-2026-12-03/gcc-ctest.xml),
[Clang results](data/bounded-reorg-2026-12-03/clang-ctest.xml) and
[source manifest](data/bounded-reorg-2026-12-03/gcc-source-sha256.txt)
identify the exact runs. Commands, raw output and dependency/binary hashes
are retained in the same evidence directory. Full
[GCC](data/bounded-reorg-2026-12-03/raw/gcc-tests.txt) and
[Clang](data/bounded-reorg-2026-12-03/raw/clang-tests.txt) test logs preserve
output that CTest truncates in its JUnit report.

The separate GCC workspace component streamed 8,192 coins and 8,192 history
identifiers in batches of 64. After sealing, SQLite reported 1,075,472 bytes
of page-cache use, 7,012,352 bytes from page count times page size, and 34,758
cache writes. The fixture checks spilling, authenticated reads and clearing
the prior attempt's logical rows. These are component observations at that
boundary; they do not measure peak process memory or physical device writes.

## Identical-input memory comparison

The negative control compiled the unchanged memory fixture against the
preserved [`54c1806a825b1dfee720cfc791dc0f9e469525a8` implementation](https://github.com/cupidthecat/cupidcoin/tree/54c1806a825b1dfee720cfc791dc0f9e469525a8),
using that revision's own headers and ABI. Its 234-file source manifest was
rechecked before compilation, and the shared fixture-support headers matched.
The fixture source SHA-256 is
`2364737729829ecf6fa9577157f220e7c966082adcff8158f812d7040b28885f`.
Both builds used GCC 13.3.0 with `-O3 -DNDEBUG -std=c++20` and the same
OpenSSL and SQLite static libraries.

For each shape, the new binary recorded canonical signed block frames, then
both binaries replayed that exact file. The ordered fixture commitment,
before/forward/reverse tips, cumulative work and coin/history counts matched
across recording, new replay and baseline replay. The fixture also checked
complete selected coins, historical identifiers and active heights against
resident reference Chains, and checked the final state after reopening.
The new recording and replay reported equal peaks and allocation-call counts.

| Fork depth | Outputs per payment | Baseline forward bytes | Baseline reverse bytes | New forward bytes | New reverse bytes |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 | 1 | 129,254 | 136,806 | 32,262 | 32,094 |
| 512 | 1 | 803,046 | 853,606 | 32,262 | 32,094 |
| 64 | 8 | 370,894 | 382,142 | 35,510 | 35,342 |
| 512 | 8 | 2,700,494 | 2,754,750 | 35,510 | 35,342 |

Each value is the peak simultaneously live requested C++ bytes allocated
during one synchronous `Node::accept_block` call. Both baseline depth-64
cases exited successfully. Both baseline depth-512 cases completed their
state comparisons and then exited with the unchanged 524,288-byte allowance
assertion. Their retained stderr contains that failure; the new recording
and replay passed the same assertion in every shape. The complete values
and identities are in [comparison.json](data/bounded-reorg-2026-12-03/comparison.json).

The new peaks were equal at depths 64 and 512 for each output count and
direction. Allocation calls still increased: with eight payment outputs,
forward calls rose from 242,306 to 2,186,877 and reverse calls from 246,631
to 2,190,773. The baseline used fewer calls in every compared operation.
Streaming reduces the retained C++ state in these fixtures while repeating
tree and SQL work. This comparison did not measure latency or establish a
speed improvement.

The memory allocator counts requested C++ bytes allocated during one synchronous
`Node::accept_block` call and still live at each point in that call. Its
generation tags exclude allocations made while building fixtures or reference
ledgers. It covers ordinary and over-aligned allocation/deallocation forms.
The memory assertion concerns peak simultaneous requested bytes, not the
sum of allocation requests.

This counter excludes earlier retained buffers, allocation-header/padding
costs, SQLite and OpenSSL allocations made through C allocation APIs, stack
space and process RSS. Its thread-local accounting assumes the measured
allocation/free activity stays on one thread. The fixture is not evidence
about asynchronous allocation ownership. Growing depth also grows history;
varying output count changes the number of coin keys within a bounded block, but these
shapes do not independently grow an unrelated shared prefix.

The fixture's fixed private-key seed is public test material. It fixes the
key, but OpenSSL ML-DSA signing uses per-message randomness by default.
Witnesses affect CupidCoin's Merkle roots and block IDs, so regenerating the
fixture can change its signed bytes. This follows from the
[OpenSSL 3.5 ML-DSA signing parameters](https://docs.openssl.org/3.5/man7/EVP_SIGNATURE-ML-DSA/#ml-dsa-signature-parameters)
and the local [signer](../../src/crypto.cpp) and [witness commitment](../../src/codec.cpp).

The exact signed frames are retained as deterministic gzip files under
[the fixture directory](data/bounded-reorg-2026-12-03/fixtures).
[fixture-manifest.json](data/bounded-reorg-2026-12-03/fixture-manifest.json),
[fixtures.sha256](data/bounded-reorg-2026-12-03/fixtures.sha256) and
[compressed-fixtures.sha256](data/bounded-reorg-2026-12-03/compressed-fixtures.sha256)
bind the original and compressed bytes. The retained
[commands](data/bounded-reorg-2026-12-03/commands.sh) and
[comparison verifier](data/bounded-reorg-2026-12-03/verify-comparison.py)
provide the replay procedure. Replay the preserved frames when comparing
implementations; regenerating them is a different experiment.

The passing local allowance supports these implementation and fixture
comparisons. It does not prove a universal memory bound, independent
cryptographic or consensus security, production performance, hardware
power-loss recovery or mainnet readiness. Scratch-cache and process-memory
measurements remain separate from the C++ allocation counter.
