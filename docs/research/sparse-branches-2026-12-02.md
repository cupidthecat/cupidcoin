# Sparse reconstruction of competing branches

Recorded: December 2, 2026. [Issue #38](https://github.com/cupidthecat/cupidcoin/issues/38) addresses a remaining full-ledger copy under the storage milestone [#3](https://github.com/cupidthecat/cupidcoin/issues/3). The inspected starting point is `20093571aadfc00bc4a21caa9475910c0afca92a`. This change preserves consensus, wire bytes, stored undo, the SQLite schema and the existing active-tip coordinator.

## The cost being removed

The previous `Chain::state_at` copied every selected UTXO and historical transaction identifier before disconnecting the selected suffix and connecting a candidate parent's suffix. Even a valid losing or tied branch incurred that copy. A winning branch then replaced the resident ledger with the reconstructed copy after persistence. Invalid headers already failed before reconstruction.

The new private `BranchState` keeps the selected resident ledger unchanged while it reconstructs the candidate parent. It records complete original and current values only for touched outpoints and original/current membership for touched transaction identifiers. Untouched lookups consult the resident base. Each returned coin is an owned value. This is a resident overlay; side-branch validation has not moved to SQL reads.

## Exact state transitions

Write a ledger as $(U,H)$, where $U$ maps outpoints to complete Coin values and $H$ is the set of accepted transaction identifiers on that history. A retained block delta is $(R,A,T)$: removed coins, surviving created coins, and introduced identifiers. Created outputs consumed later in the same block are absent from both coin maps, but their transaction identifiers remain in $T$.

Forward application first requires every entry of $R$ to equal the current coin, removes those entries, requires every key in $A$ to be absent, inserts $A$, and requires each member of $T$ to be absent before insertion. Its result is

$$U'=(U\setminus\operatorname{dom}(R))\cup A,\qquad H'=H\cup T.$$

Reverse application checks complete created-coin equality before removing $A$, requires restored keys from $R$ to be absent before insertion, and requires every identifier in $T$ to be present before removal. It produces

$$U'=(U\setminus\operatorname{dom}(A))\cup R,\qquad H'=H\setminus T.$$

The unions above describe checked map insertions. They are not permission to overwrite an existing coin. Operations retain the previous helper's order and preconditions even when a later operation cancels an earlier one.

For each touched key $x$, the overlay stores $(U_0(x),U_i(x))$, using absence as a distinct value. History stores the corresponding pair of membership booleans. Initially both values equal the unchanged selected base. Each checked operation updates only the current value. Induction over the tip-to-ancestor disconnects followed by ancestor-to-parent connects therefore gives the same logical parent as the checked materialized reconstruction. The candidate still uses the existing `validate_block_delta`; the proof obligation concerns the state supplied to that validator, not a new transaction-validity rule.

Coin equality includes amount, scheme, owner, creation height and coinbase status. Identical regular transactions can occur on competing histories at different heights. The same surviving outpoint then needs replacement even though its key is unchanged. Its transaction ID may disappear and reappear, leaving final history membership unchanged. A change cancels only when its complete original and final values agree.

Exact cardinalities start from the resident map/set sizes. Each presence transition uses checked increment or decrement. Equivalently,

$$|U_i|=|U_0|+\sum_x\left(\mathbf{1}_{U_i(x)\ne\varnothing}-\mathbf{1}_{U_0(x)\ne\varnothing}\right),$$

with the analogous expression for history. `empty()` requires both counts to be zero, including while reconstructing from genesis. The implementation maintains these counts incrementally; it does not scan unrelated entries. This construction relies on exact resident-base sizes and is not a cardinality interface for an arbitrary SQL view.

## Selection, persistence and publication

A losing or tied candidate exposes the unchanged selected view to policy. The production Chainstate path stores its accepted body on disk; Chain retains the header, body digest, work and per-block undo. Exact cumulative work and the current tie rule are unchanged. For a winning candidate, the new block delta is composed into the branch overlay before persistence.

Preparation compares every touched original value with the unchanged base, records iterators to required removals, and allocates separately owned nodes for final coin/history insertions. Original/final equality eliminates publication work for cancelled changes. A same-key metadata replacement records both removal and insertion. Entry, body, arrival order and active-index capacity are also prepared before the callback. The permanent per-block undo retains its own nodes throughout.

After acknowledged persistence, Chain installs its prepared entry, arrival order, active suffix and tip, then erases the established base iterators and transfers the prepared map/set nodes. No callback or allocation separates those publication steps. The C++ associative-container contract requires compatible nodes and equal allocators for transfer and permits merge exceptions only from the comparator. CupidCoin uses the same default allocators and comparisons over fixed arrays and integers. Source review and the actual postcommit allocation guards have distinct roles: the standard describes the contract, while the guards exercise the built implementation.

The synchronous `ChainUpdate` callback may inspect the Chain but must not mutate it or retain its views. Node prepares pending replacement against the prospective selected view, reads disconnected bodies in ancestor-to-tip order, and completes its allocations before durability. After acknowledgement it moves prepared pending state without allocation. The later pending-file write remains a separate failure boundary; a disconnected payment absent from the old file can require rebroadcast after recovery.

Side branches retain their existing SQL coordinator. It applies the ordered stored deltas, checks exact encoded values/checksums and row counts on deletion, and checks identifier membership on each change. Its conservative storage-failure policy is unchanged. The sparse publication patch does not replace SQL undo or add a second durable state representation. Direct active-tip extensions still use their owned write transaction and requested SQL/resident comparisons.

## Reference comparison and alternatives

Bitcoin Core's coin cache distinguishes modified entries from entries known absent in the parent. The pinned implementation explicitly handles spending, restoring and spending an entry during a reorganization: incorrectly discarding that entry can fail to propagate a removal. Its batch writer also rejects a child entry incorrectly marked fresh when an unspent parent entry exists. These are useful cancellation cases. CupidCoin's private overlay instead retains exact original/current values and separate historical-ID membership; it does not copy Bitcoin's flags or cache hierarchy.

The comparison inspected `CCoinsCacheEntry`, `FetchCoin`, `AddCoin`, `SpendCoin` and `BatchWrite` in Bitcoin Core 32.1 at `f0de87f040621468b956f01f526a43a010310501`. The source was retrieved through the GitHub contents API at the pinned commit, without execution. SHA-256 of the decoded files:

| Source | SHA-256 |
| --- | --- |
| `src/coins.cpp` | `bed8e14ab614c1f2042260c9612abe46a12d96470413fb25f1f7112a2c36a940` |
| `src/coins.h` | `d6ab4f5ca6a0f2882b03352c6c1ec5a795eb4b5a14b64af781974ed584bd9f8b` |

A stronger next step could reconstruct candidate state inside an outer SQLite write transaction and an inner savepoint. A losing branch would need `ROLLBACK TO` followed by `RELEASE` to restore selected state while still retaining its accepted block/undo outside that rollback. Releasing an inner savepoint is not a durable commit. This requires explicit reconstruction, parent and selected phases, checked cleanup, and lost-owner/commit-failure tests. It still needs a prepared resident patch while the resident mirror exists. It is a separate coordinator change.

TEMP tables alone do not establish bounded memory: this connection uses `temp_store=MEMORY`. An attached temporary database would need its own I/O, lifetime and recovery design. Savepoint journal/WAL growth can scale with changed pages, and a writer can remain held through signature validation. This research does not establish a measured advantage for that alternative.

## Resource and validation limits

Extra reconstruction state scales with distinct touched coins and identifiers plus the divergent path. Cancelled touched records remain until overlay destruction, even though they require no publication work. A deep fork can still touch most of the ledger. Lookups still depend on resident-container sizes, and there is no constant-time, total-memory or throughput claim. No arbitrary fork-depth consensus limit was introduced.

The resident ledger, transaction history, headers, undo and accepted-block index remain. Normal startup still streams historical bodies and reconstructs expected active state for complete comparison. Wallet balance/payment enumeration and pending restoration still depend on the resident ledger. Node's disconnected-payment list can grow with a deep reorganization. Bounded caches, persistent branch reads, pruning and long-history startup remain separate work.

Source `b0b0dbdec736a875610ef863219b57e6daa0c593` passed the first nine-suite focused gates under GCC 13.3 Release and Clang 18.1.3 Debug with ASan/UBSan and leak detection. The new suite reported 53,097 checks, including 175 Chain preparation allocation failures and 740 Node precommit failures. Independently specified signed-fork states accompany the materialized comparison using the shared validator. Actual SQLite commit-veto and postcommit WAL-error cases preserve their different old/new durable outcomes. Ordinary allocation denial armed by the actual WAL notification checks complete Chain and pending publication before later file serialization fails.

With the touched suffix fixed, the candidate-acceptance call and its observing callback used these ordinary C++ allocation counts in both configurations:

| Untouched coins | Untouched history IDs | Losing candidate | Tied candidate | Winning candidate |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 64 | 106 | 108 | 116 |
| 8,192 | 64 | 106 | 108 | 116 |
| 64 | 8,192 | 106 | 108 | 116 |

The table counts the untouched state at the common ancestor; the selected two-block suffix contributes its own identifiers. Fixture construction and complete reference copies are outside the counter. The touched suffix uses empty coinbases, so this guard isolates the unconditional resident copy; separate signed forks exercise coin removals and metadata replacement. The common allowance remains 2,048. The same test source linked to the preserved previous core library uses 234/236/239 allocations for the small profile, then exhausts that allowance on the 8,192-coin losing candidate and fails the regression assertion. The old control stops there; it does not reach the separate 8,192-history profile. An initial fixture compilation failed on mixed const pointer deduction; its output and hashes remain archived, and the corrected explicit const-pointer array precedes the actual control and first focused runs.

These are ordinary C++ allocation requests, excluding aligned allocation forms, C allocators, allocator overhead and process memory. They establish neither a total-memory bound nor throughput. The public API does not expose the intermediate empty parent during genesis reconstruction; that exact count transition is source-reviewed, while genesis forks and history-only selected views are exercised through public calls. The [validation record](../validation.md#sparse-branch-reconstruction-december-2-2026) identifies source revisions, complete commands, preserved evidence and integration results.

## Primary references

- Bitcoin Core 32.1, pinned [`coins.cpp`](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/coins.cpp) and [`coins.h`](https://github.com/bitcoin/bitcoin/blob/f0de87f040621468b956f01f526a43a010310501/src/coins.h). Existing MIT attribution remains in the repository; no upstream code was copied for this helper.
- C++ working draft, [associative-container requirements](https://eel.is/c++draft/associative.reqmts) and [node-handle overview](https://eel.is/c++draft/container.node.overview), read December 2, 2026. These describe allocator, ownership and exception contracts, not measured library performance.
- SQLite, [savepoints](https://www.sqlite.org/lang_savepoint.html), [isolation](https://www.sqlite.org/isolation.html), and [`temp_store`](https://www.sqlite.org/pragma.html#pragma_temp_store).
- The repository's [persistent acceptance decision](persistent-tip-2026-12-02.md) and [pending publication decision](mempool-publication-2026-12-02.md) state the existing caller and durability boundaries.
