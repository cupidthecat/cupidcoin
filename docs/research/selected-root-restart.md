# Selected-root restoration during authenticated restart

CupidCoin now restores the resident selected ledger from the authenticated root
that startup has already established. In an unanchored schema-v3 restart, this
removes a second pass through the selected chain's stored undo records. It
preserves validation of retained history, including signatures on inactive
branches. The measured result is lower cumulative C++ allocation traffic with
mixed constructor timings. It does not establish faster startup in general or a
bound on whole-node memory.[^implementation][^evidence]

The measured candidate is
`595a52580b2cf8ba5e5c076fd0971fe1eafa530b`. The baseline uses the qualified ordinary
core from `79ae68aba52f55627a6b0408ea1fb8f3ff667e2b`, linked to the candidate's
unchanged benchmark objects. The common benchmark source was first committed at
`8770428955f0e096f97e09bf1e7788ca93639c33`. Relinking those objects to the candidate
core reproduced both qualified candidate executables byte for byte. The baseline
is therefore a documented composition with separately qualified components, not
a fresh full build of the old revision.[^evidence]

Previously, unanchored resident restoration rebuilt branch-root authority while
checking every retained record, then reconstructed the selected ledger by
fetching and applying each selected block's undo delta again. The change removes
the `anchor || disk_selected` condition around the existing selected-ledger
loader inside the v3 guard. After history validation, the loader obtains the
selected root from the freshly checked authority and traverses its authenticated
leaves into the resident coin map and transaction-ID set.[^implementation]

This also applies when metadata is indexed but the selected ledger remains
resident. Schema-v2 restoration still uses its existing undo path. Anchored
startup and disk-selected startup already supplied the loader, so their
restoration semantics do not change. Explicit reindex, initial import and
activation remain separate paths. There is no database-schema, root-encoding,
consensus or monetary-policy change.[^implementation]

The retained-history pass remains mandatory for an ordinary unanchored v3 open.
Arrival ordering, parent membership, headers, cumulative work, body commitments
and cached deltas are checked. For each record, `replay_root` validates the block
against its independently established parent state, compares the resulting
delta, derives the canonical root and compares it with the stored root. This
includes accepted branches that did not win. The final selected tip must agree
with cumulative work, and the stored root-map cardinality must equal the
verified authority's cardinality. Reusing the selected root does not make a
stored checksum or root authoritative by itself.[^implementation]

The final resident ledger is then compared with the complete ordered SQL coin
and transaction-history tables. Both scans reject missing, differing and extra
rows, including an otherwise valid surplus history ID after the expected last
entry. Database `quick_check(1)`, owner-index definition checks and
`integrity_check(coins)` also remain. SQLite documents `quick_check` as linear
in database rows; its argument limits reported errors, not rows visited. It
omits index-to-table agreement, which explains the separate owner-index
check.[^implementation][^sqlite-checks]

These operations share one pinned read transaction. A metadata read fixes the
snapshot before restoration begins; the code checks that it remains pinned
through consumption and closes it before publishing the restored `Chain` and
cached-startup status. This uses SQLite's WAL snapshot semantics: another
connection can commit while the reader continues to see its earlier
snapshot.[^implementation][^sqlite-isolation]

The regression fixtures reach selected-root allocation failure and SQL
interruption after the history statement ends. They check that the caller's
chain and primary logical rows remain unchanged, and that a cleanly closed
failed attempt can be retried after removing the injected fault. Denying
transaction cleanup instead leaves the store unavailable until reopen. Further
fixtures cover concurrent WAL changes during the selected-table comparison,
missing and surplus selected rows, root/node/index corruption, and an inactive
block whose rewritten canonical body has an invalid signature. The old selected
undo path fails the new query-count regression.[^tests]

For a nonempty selected tree, let `H` be the number of selected non-genesis
blocks, `U` its live coins and `T` its transaction-history IDs. After the
ordered history statement ends, the old path performs `H` undo point reads.
The new path performs zero undo point reads, one selected-root lookup and
`2 * (U + T) - 1` branch-node point reads: one per leaf and internal node in
the binary tree. An empty genesis root needs no node reads. These counts exclude
the authenticated-tree work already performed during retained-history
validation.[^implementation][^evidence]

