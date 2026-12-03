# Persistent fork validation

A direct extension already read coins in the transaction that would publish the block. A competing candidate used to reconstruct its entire parent over the in-memory ledger before opening the database transaction. A tied or losing block could therefore enter the block index even if a stored coin supplying that fork disagreed with the node's resident copy.

Core now checks the published tip inside `BEGIN IMMEDIATE` and gives the sparse overlay a read-only view of that selected state. Undo and forward transitions read the original value on first touch. The validator reads untouched outpoints and transaction identifiers through the same view. Each SQL result, including absence, must agree with the resident ledger. The standalone `Chain` still accepts its in-memory view. The previous research record gives the transition rules for same-outpoint replacements and historical identifiers. [Sparse fork reconstruction](sparse-branches-2026-12-02.md).

SQLite records the candidate body and undo once. A winning branch applies its disconnections and connections and updates the tip. A tied or losing branch leaves the selected tables alone. Pending preparation can read provisional changes through the owning connection while other connections still see the old tip. For a winner, the independent comparison uses the prepared overlay's changes plus the original resident ledger for untouched keys. Reusing the SQL parent here would cross its lifetime and could compare a changed row to itself. The callback must finish successfully before commit. Reopen rules for ambiguous commits and failed cleanup also apply to forks. [SQLite transactions](https://www.sqlite.org/lang_transaction.html) · [SQLite isolation](https://www.sqlite.org/isolation.html).

We considered materializing the competing parent in the database under a savepoint. That would write speculative UTXOs during each reconstruction and require undoing those writes before recording a losing branch. The selected-base overlay uses indexed reads and keeps speculative changes in memory. It still needs the resident ledger for comparison and publication. A process may hold the writer across signature checks and mempool preparation. [SQLite savepoints](https://www.sqlite.org/lang_savepoint.html).

## Repeated fork lookups

Run `branch_tests --fork-reads` from a configured build directory. The fixture makes eight common coinbase blocks with either one or 128 outputs each. Two equal-work suffixes then diverge. SQLite statement tracing counts executions of the parameterized base coin and historical-ID lookups on the normal block-acceptance path. The last block in the competing suffix ties the active tip. One further block wins.

| Suffix depth | Common outputs | Coin / ID reads across the losing and tied imports | Coin / ID reads for the winner |
| ---: | ---: | ---: | ---: |
| 8 | 8 and 1,024 | 100 / 108 | 18 / 19 |
| 32 | 8 and 1,024 | 1,552 / 1,584 | 66 / 67 |

Increasing unrelated UTXOs left both counts unchanged. Increasing depth from 8 to 32 increased coin lookups across the losing and tied imports by a factor of 15.52. Each import starts at the selected tip. With constant-size deltas, reconstructing each successive parent can take quadratic total work over a competing segment. The fixture has no ordinary payments, and the counters exclude table writes, cache misses, disk latency and signature cost. Bounded reuse of prior fork work and removal of the full resident mirror remain open.

## Point-query preparation

The persistent coin view reuses the two prepared point-query statements for the lifetime of one pinned view. Each call binds its own key, reads to completion and checks the returned identity and checksum where applicable. During block acceptance the existing mirror compares each result, including absence, with the resident ledger. Reset and clear the bindings after success; finalize the statement after any failure. The parent view releases its statements before applying changes, and the prospective selected view releases its statements before commit. The view retains neither statements nor query results across transactions. See SQLite's [reset](https://www.sqlite.org/c3ref/reset.html) and [clear bindings](https://www.sqlite.org/c3ref/clear_bindings.html) interfaces.

The same depth fixture now counts first executions of fresh point statements using `SQLITE_STMTSTATUS_RUN`, and SQLite automatic recompilations using `SQLITE_STMTSTATUS_REPREPARE`. The old implementation prepared a new statement for every point lookup. The read counts above are unchanged.

| Workload | Coin / ID reads | Fresh coin / ID statements | Automatic recompilations |
| --- | ---: | ---: | ---: |
| 8 adjacent losing or tied blocks | 100 / 108 | 8 / 8 | 0 |
| 32 adjacent losing or tied blocks | 1,552 / 1,584 | 32 / 32 | 0 |
| Winner after the 32-block tie | 66 / 67 | 1 / 1 | 0 |
| Two alternating 16-block branches | 784 / 816 | 32 / 32 | 0 |

These are GCC Release measurements with OpenSSL 3.5.10 and SQLite 3.54.1. In the alternating workload, each import reads 17 to 32 coins and 18 to 33 historical IDs, while creating one statement of each kind. The test closes and reopens the store halfway through the sequence, checks the selected ledger and accepted block order, and accepts a final winner. The observed peak for the two point statements combined was 7,792 bytes (`SQLITE_STMTSTATUS_MEMUSED`); no point statement remained between imports. This is an estimate of statement memory, excluding SQLite page caches, other allocations and process RSS. The pre-change executable fails the new statement-count bound.

The regression also interrupts later executions of reused coin and history statements before any candidate write, damages a previously checked but otherwise untouched active-prefix coin checksum, checks retry after repair, and checks both outcomes of a failed losing-block commit acknowledgement. A signed-payment fixture ties and wins after these failures. The existing winner, allocation-failure and persistent-policy tests continue to exercise the independent durable path.

This change bounds fresh point-statement creation per view and reduces repeated SQL compilation in the measured workload. SQLite may still recompile a statement if schema or query-plan dependencies change. All indexed point reads and all fork transitions still run, so cumulative reconstruction and peak overlay memory retain their existing bounds. It does not resolve [#54](https://github.com/cupidthecat/cupidcoin/issues/54) or establish physical storage integrity beyond the existing independent checks. The cross-transaction overlay experiment in draft PR #74 remains separate.
