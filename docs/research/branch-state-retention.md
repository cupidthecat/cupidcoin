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
while their parent trees are readable. Repeating history pruning after tree
pruning checks the existing undo markers and bound archive without requiring
the already omitted parent trees. Restore the parent of any newly eligible
retained undo before extending the history cutoff.
Tree recovery can retain validated undo again. Prune that history while its
recovered parent trees are still readable, before applying tree pruning again.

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
storage error. A synchronization pass or block offer that needs a marked
parent reports the accepted block ID to the running node.

Open the pruned node with `--restart-anchor BLOCKS:DIGEST`. The anchor must
cover each intentionally omitted tree. Add `--allow-omitted-bodies` if the
store also omits block bodies. Ordinary anchored suffix validation and
selected-state checks still run.

The running peer service walks back to the nearest retained tree and
replays up to 256 blocks. With available outbound peers, it uses the same
by-ID requests and download allowances as body recovery. A read of the
required lineage checks its body omissions together. The shared recovery
queue can send distinct requests to multiple archive peers and admit
longer lineages in successive groups. The node verifies and saves each
body as it arrives, so a restart can reuse the bodies already on disk.
Replay waits until all bodies in the required lineage are available.
A winning fork can report up to 32 required bodies at once. The node checks
the bodies needed by omitted undo records and by pending-payment recovery
on the disconnected branch. It retries the fork after the queued requests
finish. A longer fork can recover in successive groups.

The running node can open an archive session with `GET_BODY_SESSION`.
Its payload is the first block ID. Up to 15 further `GET_BODY_BY_ID`
requests can follow on that connection. Each response still supplies one
body or the unavailable ID. The receiver checks the body against its
accepted history and commits it before asking for the next. The connection
shares a cumulative download allowance and holds at most one body at a
time. If the opening request fails before a verified reply, the node
retries the ID with the original single-request protocol. The stopped-node
archive tools also use the single-request protocol.

After the resulting roots and undo commitments match, the node commits
the rebuilt nodes and clears the repaired tree markers in one transaction.
That transaction can also retain up to 256 KiB of the canonical undo bytes it
has just validated. It checks each current row and omission marker before
replacement; records outside that byte allowance keep their existing replay
path. Retention uses no cache across operations. A live request for an already
materialized target remains a no-op. The stopped repair commands can explicitly
replay an intact range and retain its omitted undo.
When reconnecting a fork, the node can include later omitted parents from
the same accepted lineage in that transaction. This look-ahead uses bodies
already on disk and stops at a retained tree, a missing body, or the replay
limit. It lets one repair serve several consecutive undo reads.
Outbound sync can then retry the fork. An inbound sender needs to offer the
block again. A listener can repair a tree with bodies it already has.

The network waits leave the write transaction free. The ancestor tree walk
and replay run on the node's owner thread, so large trees can delay peer
service during local repair. The 256-block range does not bound that cost.
The [branch repair commands](archived-branch-recovery.md) are available when
an operator needs to recover with an archive or explicit peers.
`collect-branch-garbage` with an anchor walks the available trees and reports
the omitted root count.
Full reindex from canonical bodies recreates every tree and clears all
branch omission records.

In a signed 3,200-record regtest rehearsal, a receiver restarted with the
original anchor before a fork disconnected 510 blocks and connected 511.
Both runs repaired 463 trees during sync. With look-ahead, the number of
branch omission reports after restart fell from 213 to 20. The loopback
run, including startup and restart, took 78 seconds compared with 243
seconds on the earlier build. Most old bodies on the fork were staged
locally before each run. After reindex, both archives matched the complete
reference byte for byte.

Sustained operation with independent archive providers and resource usage
on long-running nodes remain tracked in
[issue #164](https://github.com/cupidthecat/cupidcoin/issues/164).
