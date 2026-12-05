# Persistent branch state

The branch tree addresses the repeated selected-state reconstruction in issue #54. It is an optional local storage format. It does not change the wire protocol, proof of work, transaction validation, selected-chain policy, or the block hash. The roots are not consensus commitments.

## Operation

Stop the node and take a complete backup of the data directory before enabling the new format. Run `cupidcoin --datadir DIRECTORY enable-branch-state` with the network selection appropriate to the directory. Activation validates the entire stored history and upgrades the chainstate schema to version 3. Ordinary opens and imports then use the new format; another flag is not necessary. Existing version-2 databases and new directories remain on the reference format until explicitly enabled. A binary that only knows version 2 cannot open version 3. There is no automatic downgrade.

Activation checks the canonical history, previous cached deltas, and selected materialized state under the existing directory lock and a SQLite write transaction. It derives every accepted root starting at the empty genesis state, revalidates each block, and compares its computed delta with the stored delta. The new tables, roots, and schema version commit together. A failed activation leaves no partially published tree. Unanchored version-3 startup independently rederives roots during the ordered cached record scan and compares canonical node bytes and root mappings with the database. It validates each block and its stored delta while the scan owns that record, then walks the verified selected root to construct the resident ledger and compare the complete selected SQL materialization. This avoids a second selected-undo pass. Both operations remain in one pinned snapshot, and publication follows successful comparison and cleanup. Startup still performs full consensus validation, including inactive branches; the startup report counts the fully revalidated roots and ordered logical payload. An explicit restart anchor authenticates its prefix separately. See [selected-root restoration and its measured trade-off](research/selected-root-restart.md).

`verify` independently replays the reference chain and checks the selected materialized state, stored history, and tree. Startup and verification require both authenticated table definitions even when the store has no accepted blocks. `reindex` on an activated directory rebuilds derived state and the tree in a transaction, from independently replayed canonical history. It counts the expected row mutations and compares the rewritten history, selected ledger, and tip with the independent replay before commit. A failed check rolls back the repair; explicit reindex can also restore a missing or malformed authenticated table. Neither migration nor reindex deletes accepted blocks.

`collect-branch-garbage` checks every accepted root and reachable node before
atomically removing unreachable rows. It replays the complete history by
default. A stopped pruned node can supply its independently retained local
restart anchor to authenticate the prefix and replay the suffix. See
[collection and its limits](research/verified-branch-gc.md).
The archive utility also supports [recovering missing historical branch
nodes](research/archived-branch-recovery.md) from an intact ancestor of the
target and a complete local anchor.
The stopped-node [schema v7 retention command](research/branch-state-retention.md)
records older tree omissions and keeps periodic recovery ancestors.

The optional [disk-selected state mode](research/disk-selected-state.md) streams
the selected coin and historical-ID sets instead of retaining those maps.
It requires an already activated directory and remains experimental.

## Representation and authority

The optional [schema v4 migration](research/durable-block-metadata.md)
adds a checked header and body checksum record for each accepted block.
It requires a complete v3 store and preserves every canonical body and undo
record.

Two disjoint key domains share one compressed binary radix tree. An unspent-output key consists of a domain byte, the 48-byte transaction ID, and the canonical four-byte output index. Its value is the canonical 67-byte coin record. A historical-ID key uses a different domain byte, the transaction ID, and four zero bytes; membership is its value. The path length is bounded by 424 key bits. Full keys in leaves and masked prefixes in branches authenticate successful lookups and absence.

The format uses SHA3-384 with the `CupidCoin/branch-node/v1` domain. A coin leaf is 121 bytes, a historical-ID leaf is 54 bytes, and a branch is 152 bytes (node type, two-byte split position, canonical prefix, and two child hashes). The all-zero hash denotes an empty tree. Every read checks the content hash and encoding, including the parent-prefix constraint; a missing referenced node or malformed value is an operational error. Nodes are immutable and deduplicated by content hash. A block-to-root mapping is checked against an independently verified in-memory root, rather than serving as an authority by itself.

