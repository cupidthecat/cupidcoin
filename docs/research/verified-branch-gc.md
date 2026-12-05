# Authenticated branch node collection

`cupidcoin --network private-test --datadir DIRECTORY collect-branch-garbage`
is an offline maintenance command for schema v3 or later. Stop the node
before running it and select the network the directory uses. The JSON report
counts checked roots, retained tree nodes and removed tree nodes.

For a stopped node with checked body omissions in schema v5 or later, supply a local
[restart anchor](local-restart-anchor.md) you retained independently:

```sh
cupidcoin --network regtest --datadir DIRECTORY \
  --restart-anchor BLOCKS:DIGEST --allow-omitted-bodies collect-branch-garbage
```

The anchor must cover all omitted bodies and undo records. For undo-only
omissions on v6, the anchor suffices. Optional
`--indexed-chain-metadata` and `--disk-selected-state` flags work together
with anchored collection. The anchored report adds `roots_anchored`. Subtract
it from `roots_verified` to get the number of records fully replayed during
collection. For a v7 store,
[`roots_omitted`](branch-state-retention.md) counts intentionally absent
trees whose commitments were checked within the anchored prefix.

Every accepted block retains its own root commitment, including losing
forks and previously disconnected blocks. Collection preserves block bodies,
undo records, transaction identifiers, roots and all nodes reachable from
available trees. The tree writer already avoids intermediate path-copy nodes,
so a healthy database normally has nothing to collect. The collector can
reclaim orphan rows without dropping the entire authenticated tree.

The directory lock and a single `BEGIN IMMEDIATE` transaction exclude node
writers and pin the database throughout verification and deletion. By
default, collection starts at the empty genesis state and validates each
canonical block against its independently derived parent root. It checks
cumulative work and the resulting delta against stored history, derives the
new root in a read-only node store, and compares it with the stored root.

With an anchor, collection recomputes the prefix commitment inside the write
transaction and compares each prefix record and root with the loaded chain
and root authority. It checks the omission markers and the retained prefix
headers. Once the commitment matches, it walks every available anchored root, then
validates each unanchored block with the same replay used by ordinary
collection. An invalid anchor, missing or substituted root, or missing or
corrupt reachable node aborts collection before deletion. Full verification
still requires all canonical bodies. The anchored pass reads prefix bodies
and undo only to the extent needed for the existing anchor checks.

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

To limit the number of deleted rows in one transaction, pass an explicit
budget between 1 and 100,000:

```sh
cupidcoin --network private-test --datadir DIRECTORY collect-branch-garbage 10000
```

The report includes `unreachable_remaining` when a budget is supplied.
`nodes_retained` continues to count reachable nodes, excluding orphan rows
left for later batches. Each invocation verifies the entire current root set
and creates fresh marks, including after a restart or new blocks. No saved
cursor or mark set can authorize deletion in a later generation. An
interrupted batch can be retried after reopening, without losing previously
committed batches. The limit bounds deleted rows, not total verification
work, SQLite page writes, WAL size or pause duration. Marking and replay
still scale with the retained history. Omitting the argument preserves the
complete-sweep behavior.

Retaining every accepted root requires disk space proportional to
accumulated changes. Temporary files and the WAL may grow during maintenance.
SQLite can reuse reclaimed pages while keeping the database file at its
current size. [SQLite transactions](https://www.sqlite.org/lang_transaction.html)
· [Temporary storage](https://www.sqlite.org/tempfiles.html)
· [Write-ahead logging](https://www.sqlite.org/wal.html)

Bitcoin Core's original pruning design deleted used block and undo files
while retaining their index entries. CupidCoin's archive-backed command uses
explicit omission records, and the collector can use the same operator-held
prefix to check the surviving trees. [Bitcoin Core 0.11.0 pruning notes](https://bitcoincore.org/en/releases/0.11.0/#block-file-pruning)
