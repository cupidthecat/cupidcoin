# Authenticated branch node collection

`cupidcoin --network private-test --datadir DIRECTORY collect-branch-garbage`
is an offline maintenance command for schema v3. Stop the node before running
it. The command reports the number of independently verified block roots,
retained tree nodes and removed tree nodes as JSON. It requires the same
consensus configuration as the database.

Every accepted block retains its own root, including losing forks and
previously disconnected blocks. Collection does not remove block bodies,
undo records, transaction identifiers, roots or any nodes reachable from
those roots. The tree writer already avoids intermediate path-copy nodes,
so a healthy database normally has nothing to collect. The collector can
reclaim orphan rows without dropping the entire authenticated tree.

The directory lock and a single `BEGIN IMMEDIATE` transaction exclude node
writers and pin the database throughout verification and deletion. Starting
from the configured empty genesis state, the collector validates every
canonical block against its independently derived parent root, verifies
cumulative work and compares its resulting delta with the stored history.
It derives the new root using a read-only node store and compares it against
the stored root. A missing root, substituted root, absent reachable node or
invalid reachable node aborts collection before deletion.

Each reachable node is authenticated using the same canonical decoder and
hash as point lookup. Every incoming edge must satisfy its parent's prefix,
even when that node was visited before. A first visit marks the node and
descends into its children. The strictly increasing prefix lengths bound
the traversal stack. File-backed SQLite temporary tables hold derived roots
and marks; the configured temporary page cache is 8 MiB. No additional
resident map of all retained nodes or roots is required. The existing loaded
chain index, selected ledger and one block's validation state still occupy
memory. The collector refuses SQLite builds that force temporary tables into
memory.

After marking, a single sweep deletes only keys absent from the mark set.
The deletion count and remaining key set must match the authenticated marks.
Unexpected writes, SQL errors and commit failures abort the operation; an
ambiguous commit acknowledgement requires reopening. Scratch tables are
removed before commit and are never stored in the durable schema.

Collection is not historical pruning or a bound on database growth. The
entire canonical history is replayed, and retaining every accepted root
requires disk space proportional to accumulated changes. Temporary files
and the WAL may grow during maintenance. SQLite may reuse reclaimed pages
without reducing the size of the database file. There is no automatic vacuum
or consensus checkpoint. Backup, migration, and independent history replay
remain separate operations.

SQLite primary references:

- [Temporary storage and cache pragmas](https://www.sqlite.org/pragma.html#pragma_temp_store)
- [Temporary files and statement journals](https://www.sqlite.org/tempfiles.html)
- [Write-ahead logging and atomic commits](https://www.sqlite.org/wal.html)
