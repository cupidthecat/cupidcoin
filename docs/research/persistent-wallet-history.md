# Persistent public wallet history

The selected chain remains the authority for confirmed transactions and UTXOs.
The optional history index lives in a separate private file,
`wallet-history.sqlite`, under the Node's existing data directory. The file
contains public chain activity for all owners. It stores neither wallet roots
nor issued-address lists, passphrases, or wallet grouping information. A cache
failure must not change which blocks the Node accepts or which outputs it can
spend. There is no chainstate schema change, wallet migration, or history
lookup in consensus validation.

## Source and representation

The index uses the same selected-block and undo-data scanner as direct
`watch_history`. A block body is read through `Node::block`, which checks
the stored canonical body against the digest retained in the loaded chain
index. The loaded undo identifies inputs that spent outputs from earlier
blocks; earlier regular transactions in the same body resolve same-block
spends. Each row represents the gross amount received and spent by one public
owner in one transaction. A transaction touching several requested owners is
reported once, with the gross amounts added across those owners.

The index assumes the Node has a valid selected chain. Opening the cache
checks its complete selected history against that source; it is not an
independent consensus or signature audit of the authoritative chainstate.
If the Node's entire database may have been maliciously rewritten, use
the existing full-chain verification and reindex procedures before trusting
its history.

The database has three strict tables and a full owner/height/transaction
position index. One metadata row binds the cache to the genesis ID, a digest
of the consensus parameters, the selected tip and its height. Each non-genesis
selected height has one block row, even if the block has no matching wallet
activity. The event primary key is (height, transaction position, owner).
The secondary index supports owner-range lookups. A per-block digest covers
the following canonical byte sequence:

1. Height (8-byte little endian) and block ID (48 bytes).
2. Every event in ascending transaction-position and owner order:
   position (4-byte little endian), owner (48 bytes), transaction ID (48
   bytes), coinbase flag (one byte), received and spent amounts (8-byte
   little endian integers each).

The digest uses the domain `CupidCoin/wallet-history-block/v1`. The fixed
record widths bind the row order and cardinality, including an empty row set.
The on-disk digest is never treated as its own proof. On initial open, the
expected digest for every retained height is independently computed from
the verified selected source. The stored block identity, digest and all
event rows must match. Recomputing a digest after deleting or altering rows
cannot make them valid.

