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
