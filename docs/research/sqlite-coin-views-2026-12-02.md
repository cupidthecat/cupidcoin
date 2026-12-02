# Scoped persistent coin reads

Recorded: December 2, 2026. Decision for [issue #24](https://github.com/cupidthecat/cupidcoin/issues/24), following the owning `CoinView` interface. The audited starting source is `e1b4b1fd944b10b139ca3151abe3a41e3af2d07d`; execution results belong in the revision-specific validation record.

This record preserves the scope of that milestone. Later changes moved pending preparation before commit in [PR #31](https://github.com/cupidthecat/cupidcoin/pull/31), removed the [mining-template ledger copy](mining-coin-view-2026-12-02.md), added [active-tip validation inside the write owner](persistent-tip-2026-12-02.md), and removed the full copy from [resident branch reconstruction](sparse-branches-2026-12-02.md). SQL-owned branch reconstruction and bounded startup comparison remain open.

## Decision and scope

Use a synchronous `Chainstate::with_coin_view(expected_tip, callback)` operation on the existing SQLite connection. Begin a read transaction and establish its snapshot by reading the persisted selected tip before invoking the callback. Reject a different tip. The view returns owned coin values, historical-ID membership and complete coin/history emptiness through indexed queries. Validate each retrieved coin's storage type, encoded length, checksum and canonical contents.

The callback must not retain the view reference, mutate or destroy the store, start a nested view, use the store concurrently, or perform unrelated blocking work. Returned `Coin` values may outlive the callback. The API offers no independently owned snapshot handle. Finish all statements and close the read transaction before returning or propagating a callback failure.

Route `Node::submit` through this operation and obtain the fee before changing pending transactions or their file. Keep block acceptance, fork reconstruction and startup checks on their existing paths. Keep `filter_pending` on the resident ledger for this step: its `accept_block` caller currently runs after durable block publication. Adding fallible database reads there would require explicit handling of a saved block with pending state that has not yet been refreshed.

## Why the snapshot must be explicit

SQLite's [isolation documentation](https://www.sqlite.org/isolation.html) explains that a WAL reader retains one database snapshot while other connections commit changes. `BEGIN` followed by the tip read establishes that snapshot before the validator reads its inputs. Separate point queries outside a transaction could observe different committed states. Operations on the same connection are not isolated from one another, so nested views and same-store mutations need explicit rejection.

The view is logically immutable. It must not use the SQLite URI [`immutable=1`](https://www.sqlite.org/uri.html) option, which asserts that the underlying file cannot change and disables locking and change detection. CupidCoin's database changes during normal operation.

A second read connection is unnecessary for the current synchronous node. It would add a connection, pager cache and file-lifetime contract without removing the need for an expected-tip check. A returned snapshot object would also make it easier for an idle caller to retain an old WAL reader. SQLite documents [checkpoint starvation from long-lived readers](https://www.sqlite.org/wal.html#avoiding_excessively_large_wal_files). A callback gives the operation a clear release point; it does not impose a wall-clock deadline on a misbehaving callback or prove a global WAL-size bound.

## Failure classification and cleanup

An absent coin is an authoritative query result. SQL failures and malformed stored coin fields raise `CoinViewError`; they must not become absent inputs or invalid-payment rejection. Translate errors at the storage/read boundary, not around the whole callback. Otherwise a legitimate consensus `Error` could be misclassified as a database failure. Preserve `std::bad_alloc` and caller exceptions.

Reject a reentrant commit before entering the write path's catch that marks ambiguous writes unusable. A forbidden operation that never started a write must not itself poison a healthy store. Every successful or exceptional callback exit must establish that its read transaction is closed. SQLite's [transaction documentation](https://www.sqlite.org/lang_transaction.html) states that reset/finalize ends statement cursors and that some errors may automatically roll back a transaction. Check `sqlite3_get_autocommit` and `sqlite3_txn_state` rather than assuming which cleanup occurred. Require the original snapshot to remain active before each query and before a normal return, including when a callback catches a read error itself. If cleanup cannot establish a closed transaction, mark the store unusable until reopen; retain an original callback exception if one already exists.

This interface does not authenticate attacker-controlled local storage. Point reads cannot detect every unrelated missing or extra database row. The existing full startup comparison remains necessary under the current cache design.

## Boundary for removing the resident ledger

At the audited revision, `Chain::add_persistent` reconstructs a side-parent ledger before the persistence callback. `Chainstate::commit` starts `BEGIN IMMEDIATE` only inside that callback. Replacing map lookups with SQL while leaving those ownership boundaries intact would validate against the wrong branch or an unpinned state.

A later migration needs an outer write transaction before candidate-branch validation. One conservative design applies disconnect/connect changes within a savepoint to expose the candidate parent's state, validates through the coin view, then always rolls that speculative state back before applying today's selected-state update logic. This avoids applying a winning branch twice. Keeping a winning speculative state would require a different commit path and separate tests. SQLite's [savepoint documentation](https://www.sqlite.org/lang_savepoint.html) distinguishes releasing an inner savepoint from committing the outer transaction. Memory publication must still be prepared in advance and occur only after the durable outer commit.

Startup currently compares a complete stored ledger with one reconstructed from the accepted active deltas. Removing those maps must preserve detection of unrelated missing and extra coins/history, using a bounded disk-backed reconstruction and complete comparison. The current [`temp_store=MEMORY`](https://www.sqlite.org/pragma.html#pragma_temp_store) setting cannot be treated as disk-backed scratch space. SQLite's pager cache setting is not a cap on all application memory; `quick_check` still scans database rows. The startup integrity policy, scratch storage lifecycle and crash cleanup need their own implementation and measurements.

Mining-template copies, balance and payment enumeration, verification/reindex reference state, retained headers and undo records, and deep-reorganization transaction candidates remain additional work. This decision creates one usable persistent-read boundary without claiming bounded total memory or startup time independent of history.

## Required evidence

Tests must validate real signed transactions and chained block spends against independently specified deltas. A separate WAL writer must change rows between reads while one callback continues to see its original snapshot; the next callback must see the new state. Verify wrong-tip rejection, owned values after the callback, history-only nonempty state, malformed rows, actual SQLite read failures, and preservation of consensus/caller exception types.

Use a checkpoint probe after success and failure to show that the reader was released. Test nested views and forbidden commits, failed submission preserving pending state and its file, successful retry when the store remains usable, and existing storage/reorganization regressions. These are finite implementation checks, separate from independent consensus review and sustained deployment testing.