The application and schema versions, exact table and index definitions,
network and consensus parameter binding, genesis, contiguous height coverage, tip and referential integrity
are checked. SQLite's full
[integrity check](https://www.sqlite.org/pragma.html#pragma_integrity_check)
checks the table and secondary-index structures; foreign-key checks separately
reject orphan events. The full source comparison detects logically missing
or changed rows even when SQLite itself considers the database consistent.

## Publication, refresh and interruption

The Node and history index are used on the same serialized owner thread.
The constructor initializes an empty, recognized database if necessary.
Refresh begins a SQLite write transaction, verifies the common prefix
and deletes the suffix no longer selected. It derives and inserts the
replacement blocks and publishes the tip metadata in that same transaction.
For an extension, the retained prefix is the entire previous history.
For a reorganization, the first differing block ID determines the end
of that prefix. An old valid cache restored from a backup is simply a
stale prefix and is extended from the current selected chain.

The implementation uses DELETE rollback journaling and
[`synchronous=EXTRA`](https://www.sqlite.org/pragma.html#pragma_synchronous).
SQLite's [atomic commit protocol](https://www.sqlite.org/atomiccommit.html)
and EXTRA's directory synchronization provide the transaction boundary on
supported local Linux filesystems. A process interrupted before commit can
leave a rollback journal; SQLite recovers the last committed generation
on the next open. A successful commit publishes one complete generation,
not partially inserted heights. An error, including uncertain commit
acknowledgement, invalidates the current index instance. Reopen against
the authoritative Node to determine the result. Progress callbacks may
throw to cancel; their messages do not establish durable coverage.

After commit, the index starts a separate read transaction, reads metadata
to establish a snapshot and checks its integrity again. It recomputes each
block's event digest from the pinned rows and checks the ordered block IDs
and digests against the commitment prepared before commit. This detects
changes made between commit and read-snapshot acquisition. A successfully
pinned read transaction prevents ordinary SQLite writers from committing
changes to this rollback-journal database while that snapshot is held.
See SQLite's
[transaction](https://www.sqlite.org/lang_transaction.html) and
[isolation](https://www.sqlite.org/isolation.html) documentation. Queries
check that the transaction is still a read snapshot and that the Node's
selected tip and any caller-supplied expected tip agree. History pages
read block IDs and events from the same snapshot. A tip change requires
refresh. Callers must start a new scan for the new tip.

The running index retains one SHA3-384 commitment to the verified sequence
of block IDs and event digests, bound to the genesis and consensus
parameters. When the cached tip, height and sequence still match, refresh
can check the retained event rows against their verified digests without
rereading those block bodies. A mismatch sends the retained prefix back to
the canonical source for verification. Reopening also verifies every
selected source block because the commitment lives only in memory.
Verification keeps one block's events at a time. Refresh still scans the
retained cache and performs full integrity checks.

The database and rollback journal must be private, regular files owned by
the effective UID, without additional hard links. Unexpected WAL files and
unrecognized schema or parameter bindings are rejected. The open database's
file identity is checked before queries and publication; replacing its name
requires reopening. Ordinary SQLite
transactions and offline alterations of the cache are covered by the
verification design. It does not defend against an active process with
the same UID bypassing SQLite locks to rewrite database pages, replacing
the Node's source, or modifying the running process. Native Linux filesystem
locking and synchronization are assumed. As with the existing chainstate,
filesystem or device failures that violate those assumptions require recovery
from the authoritative source.

An explicit `HistoryIndexMode::rebuild` can repair logical corruption
inside a recognized, correctly bound schema by replacing the entire derived
history in one transaction. Missing metadata, unknown schema, or physical
corruption that prevents a safe rebuild requires closing the Node and
index, preserving any files needed for diagnosis, and discarding the history
cache and its journal separately from chainstate. Do not remove or overwrite
an unrelated file identified by the reserved cache filename.

## Reusable APIs and limits

`WalletHistoryIndex(node)` opens a verified current snapshot.
`refresh(progress)` returns the tip and height, retained and removed block
counts, and number of source bodies read. `history(owners, first, count,
expected_tip)` and its cursor overload use the same 1–256-owner and
16-block page limits as direct history queries. Results preserve transaction
order, confirmations and separate gross amounts. `first_receipts(owners,
expected_tip)` performs one indexed lookup per owner and returns an optional
first confirmed receipt height, including owners with no remaining UTXOs.

`TestHdWallet::scan_recovery_indexed` derives the requested receive and
change ranges from an authenticated vault snapshot in bounded owner pages.
It uses the history index for first receipts and the existing checked
selected UTXO API for balances and maturity. The original direct scan remains
available. No private wallet data or newly derived owners are written to the
index. The explicit test-network parameter must match both the Node and
vault envelope. Private-test suspended backups can be scanned without
clearing their authenticated suspension flag. A wallet with more than 256 issued owners scans several bounded pages
without rereading all block bodies for each page.

The index covers confirmed selected-chain history only. Pending activity
and outputs on disconnected branches are outside its result. A missing
receipt establishes no confirmed receipt in the verified source at that
tip; it cannot prove that an address was never issued. Neither a first
receipt nor an unused gap establishes safe issuance bounds. Recovery
continues to report explicitly requested ranges and observed indices,
leaves vault counters unchanged, and requires independent authorization
and issuance records to advance them.

The direct CLI commands `history-indexed`, `watch-history-indexed` and
`hd-recovery-scan-indexed` opt in to the index on either test profile. They
require exclusive access to the Node directory, preserve the original
history/recovery output and cursor semantics, and do not change the existing
direct or RPC paths. Each CLI invocation creates a new index instance and
therefore reads the entire selected source once, even when the cache already
exists. A small history page may be cheaper to obtain through the direct
command; indexed recovery can avoid reading that source once per owner page.

A checked body omission stops an indexed refresh at the missing block ID
and rolls back any tentative index updates. The prior durable checkpoint
stays intact. A direct or indexed scan of a vault restored from an older
backup also stops at an omission without a recovery summary or a change
to the vault's issuance counters. Restore the bodies and rescan before
using the recovery result.

Index construction and refresh use a fixed-size verification commitment,
bounded working records per block, and SQLite's database pages.
The index grows with confirmed public owner activity. Query storage is
bounded by owner and block-page limits. This first implementation does
not include a background indexer, an automatic RPC refresh,
or an authoritative chainstate migration. It does not persist wallet
derivation counters, select coins, or authorize signatures. The checked
UTXO query can still scan resident ledger rows; further optimization must
preserve its independent completeness checks.

## Refresh allocation check

We opened two copies of the same signed regtest fixture at height 3,000
and measured ordinary C++ allocations of at least 32 KiB, starting after
the Node opened. The previous index retained 384 KiB in that size class
and peaked at 960 KiB on warm refresh. The streaming index made no
allocations in that size class on construction or across five warm
refreshes. Both builds read 3,000 source blocks on construction and zero
on warm refresh, and wrote byte-identical history databases. The
measurement covers this allocation size class in the fixture. SQLite,
OpenSSL, and whole-process memory are outside its scope.
