# Persistent validation of active-tip blocks

Recorded: December 2, 2026. [Issue #34](https://github.com/cupidthecat/cupidcoin/issues/34) moves direct extensions of the selected chain into an owned SQLite write transaction. It continues the storage work in [#3](https://github.com/cupidthecat/cupidcoin/issues/3). Consensus rules, canonical encodings, schema version and branch-selection rules are unchanged.

This record preserves that milestone. Later [sparse branch reconstruction](sparse-branches-2026-12-02.md) removes its side-branch ledger copy while retaining resident lookups and the same side-branch persistence sequence. SQL-owned branch reconstruction and bounded startup remain separate work.

## Why the coordinator owns validation

Transaction submission and mining already read scoped persistent coin views. Block acceptance still validated against the resident ledger before opening its write transaction. A public persistence method also accepted a prepared `ChainUpdate`, so ownership of validation, stored state and publication depended on each caller assembling that sequence correctly.

`Chainstate::accept_block` now accepts a block and a Chain, compares the complete canonical consensus-parameter encoding, and chooses the persistence path. Matching a genesis hash alone is insufficient: maturity, retarget and other settings can differ while the two chains share that hash and their selected tip. The former raw update method is private. Chainstate alone can supply a persistent parent to Chain's private active-tip entry; the shared Chain implementation still performs validation, preparation and publication.

Known identifiers keep the canonical-body digest check and return without invoking policy or opening a write transaction. Unknown parents are rejected through the existing validation path. Side branches retain materialized reconstruction and their existing persistence sequence. This change does not claim that those branches already validate through SQLite views.

## One owner and two immutable views

A new active-tip block acquires `BEGIN IMMEDIATE` before any parent coin or transaction-history lookup. SQLite documents that this begins the write transaction immediately and can return `SQLITE_BUSY` if another writer is active. The coordinator checks the persisted selected tip inside that transaction. Each lookup requires the same connection to remain in `SQLITE_TXN_WRITE` with autocommit disabled; the separate read-view API continues to require `SQLITE_TXN_READ`.

This holds the writer through signature validation and pending-state preparation. Other connections can keep reading committed WAL snapshots, but another writer must wait or fail. The node already serializes its compound operations; the change establishes state ownership rather than parallel validation or a measured speed improvement.

The parent view returns owned SQL values and compares every requested coin, absence, transaction identifier and emptiness result with the retained ledger. A disagreement latches the store unavailable before constructing the exception. The ledger never supplies a replacement for a missing or different SQL result. This is a check of requested state, not a new scan of every unrelated row. Complete cache restoration and explicit verification retain their existing consistency checks.

The ordinary block validator uses its sparse overlay for ordered transactions. A payment may spend an earlier regular output in the same block; an intermediate output created and consumed there appears in neither final coin map. Its transaction identifier remains in history. Current-block coinbase outputs remain unavailable to regular transactions, including when a test configures zero maturity. No second validator or alternate signature path is introduced.

After validation, Chain prepares map nodes, index capacity, the body encoding and publication state. The coordinator checks the touched ledger delta against the resident mirror, invalidates parent-phase queries, and applies the net SQL changes once. The selected-state view has its own phase guard. It sees the completed SQL changes and compares lookups with Chain's already prepared prospective state. Node uses this view to prepare pending transactions before commit.

Statements are local to each query and finish before control returns. No live cursor crosses SQL mutation, and no view or borrowed update escapes its synchronous callback. SQLite permits reads on a connection to see its completed changes; its documentation warns that results are undefined when a running SELECT is interleaved with relevant mutations on that connection. The phase and statement lifetimes avoid that pattern. Callbacks may read owning block bodies, but must not mutate Chain, begin another state-changing or coin-view operation, or retain borrowed references.

## Acknowledgement and recovery

The write owner records whether COMMIT has been attempted separately from whether it has been acknowledged. After a successful COMMIT and an allocation-free idle-state check, Chain publishes its prepared state and Node moves its prepared pending state without further allocation. The separate mempool file is still written afterward; its failure cannot undo an acknowledged block. A known-block retry remains a no-op and does not promise to rewrite that file.

An error returned by COMMIT does not prove that the old state survived. SQLite's WAL callback runs after the transaction has committed and released its write lock, and a callback error can propagate to the caller even though the commit occurred. Retrying publication from the error code would therefore risk disagreement between SQL and the resident chain. Every failed commit acknowledgement latches the store unavailable and withholds live publication. Reopening recovers SQLite's actual durable outcome before loading pending transactions.

The following rules describe the direct-extension write owner. Side-branch persistence retains its earlier conservative rule: any persistence exception requires reopening.

| Failure boundary | Required behavior |
| --- | --- |
| Parameter mismatch or a nested operation | Reject before acquiring another owner; a healthy outer operation remains usable. |
| Busy writer acquisition while the connection is idle | Preserve the other writer and allow a later retry. |
| Ordinary validation, callback, allocation or SQL error before COMMIT | Preserve the exception, roll back the owned transaction and verify idle state. A confirmed clean rollback permits retry. |
| A later phase check observes lost WRITE ownership | Latch unavailable. Catching an earlier lookup failure cannot authorize continuation in an implicit replacement transaction. |
| Proven SQL/mirror disagreement or wrong selected tip | Latch unavailable; repairing a row in place does not clear that decision. |
| Unexpected preexisting transaction | Do not adopt or roll back an unowned transaction; require reopening. |
| Failed cleanup or failed COMMIT acknowledgement | Require reopening, even if a later test manually ends the transaction. |

Malformed or unreadable coin data still fails as an operational lookup error. It does not become evidence that a peer supplied an invalid transaction. A propagated precommit error and a later attempt to continue after lost ownership are distinct cases: the former can reach clean rollback directly, while the latter fails closed. The API does not expose a raw SQLite connection or support arbitrary callback SQL mutation.

## Validation scope and remaining storage work

The regression suite uses manually specified expected coins, transaction identifiers, net undo and durable bytes for a block with two chained signed payments. Other cases target the actual SQL read/write phases, competing writers, parameter mismatch, known-body handling, parent and selected-state disagreement, reached pager failures, allocation failure, cleanup refusal and both durable outcomes behind a failed commit response. A postcommit ordinary C++ allocation guard checks prepared Chain and pending-state publication separately from later file writing; it excludes aligned allocation forms and SQLite/OpenSSL C allocators. The [validation record](../validation.md#persistent-active-tip-validation-december-2-2026) records 516 checks in the new acceptance suite and all 16 combined suites passing under GCC and Clang sanitizers, with source pins, smoke results and coverage limits.

Fault injection captures the test connection through SQLite's extension mechanism; production gains no accessor or activation hook. A deliberately injected constraint rollback tests refusal to continue with a still-live selected view after its owner has ended. It does not establish support for callback database mutation. Private parent-view phase rejection, defensive no-callback cleanup and the private prepared-body span/checksum guard are reviewed in source: supported public APIs cannot reach those guards with a fabricated update. Tests never dereference an expired view to simulate retention.

The resident ledger, transaction-ID history, header index and undo metadata remain. Ordinary startup still scans and checks the validation cache. Side-branch reconstruction still copies ledger state. Before removing the resident ledger, the project needs bounded persistent branch reconstruction, wallet coin enumeration and selection, complete disk-backed startup checks, recovery-tool integration and a pruning design. These are outstanding production requirements; this step does not establish constant total memory, bounded startup time or a production-ready database.

## Primary references

- SQLite, [Transaction](https://www.sqlite.org/lang_transaction.html): explicit ownership, `BEGIN IMMEDIATE`, statement lifetimes, automatic rollback and error handling.
- SQLite, [Isolation in SQLite](https://www.sqlite.org/isolation.html): visibility within one connection, concurrent reader snapshots and interleaved-query limitations.
- SQLite, [Determine the transaction state of a database](https://www.sqlite.org/c3ref/txn_state.html) and [Test for auto-commit mode](https://www.sqlite.org/c3ref/get_autocommit.html): connection-state checks used by the guards.
- SQLite, [Write-Ahead Log Commit Hook](https://www.sqlite.org/c3ref/wal_hook.html): callback timing after commit, error propagation and replacement of automatic checkpointing. Tests restore the default 1,000-page automatic-checkpoint policy afterward.
- SQLite, [Commit and Rollback Notification Callbacks](https://www.sqlite.org/c3ref/commit_hook.html): commit veto and callback restrictions. Test hooks do not issue SQL from those callbacks.
