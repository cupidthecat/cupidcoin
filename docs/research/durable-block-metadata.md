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
large body bytes. It is a preparation for subsequent body storage changes,
not a pruning format, a reusable startup authority, a checkpoint, or a way to
defer corruption checks. Complete history remains mandatory, including
inactive branches. The migration and ordinary unanchored restart still scale
with retained history; the added metadata checks and storage have their own
cost. No restart performance improvement is claimed.
