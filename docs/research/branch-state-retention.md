# Historical branch tree retention

`prune-branch-state` is a stopped-node operation. It upgrades an existing
schema-v6 store to v7 when it first records a branch tree omission. Prepare a
[history archive](verified-history-archive.md) covering the trees to omit.
Retain the archive commitment and a complete
[local restart anchor](local-restart-anchor.md) independently.

```sh
cupidcoin-history prune-branch-state regtest ARCHIVE DIRECTORY ARCHIVE-COMMITMENT \
  BLOCKS:DIGEST KEEP-RECENT INTERVAL
```

The recent window keeps every tree above the selected tip height minus
`KEEP-RECENT`. The interval also keeps every earlier tree whose height is
divisible by `INTERVAL`, on both selected and inactive branches. The selected
tip stays in the recent window. Genesis is an empty ancestor tree.
`KEEP-RECENT` must be positive, and `INTERVAL` accepts 2 through 256.
A branch with a missing tree can therefore recover from an intact earlier
ancestor on that lineage within one bounded replay range.

Pruning verifies the supplied archive commitment and matches each prospective
omission against its exact accepted body before taking the chainstate write
transaction. The archive must cover the older trees that remain omitted as
well as the newly eligible trees. To widen the retained window or change the
interval, restore any currently omitted trees that the new policy would keep.
When combining this with body and undo pruning, omit bodies and undo first
while their parent trees are readable.

## Publication and recovery

The operation walks every currently available tree against authenticated
root mappings. It aborts on missing or corrupt nodes in a tree it expects
to be present. It then marks the nodes reachable under the requested
retention policy. A single SQLite transaction inserts the omission records
and removes the nodes outside those marks. It verifies the remaining node
count, omission coverage and selected tip before committing. Reclaimed pages
may become available for reuse with the file staying at its current size.
[SQLite transactions](https://www.sqlite.org/lang_transaction.html)
· [SQLite free pages](https://www.sqlite.org/pragma.html#pragma_freelist_count)

Each omission record carries a hash of the accepted block ID and root. The
hash detects an inconsistent marker. The local restart anchor authenticates
the accepted block and its root, and the omission table records local
availability. Accessing a missing descendant in an unmarked tree is a
storage error. A marked parent reports its accepted block ID and requires
explicit recovery. A synchronization pass or block offer that needs an
omitted tree stops while the node continues serving other peers.

Open the pruned node with `--restart-anchor BLOCKS:DIGEST`. The anchor must
cover each intentionally omitted tree. Add `--allow-omitted-bodies` if the
store also omits block bodies. Ordinary anchored suffix validation and
selected-state checks still run. The [branch repair commands](archived-branch-recovery.md)
replay one lineage from a retained ancestor using an archive or explicit
peers. Verified repair clears the markers for the replayed range.
`collect-branch-garbage` with an anchor walks the available trees and reports
the omitted root count.
Full reindex from canonical bodies recreates every tree and clears all
branch omission records.

The selected chain and fork choice continue to use the same consensus rules.
Live recovery of missing parent state and sustained operation with
independent archive providers remain tracked in
[issue #164](https://github.com/cupidthecat/cupidcoin/issues/164).