Each validated block applies its net delta as a sorted bulk update to its parent's root. The updater checks spent values and insertion absence, copies touched paths, and shares unchanged subtrees. It writes only final replacement nodes, not one intermediate tree per mutation. Its transient mutation array is proportional to the block delta and its recursion is bounded by the key width. There is no cross-transaction cache of tree nodes. A losing or tied block uses that parent's authenticated coin and historical-ID view directly; it does not reconstruct from the selected tip. The winning and direct-extension paths retain independent selected-state checks and use the existing materialized UTXO/history tables, resident ledger, and exact disconnect/connect suffix for publication and policy preparation. Selected coin-view lookups also compare the authenticated tree.

One SQLite write transaction owns block acceptance. The canonical body, undo record, tree nodes, root, and any selected-state changes commit together. Pending-state preparation and all root-map allocations precede the commit; accepted in-memory roots become visible only after commit acknowledgement. Prepared statements do not escape the transaction. In v3, staged sync validates each losing or tied block against a bounded forward overlay on the first parent's authenticated root. It records the original value or absence of every key read or changed, including keys touched during validation that cancel from the net delta. Each block's validated delta derives its own root. After all candidate writes, a new view rereads those original keys against the original verified root. The original and selected root mappings, staged root rows and root nodes, selected tip, and exact SQL write count are checked before commit. V2 still reconstructs the first parent from the selected state and independently rereads selected-base keys.

## Prior work

