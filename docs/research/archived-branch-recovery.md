# Recover a historical branch tree

Stop the node before recovery. Use a [history archive](verified-history-archive.md)
whose commitment you retained independently, and a complete
[restart anchor](local-restart-anchor.md) from the node's accepted history.
The anchor covers losing branches as well as the selected chain.

```sh
cupidcoin-history restore-branch regtest ARCHIVE DIRECTORY ARCHIVE-COMMITMENT \
  BLOCKS:DIGEST ANCESTOR-ID TARGET-ID
```

The command supports activated branch state in schemas v3 through v7. The
selected state and the ancestor tree must be readable. The ancestor must be
strictly before the target on the target's own branch. Genesis can serve as
the empty ancestor. The archive must cover every block from the ancestor's
child through the target. A valid archive from an earlier local export can
supply the range if it contains those exact blocks. Each call accepts up to
256 blocks. To recover a longer lineage, advance through consecutive ranges.

The archive command reports the replayed block count, canonical body bytes
read for the range, inserted node count and archive commitment. Repeating
the command against an intact range verifies the same commitments and
reports zero inserted nodes.

## Use explicit peers

A stopped node can also fetch each body directly from an archival peer by
its accepted block ID. Use the complete independently retained restart
anchor and one or more numeric IPv4 or IPv6 endpoints.

```sh
cupidcoin-history restore-branch-peer regtest DIRECTORY BLOCKS:DIGEST \
  ANCESTOR-ID TARGET-ID PEER [PEER...]
```

The peer supplies only bytes. The local anchor authenticates the expected
IDs, body hashes, undo commitments and tree roots. The command charges
requests, bytes and elapsed network time across all endpoints, including
unsuccessful requests. The defaults are 256 body requests, 128 MiB of
framed traffic and 30 seconds. To change them, put
`--limits REQUESTS BYTES MS` before the endpoints. The 256-block replay
limit still applies. A peer that cannot serve a body can be followed by
another endpoint while the budget permits. The JSON result includes
`charged_bytes`, which covers handshake and request traffic as well as
body bytes. An exact retry fetches and verifies the range again.

Peer I/O finishes in a file-backed staging phase before the primary write
transaction. A failed download leaves branch nodes untouched. The time
allowance covers network work, while local index loading and consensus
replay have separate costs. The command restores tree nodes and leaves body
and undo omission markers available for their existing recovery paths.

## Checks and publication

The ordinary anchored open verifies the prefix and compares the selected
tree with the materialized SQL ledger. The recovery command then derives the
ordered lineage from these accepted headers. The archive path streams the
archive once and checks its final commitment. Both sources stage the
requested bodies in a file-backed temporary table before the primary writer.
The requested range sets the number of staged bodies.
The temporary file can hold up to 1 GiB of canonical bodies, plus SQLite
overhead. The archive scan still reads and checks all its records.

Inside the write transaction, recovery walks the full ancestor tree,
checking canonical encodings, content hashes and each incoming prefix.
Then it validates each recovered block against that branch's authenticated
state. The canonical body checksum, computed undo digest and item count,
and resulting tree root must match the committed local record. A different
branch at the same height will fail the lineage check. Existing node rows
must have the exact computed bytes. SQLite commits all new node rows
together after checking the root mappings, tip and total row changes.
[SQLite transaction semantics](https://www.sqlite.org/lang_transaction.html)
· [SQLite change counts](https://www.sqlite.org/c3ref/total_changes.html)

The command fills missing content-addressed node rows. On v7 it clears
the markers of the replayed trees in the same commit. Both commands report
`restored_roots` when they clear markers. The commit writes only rebuilt
nodes and deletes the repaired branch omission markers. Full reindex from
complete canonical bodies remains the
recovery path for a damaged selected tree, a corrupted node row, or a
database missing its authenticated root mappings. Reopening after an
interruption establishes which durable outcome occurred. The command can
then retry the same range.

The replay limit bounds the block count of one offline repair operation;
the full ancestor tree walk has a separate cost.
[Branch state retention](branch-state-retention.md) describes deliberate
tree omissions in v7, automatic ancestor discovery, and live retrieval and
repair. Sustained service responsiveness and resource qualification remain
tracked in
[issue #164](https://github.com/cupidthecat/cupidcoin/issues/164).

## Regtest rehearsal

A disposable schema-v6 copy contained 3,200 accepted blocks, including a
200-block inactive fork. Its 2,900 omitted bodies and undo records stayed
omitted during recovery. The fixture kept trees above height 2,700 and at
each 128th height on both branches. A separate reachability walk checked
the content hash of each node and removed 54,669 nodes from this copy.

Repair from the inactive ancestor at height 2,560 through height 2,687
validated 160,625 canonical body bytes and restored exactly 2,298 missing
nodes. Each restored row matched the original bytes, and an exact retry
restored zero rows. The longer 256-block range recovered another 2,083
nodes. A 257-block request was rejected before inserting any nodes. The
root mappings, body and undo records, selected ledger, and independent
restart anchor matched the original throughout.

The archive tests exercise a winning signed fork after repair. The storage
tests check interrupted writes with SQLite WAL fault injection. The
independent reachability walk removed historical nodes from the disposable
fixture before the repair command ran.
