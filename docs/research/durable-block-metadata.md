# Durable block metadata

`cupidcoin --datadir <directory> enable-block-metadata` explicitly upgrades an
existing, activated schema v3 chainstate to schema v4. Activate branch state
first with `enable-branch-state`. Opening or reindexing an older schema does
not upgrade it to v4. The command is idempotent on v4. Back up the complete
closed data directory before upgrading; binaries that only support v3 cannot
open v4.

The migration retains `blocks` unchanged, including the canonical body, body
checksum, arrival ordinal, cumulative work and undo. A separate
`block_metadata` table records the arrival ordinal, block ID, encoded 132-byte
header and 48-byte body checksum. Genesis is reconstructed from the consensus
parameters and has no row in either table. Each metadata record has a unique
ID and an arrival key referencing the corresponding block. The body checksum
and header are duplicated deliberately so the new metadata can be compared
with complete canonical history. Neither a missing body nor a missing
metadata record represents intentional absence in this format.

The migration follows ordinary unanchored v3 startup, which independently
validates every accepted branch and compares the selected state. In one SQLite
write transaction it checks the validated history, selected state and root
mapping; adds and reads back metadata records in arrival order; checks the
new schema and history correspondence; and publishes schema version 4. No
body, undo, root or selected-state row is removed or rewritten. Recovery after
interruption sees either the original schema or the complete upgraded schema.

Subsequent single-block and staged losing-branch acceptance write and check
both records before the existing chainstate commit. Normal startup, anchored
startup, reindex, full verification and branch garbage collection retain their
previous validation requirements and additionally compare metadata to the
retained canonical records. Anchored startup still reads the body header and
undo framing for its authenticated prefix. Body reads compare the canonical
bytes with the loaded independent body commitment and the corresponding
metadata record. Missing, malformed, extra and mismatched metadata records
are errors; reindex does not silently repair them. The existing reindex
mechanism still repairs derived state when the canonical records and metadata
are intact.

Version 4 adds a durable representation of header identity separate from
large body bytes. A future format for intentional absence can use that
separation. Version 4 requires complete history, including inactive branches.
Migration and ordinary unanchored restart still scale with retained history.
The extra checks and records carry their own cost.

## Validation

The storage tests compare every block, undo record, root commitment and
arrival across migration. They exercise a staged branch, a winning
reorganization that returns a signed payment to pending, stale restart
anchors, and reindex and collection on v4. Corruption cases cover missing or
extra rows, wrong identities, mismatched checksums and malformed schema.