The [Ethereum Patricia Merkle trie documentation](https://ethereum.org/developers/docs/data-structures-and-encoding/patricia-merkle-trie/) describes authenticated path-compressed state and root-addressed lookup. The [go-ethereum trie implementation](https://github.com/ethereum/go-ethereum/blob/master/trie/trie.go) illustrates commit ownership and immutable persisted nodes. The [Diem Jellyfish Merkle Tree paper overview](https://developers.diem.com/docs/technical-papers/jellyfish-merkle-tree-paper/) discusses persistent, versioned authenticated state optimized for database storage. These informed the separation of version roots, immutable nodes, path copying, and explicit key domains. CupidCoin uses its own fixed-width binary encoding, not Ethereum's nibble/RLP format or Diem's version-keyed node storage.

SQLite's [isolation](https://www.sqlite.org/isolation.html), [transaction](https://www.sqlite.org/lang_transaction.html), and [WAL](https://www.sqlite.org/wal.html) documentation describe the snapshot and atomic transaction boundaries used here. SQLite transaction success does not independently prove the correctness of a root or prevent damage to stored data; the validation and content-address checks establish those separate properties.

## Measurements

Raw standalone-tree results (before lazy undo integration): [persistent-branch-state-2026-12-03.csv](benchmarks/persistent-branch-state-2026-12-03.csv). The `persistent_branch_bench` target uses actual ordinary Chainstate acceptance in fresh databases, with a selected branch followed by either an adjacent losing fork or strict alternation between two losing forks. No staged batches are used. Each fork has the stated depth. The benchmark checks the winner after reopening, outside the measured losing-import phase. The reference and tree modes run in the same GCC Release binary on WSL. The integrated benchmark also counts historical undo queries and excludes independent post-import delta checks from read counts.

| Fork depth | Competing branches | Outputs/block | Reference point reads | Tree node + root reads | Maximum reads/import, reference / tree | Database bytes, reference / tree |
|---:|---:|---:|---:|---:|---:|---:|
| 32 | 1 | 8 | 14,000 | 2,836 | 577 / 131 | 237,568 / 618,496 |
| 128 | 1 | 8 | 221,888 | 14,726 | 2,305 / 159 | 933,888 / 2,691,072 |
| 512 | 1 | 8 | 3,541,760 | 73,472 | 9,217 / 201 | 3,608,576 / 11,538,432 |
| 128 | 2 | 8 | 443,776 | 29,536 | 2,305 / 159 | 1,204,224 / 3,813,376 |
| 512 | 2 | 8 | 7,083,520 | 147,084 | 9,217 / 201 | 4,702,208 / 16,588,800 |
| 128 | 2 | 128 | 6,357,376 | 302,684 | 33,025 / 1,733 | 14,897,152 / 38,453,248 |

Point reads count the selected coin/history queries, authenticated node queries (including deduplication verification), and root queries. They exclude metadata-tip reads and mutation SQL. Node payload bytes count hash and node bytes without SQLite overhead; database bytes are checkpointed page count times page size. Peak transient C++ allocation measurements exclude SQLite/OpenSSL allocations and are not RSS. Timing is a single synthetic run, with concurrent builds/tests; it is not a latency guarantee.

The 512-block alternating case reduced point reads approximately 48-fold and peak transient C++ bytes from 2,305,837 to 51,933, but increased the database from 4.70 MB to 16.59 MB. Reopening the latter took about 1.38 seconds versus 0.11 seconds in that fixture. The depth bound concerns tree paths, not the number of entries in the database, SQL B-tree costs, signature validation, or the amount of a selected reorganization.

### Combined tree and lazy undo

[Combined measurements](benchmarks/persistent-branch-lazy-undo-2026-12-03.csv) repeat the same workloads with verified lazy undo enabled in both formats. The table includes the historical undo query count in the total. The point-read counts exclude the benchmark's independent post-import delta check; timings include that check. All measured tree imports were losing or tied, and none accessed historical undo.

| Fork depth | Competing branches | Outputs/block | Reference total reads | Reference undo reads | Tree total reads | Maximum reads/import, reference / tree |
|---:|---:|---:|---:|---:|---:|---:|
| 32 | 1 | 8 | 15,520 | 1,520 | 2,738 | 640 / 131 |
| 128 | 1 | 8 | 246,400 | 24,512 | 14,404 | 2,560 / 159 |
| 512 | 1 | 8 | 3,934,720 | 392,960 | 73,808 | 10,240 / 215 |
| 128 | 2 | 8 | 492,800 | 49,024 | 29,032 | 2,560 / 159 |
| 512 | 2 | 8 | 7,869,440 | 785,920 | 147,238 | 10,240 / 215 |
| 128 | 2 | 128 | 6,406,400 | 49,024 | 304,426 | 33,280 / 1,733 |

The 512-block alternating workload uses approximately 53 times fewer counted reads. Its peak transient C++ allocation falls from 2,307,421 to 53,517 bytes, while checkpointed database size rises from 4,689,920 to 16,592,896 bytes. The tree's full-history startup checks remain more expensive (0.596 seconds versus 0.070 seconds in that run). These are separate runs with newly generated fixture keys, so the exact trie node counts need not match the standalone measurements.

Both GCC Release and Clang ASan/UBSan passed all 21 selected tests on the combined code. The branch regression denies reads of the undo column: losing and tied ordinary imports succeed without a historical undo read; a winner reaches the denied query, rejects without publishing a root, and succeeds after the fault is removed. The tests also check cold undo after migration, staging, reorganization and reindex, and verify that malformed activation arguments do not create a directory or upgrade an existing database.

## Authenticated staged imports

The updated `staged_fork_bench` measures v2 by default and v3 with `--authenticated`. Each block creates 128 outputs. The selected chain has 32 blocks in the adjacent, burst and alternating cases, and 127 blocks in the budget case. Both modes independently compare the final selected ledger, arrival order and accepted deltas against ordinary reference acceptance. These counts exclude fixture construction, subsequent undo checks and winning reorganization.

| Workload | Blocks | V2 staged coin + history reads | V2 staged undo reads | V3 staged tree-node reads | V2 / v3 commits |
| --- | ---: | ---: | ---: | ---: | ---: |
| Adjacent | 32 | 33,056 | 80 | 31,233 | 2 / 2 |
| Burst churn | 64 | 115,648 | 352 | 80,538 | 8 / 8 |
| Alternating | 64 | 400,480 | 3,040 | 57,802 | 64 / 64 |
| Budget fallback | 2 | 33,155 | 255 | 522 | 2 / 1 |

All v3 cases had zero selected coin, historical ID and cold undo queries. Tree-node counts include validation, path-copy publication, deduplication and independent rereads. Each point lookup can require several authenticated node reads, so these are SQL statement counts, not equivalent units of CPU or disk work. In the adjacent and burst cases v3 staging used more tree-node reads than v3 ordinary import (28,901 and 57,802 respectively), but reduced commits from 32 and 64 to 2 and 8. Alternation offered no contiguous batch. V2 declined the budget case and used ordinary acceptance twice; v3 accepted both candidates in one batch. The data do not imply that batching always improves latency or memory use.

Raw measurements: [authenticated-staged-forks-2026-12-03.csv](benchmarks/authenticated-staged-forks-2026-12-03.csv). GCC 13.3 Release, OpenSSL 3.5.10 and SQLite 3.54.1 on WSL; counts are statement executions and timings are one local run. The benchmark's maximum reads per call includes coin, history and tree-node reads, with undo queries counted separately.

The authenticated staging regressions deny both selected tables and cold undo reads during a signed batch with an existing side parent. They also check invalid tails before writes, a failed final root insert, an interrupted independent postwrite reread, root substitution and damage to a first-parent coin leaf after the final root insert, unexpected selected-table mutations, commit veto, failed WAL acknowledgement and allocation denial after acknowledgement. A wide fork rejected by v2's staging budget is accepted from the same side parent after v3 activation and verified on reopen. GCC Release and Clang 18.1.3 Debug ASan/UBSan (leak detection enabled) passed all nine focused suites, including staged sync, in 26.00 and 73.98 seconds respectively; no test timeouts changed.

## Limits and follow-up

The default policy keeps every accepted root and its reachable nodes. Path sharing controls growth but still adds storage. Schema v7 can omit materialized historical trees while retaining every root commitment. Migration is a potentially large transaction, and each unanchored version-3 reopen fully validates canonical history. Root authority uses a private file-backed workspace. Selected state and retained metadata remain resident unless their separate optional disk modes are enabled. Those modes still rebuild and check their indexes at startup. The integrated lazy undo provider keeps only checked metadata for accepted undo records and acquires one owned, independently verified delta at a time from the same pinned connection. Ordinary and staged authenticated losing imports use the parent tree directly. Selected-chain changes still process the exact suffix to independently materialize the selected tables and policy. This cost grows with the actual reorganization. The standalone independent replay used for verify and reindex retains its validated deltas during that operation.

Selected-root restoration replaces the second undo pass with a complete authenticated tree walk; the ordered history scan and complete selected-state comparison remain. A fixed live UTXO set does not bound the historical transaction-ID set. The extra tree queries are not equivalent to undo queries in bytes or cost, and the finite comparison does not establish a general startup speedup. Pruning reachable nodes without a separately verified reconstruction scheme would invalidate accepted parent roots. The bulk tree update already avoids persisting intermediate versions; manual collection removes unreachable rows without discarding accepted history. Reindex rebuilds derived tables from the canonical bodies without trusting existing roots. A production pruning design must retain the ability to validate old parents and recover from arbitrary valid reorganizations, or explicitly define and test a different archival mode.

The staged batch retains its existing 16-block, canonical-body byte and work-item limits. In v2 the item budget also covers historical disconnect/connect paths and their deltas. In v3 the budget covers only the candidates and their validation headers, because those historical paths are not reconstructed. Every cached first-touch key is a candidate input, output or transaction ID, so the forward overlay has no divergence-dependent memory growth. Tree lookup and path-copy work remains bounded by tree key width and candidate size; a staging call still has no wall-time guarantee.

Authenticated reads detect damage to referenced nodes, not corruption in unrelated, unread subtrees. In version 3 a losing fork does not touch unrelated rows of the redundant selected materialization; damage there can surface on later selected-state use, reorganization, startup, or verification rather than every losing import. This replaces the old losing-import integrity walk with direct authenticated parent state; it does not establish physical media integrity or protect against arbitrary modification of all local canonical history and consensus-valid replacement blocks. Roots are derived locally from validated history, never trusted merely because a database row or peer supplied one.

The format is not ready to become the production default without larger and longer-lived workloads, independent review, migration recovery and resource-budget work, and evidence that the selected materialization and startup costs are acceptable. No consensus fork-depth limit is introduced.