The benchmark observer attaches only to the primary database and partitions
recognized statement executions around the ordered history statement.
`SQLITE_TRACE_STMT` marks execution and `SQLITE_TRACE_PROFILE` marks its
observed finish; the latter is not independent proof that all rows were consumed.
The complete state and count checks provide that separate evidence. Callback
state is fixed-size and callbacks do not allocate dynamically or throw.
Attachment, query pinning, duplicate scans and connection lifetime are checked.
Observation failures reject the result after construction. SQLite's trace
documentation defines the event lifecycle and permits only one trace callback
per connection.[^observer][^sqlite-trace]

The retained run prepared five signed fixtures once and completed 90 fresh
process opens, for 95 successful commands. Each open received a byte-identical
closed clone. The runner compared the closed database catalog, selected state,
manifest commitments and output identities afterward, then rechecked the
original fixture, source, evidence and binary hashes. Preparation and file
copies were outside constructor timing. Copies and hash/catalog reads warm
filesystem caches; these are not cold-start measurements.[^evidence]

Each workload has three baseline/candidate pairs in each of three series.
The plain series disables the SQL observer and supplies the primary timings.
The SQL series counts queries; the allocation series adds the C++ allocation
observer to those SQL observations. Attachment and callback overhead are inside
observed constructor time. Pair order alternates, while workload and series
order remain fixed. Three pairs describe these observations without controlling
CPU frequency, scheduling, filesystem cache state or background activity.

The following plain-series values are medians in milliseconds, with observed
minimum and maximum in parentheses. Block counts are regular selected blocks;
every fixture also has two initial blocks. The fork fixture adds two inactive
branches of 32 blocks each. Every regular block contains the indicated number of
signed spends.[^evidence]

| Workload | Live coins / history IDs | Baseline ms | Candidate ms |
| --- | ---: | ---: | ---: |
| 64 blocks, 2 spends, fixed coins | 1 / 194 | 34.756 (34.534 to 35.338) | 36.470 (33.914 to 36.561) |
| 256 blocks, 2 spends, fixed coins | 1 / 770 | 151.385 (145.044 to 164.740) | 152.309 (147.249 to 156.814) |
| 256 blocks, 2 spends, growing coins | 513 / 770 | 190.104 (184.761 to 193.509) | 187.083 (183.351 to 189.815) |
| 256 blocks, 8 spends, fixed coins | 1 / 2,306 | 624.669 (593.244 to 640.205) | 592.926 (591.408 to 607.273) |
| 256 blocks, 2 spends, inactive forks | 1 / 770 | 200.323 (197.948 to 208.518) | 202.688 (183.390 to 207.600) |

Two candidate medians fell and three rose. The largest observed median reduction
was in the eight-spend fixture, but these samples support no general speedup
claim. The query exchange is substantial: the five baseline undo counts were
66, 258, 258, 258 and 258, while candidate node counts were 389, 1,541, 2,565,
4,613 and 1,541. History IDs grow even when the live coin count stays at one.
Fewer undo decodes can therefore coexist with more SQL executions.

Allocation counters were identical across the three repetitions within each
workload/core in the allocation series. The table reports observed constructor
counters as baseline to candidate. Requested bytes are cumulative allocation
traffic; peak live bytes measure concurrently live requested C++ storage in
that instrumented process.[^evidence]

| Workload | Allocation calls | Requested bytes | Peak live bytes |
| --- | ---: | ---: | ---: |
| 64 / 2, fixed | 40,632 to 38,619 | 15,880,915 to 15,685,882 | 86,093 to 86,143 |
| 256 / 2, fixed | 166,833 to 158,868 | 64,412,857 to 63,638,752 | 223,381 to 222,808 |
| 256 / 2, growing | 213,848 to 201,531 | 72,373,190 to 71,102,445 | 310,377 to 308,850 |
| 256 / 8, fixed | 456,059 to 449,374 | 248,022,865 to 247,041,912 | 347,283 to 345,688 |
| 256 / 2, forks | 202,915 to 194,950 | 79,792,803 to 79,018,698 | 249,493 to 248,920 |