The migration fault tests inject a full disk, a failed WAL sync and a process
exit during WAL sync. Reopen must find one complete schema with the same
restart commitment and verify the full history. Migration must then succeed
on retry. These cases exercise SQLite's transaction boundary with the node's
configured WAL and full synchronization. [SQLite WAL](https://www.sqlite.org/wal.html)

## Separate storage in schema v5

`cupidcoin --datadir <directory> separate-block-bodies` explicitly upgrades
an existing v4 directory. Stop the node and make a complete backup first.
Older binaries cannot open schema v5. The upgrade verifies all accepted
history, copies bodies into `block_bodies`, removes the inline body column,
and checks the resulting history before committing. The blocks, metadata,
and body records stay in one SQLite database. The migration rewrites the
affected table and can use substantial transient database and WAL space.
[SQLite ALTER TABLE](https://www.sqlite.org/lang_altertable.html#alter_table_drop_column) · [SQLite WAL](https://www.sqlite.org/wal.html)

Each accepted non-genesis arrival has exactly one body record. It holds
either the bounded canonical body or an explicit omission checksum. The
checksum is the tagged SHA3-384 hash of the little-endian 64-bit arrival,
48-byte block ID, and 48-byte body checksum under
`CupidCoin/chainstate-body-omission/v1`. A missing record, mismatched
checksum, or nonmatching accepted metadata is a storage error. A checked
omission reports which body is unavailable. The omission checksum detects
inconsistencies in local storage and grants no authority to a block or
its undo data.

Default startup, full verification, and reindex require every body. An
explicit anchored startup mode can open a schema v5 store with checked
omissions inside an independently retained prefix. The upgrade copies every
body, and new blocks and their body records commit together. The offline
archive utility can explicitly omit bodies and undo after checking the
archive. [Archive-backed retention](verified-history-archive.md#prune-old-bodies-and-undo)
Tests stage omissions in disposable databases to exercise the
[offline repair path](verified-history-archive.md#repair-one-stored-body).
Repair checks the replacement against independently retained identity, clears
the omission in the same transaction, and publishes it only after the entire
history validates. [Archive recovery](verified-history-archive.md#restore-all-omitted-bodies)
can restore several omissions in one transaction before the node reopens.
[Peer recovery](historical-body-requests.md#recover-a-stopped-node-from-peers)
can supply those bodies within a bounded network exchange.
See [anchored runtime operation](local-restart-anchor.md#running-with-omitted-bodies).
Scheduled runtime recovery and retention policy are tracked in
[issue #164](https://github.com/cupidthecat/cupidcoin/issues/164).

The storage tests exercise a staged fork that overtakes a signed payment,
anchored restart, reindex, branch collection, and rollback after injected
WAL write or sync failures. A process interruption during migration leaves
one complete layout on reopen. The omission cases verify that a missing or
orphaned row and an incorrect omission checksum report corruption.

A local rehearsal used a fresh 14-block copy of public testnet. The prior
binary verified the v4 directory and refused v5. In the v5 copy, the
test simulated an omission at arrival 14, recovered and checked the canonical
body from the archive, and repeated the repair. Archive export,
reindex, the selected tip and the restart commitment agreed with the
original copy.

## Checked undo omissions in schema v6

`cupidcoin --datadir <directory> enable-undo-omissions` upgrades a fully
validated schema v5 store to v6. Activation preserves all canonical bodies,
undo bytes, roots and restart commitments. Older binaries reject v6.

An omitted `blocks.undo` value holds a 60-byte marker. It contains `UND1`,
the original undo item count as a little-endian `uint64`, and a SHA3-384
tagged checksum over the little-endian arrival ordinal, block ID, stored undo
digest and encoded item count. The tag is
`CupidCoin/chainstate-undo-omission/v1`. A canonical delta has a 16-byte
framing total plus 119 bytes per coin record and 48 bytes per transaction
identifier. Its length cannot equal 60 bytes. The existing undo digest
and restart transcript still commit to the canonical delta; the transcript
also commits to the item count and the parent root through the accepted
ancestry. Only a checked marker within an independently anchored prefix can
trigger reconstruction.

The recovery path loads the exact accepted block, opens the authenticated
parent view in the owned SQLite snapshot and runs normal block validation.
It checks the computed delta against the anchored undo digest and item
count. A reorganization applies that delta through the same disconnect and
connect paths used for retained undo. Missing or corrupt parent state causes
a storage failure. A checked body omission requests the exact body through
the existing recovery scheduler. Network I/O ends before the candidate is
retried in the owning write transaction.

On-demand replay keeps the marker and can repeat work if an operation reads
the same delta more than once. The command `reindex` materializes the exact
undo rows when all bodies are local. When bodies and undo are both omitted,
the archive and peer restore commands can do this in one transaction with
`--reindex`.

### Omit selected undo records

Stop the node and retain its validated restart anchor independently of the
data directory. With schema v6 and all bodies present, pass the exact IDs of
the accepted blocks whose undo records you want to replace. An older anchor
can cover these IDs if all of them arrived within its authenticated prefix.

```sh
cupidcoin --network regtest --datadir ./node --restart-anchor BLOCKS:DIGEST \
  omit-undo FIRST_BLOCK_ID SECOND_BLOCK_ID
cupidcoin --network regtest --datadir ./node --restart-anchor BLOCKS:DIGEST verify
```

In one SQLite write transaction, the command replays each requested block
against its authenticated parent and compares the delta with the committed
digest, item count and retained bytes. The batch rolls back if any ID fails
validation. A successful retry reports zero changes for existing exact
markers. The same restart anchor remains valid, and `reindex` can restore
the original undo bytes using the retained blocks. The command replaces undo
records only and may leave free space inside the SQLite file for reuse.
[SQLite WAL](https://www.sqlite.org/wal.html) ·
[SQLite free pages](https://www.sqlite.org/lang_vacuum.html)

Signed tests cover active and inactive omissions, corrupt markers and parent
roots, and a network retry that fetches two bodies before replaying the fork.
The command tests also check partial-batch rollback and reopen after write or
sync failure. Automatic retention and recovery after discarding parent state
remain tracked in [issue #164](https://github.com/cupidthecat/cupidcoin/issues/164).