Both call counts and cumulative requested bytes fell in every case. Peak live
C++ storage rose by 50 bytes in the smallest fixture and fell modestly in the
other four. Baseline and candidate path strings differ and contribute a small
counter footprint: the recorded candidate pre-constructor live bytes are two
bytes higher, and post-constructor live bytes ten bytes higher. The table keeps
those raw observations; no path correction or timing normalization is applied.
These counters exclude SQLite's allocator and are not process RSS. SQLite
allocation observations and process memory snapshots remain separately recorded,
and their independent peaks must not be added.

Every one of the 90 constructor samples reports zero kernel-attributed read
bytes. The run therefore does not resolve physical storage-read latency or the
trade-off when the selected working set cannot remain cached. The primary
database requests an 8 MiB page cache; that request is not a bound on all SQLite
or process memory. Larger selected-state and cache-pressure measurements remain
necessary before making a production-scale fast-restart claim.

The immutable candidate passed 53 selected CTest suites under GCC Release in
98.93 seconds and under Clang with AddressSanitizer, UndefinedBehaviorSanitizer
and leak checks in 195.89 seconds. Each configuration passed its 58-command
startup smoke. An earlier development comparison passed a 106-command paired
smoke run; it retains its separate development identity. The measurement driver's
own 95-command checks completed successfully. A separate Python verifier
reconciled all five fixtures, 95 command bundles, 90 opens and 45 paired
comparisons, and checked 47 external artifact receipts. Its eight synthetic
positive controls and 37 rejection controls passed. Review tightened its baseline
link check to bind the recorded command to the declared benchmark object and
exclude additional objects, response files and linker scripts. The corrected
verifier passed the unchanged measurements; both verifier runs remain archived.
It checks retained bytes, identities and accounting; the Node binaries perform
signature and consensus validation. Qualification, component-link provenance
and measurement records are described in the [evidence archive][evidence].[^tests]

The current recommendation is to retain this small reuse of established
authority for its simpler restoration path and lower allocation traffic.
Resident selected state and resident metadata still scale with their contents.
Startup still validates retained unanchored history and performs structural and
selected-table checks. This change adds no reusable authority across restarts,
does not solve pruning or durable cache recovery, and does not authorize
deferring corruption detection. Those questions remain the separate design
scope of [issue #155](https://github.com/cupidthecat/cupidcoin/issues/155).

[evidence]: data/selected-root-restart-2026-12-04/README.md
[^evidence]: [Retained measurements and provenance][evidence], including the measurement tree's `samples.jsonl`, `comparison.json`, `catalogs/`, `provenance/` and command records.
[^implementation]: Candidate source: [chainstate restoration and SQL checks](https://github.com/cupidthecat/cupidcoin/blob/595a52580b2cf8ba5e5c076fd0971fe1eafa530b/src/chainstate.cpp), [cached chain reconstruction](https://github.com/cupidthecat/cupidcoin/blob/595a52580b2cf8ba5e5c076fd0971fe1eafa530b/src/chain.cpp), and [authenticated tree traversal](https://github.com/cupidthecat/cupidcoin/blob/595a52580b2cf8ba5e5c076fd0971fe1eafa530b/src/persistent_branch_tree.cpp).
[^tests]: [Persistent branch regression fixtures](https://github.com/cupidthecat/cupidcoin/blob/595a52580b2cf8ba5e5c076fd0971fe1eafa530b/tests/persistent_branch_tests.cpp); qualification identities and logs are retained with the [archive][evidence].
[^observer]: [Startup observer source](https://github.com/cupidthecat/cupidcoin/blob/8770428955f0e096f97e09bf1e7788ca93639c33/benchmarks/block_body_startup.hpp).
[^sqlite-trace]: SQLite, [SQL trace hook](https://www.sqlite.org/c3ref/trace_v2.html) and [trace event codes](https://www.sqlite.org/c3ref/c_trace.html), consulted 2026-12-04.
[^sqlite-checks]: SQLite, [quick_check](https://www.sqlite.org/pragma.html#pragma_quick_check) and [integrity_check](https://www.sqlite.org/pragma.html#pragma_integrity_check), consulted 2026-12-04.
[^sqlite-isolation]: SQLite, [isolation and concurrency](https://www.sqlite.org/isolation.html), consulted 2026-12-04.
