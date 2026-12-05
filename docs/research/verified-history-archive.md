# Verified canonical history archive

This is an offline recovery path for [issue #3](https://github.com/cupidthecat/cupidcoin/issues/3).
It preserves all accepted bodies, including losing branches, without trusting
SQLite undo records or a selected-chain snapshot as independent proof of valid
history. The existing SQLite schema and live validation paths are unchanged.
Normal startup still scans retained history. Replacing resident undo records
would require changes to fork reconstruction, fee observation, wallet history
and full verification; the archive addresses the separate recovery prerequisite.

## Commands

Build the `cupidcoin-history` target alongside `cupidcoin`. The tool requires an
explicit implemented test profile (`regtest`, `private-test` or `testnet-v1`).
Use an existing owner-controlled destination parent on a filesystem supporting
exclusive rename. Stop the source node before export; the offline API acquires
the existing directory lock and rejects a missing or uninitialized source.

```sh
cupidcoin-history export regtest ./node-a ./history-archive.bin
cupidcoin-history verify regtest ./history-archive.bin EXPECTED_COMMITMENT
cupidcoin-history restore regtest ./history-archive.bin ./new-node EXPECTED_COMMITMENT
cupidcoin --network regtest --datadir ./new-node verify
```

Save the 96-character hexadecimal `commitment` from the successful export
independently of the archive. Replace `EXPECTED_COMMITMENT` with that exact
value. Verification may omit the expected commitment for a self-contained
consensus check, in which case `source_bound` is false. Even a valid archive
can omit losing branches, claim another selected history or represent an
earlier export. A supplied commitment matches the source only if the caller
obtained it independently from that source. A commitment is neither a
signature nor a network checkpoint.

Export takes the normal cached chainstate path, which may recover a WAL,
checkpoint, or upgrade the schema. It does not open, repair or export the
pending transaction file or wallet. The API also accepts an existing locked
`Node`, with the caller responsible for serializing operations. Verification
opens the archive read-only and does not need any node data directory.
Restore builds a new directory; it refuses every existing destination,
including an empty directory. Wallets, private keys, pending transactions,
peer records and configuration are outside this format. Back them up by their
own supported methods.

### Verify using disk-selected state

The ordinary `verify` and `locate` commands retain a resident reference chain.
For larger archives, the explicit disk variants replay into a fresh v3
chainstate with authenticated indexed metadata and disk-selected state:

```sh
mkdir -m 700 ./verification-scratch
cupidcoin-history verify-disk regtest ./history-archive.bin ./verification-scratch EXPECTED_COMMITMENT
cupidcoin-history locate-disk regtest ./history-archive.bin ./verification-scratch EXPECTED_COMMITMENT BLOCK-ID
```

The scratch parent must already exist and belong to the operator. It may be on
a different filesystem from the read-only archive. The verifier activates v3
with only genesis present, closes it, then opens the combined indexed mode
before accepting the first record. Each body is independently validated against
its authenticated parent through ordinary chainstate acceptance. No source
database, restart anchor, checkpoint or externally supplied delta participates.
The footer, expected commitment, selected tip, cumulative work and arrival
count have the same checks as resident replay. Omitting the commitment on
`verify-disk` reports `source_bound: false` just as `verify` does.

The temporary store is never published or reused. On successful verification,
database handles close and directory removal is checked before reporting the
result. Keep the scratch parent, its ancestors and the disposable directory
unchanged during replay, including inside a location visitor. Cleanup uses
the opened parent descriptor, checks the created directory's identity and
keeps that directory open to prevent inode reuse. It does not follow symlinks.
A changed pathname fails verification. Cleanup
after an exception is best effort. A killed process or storage
failure can leave a hidden `.cupid-history-*.partial` directory; inspect it and
remove it only after the verifier has stopped. The archive is never changed.
Both location visitors return provisional offsets until the complete replay
and final checks succeed.

### Restore using disk-selected state

For archives too large for the resident restoration path, restore directly
into a new v3 directory with authenticated indexed metadata and disk-selected
state:

```sh
cupidcoin-history restore-disk regtest ./history-archive.bin ./new-node EXPECTED_COMMITMENT
```

Like `restore`, this requires the independently obtained complete archive
commitment. It validates all bodies, including inactive branches, and retains
their exact undo records. Before publication it closes and reopens the staged
database using normal integrity checks in the combined indexed mode. The
derived-state digest streams the selected coins and historical transaction IDs
from authenticated storage; the archive commitment and digest must both agree
with the independently replayed values. The new directory is published without
replacement only after readback succeeds. No anchor, source database or assumed
state is used.

The new directory can subsequently be opened in the existing indexed mode.
The ordinary `restore` command remains available with its original behavior.

### Export using disk-selected state

For an initialized, stopped v3 or later node with complete retained history:

```sh
cupidcoin-history export-disk regtest ./node-copy ./history-archive.bin ./verification-scratch
```

This opens the source in authenticated indexed mode without a restart anchor,
so ordinary full startup verification still runs. The utility writes the same
canonical archive format, syncs it, and independently replays the staged bytes
in a fresh disk-backed store. It compares the complete arrival sequence,
restart commitment and streamed derived-state digest (including all undo,
selected coins and historical transaction identifiers). It removes the
disposable store before exclusively publishing the archive. Existing output
files and the source wallet and pending files remain untouched.

Both source and replay avoid resident history and selected-ledger maps. The
scratch parent must exist and be owner-controlled. Plan for another complete
v3 database, private indexes and transient WAL alongside the staged archive.
This is not a fixed total memory or disk-space guarantee. Pruned history must
be restored before exporting a complete archive.

### Recover one known body

The archive utility can also recover a single canonical block body to a new
file. Locate it while the archive is intact, using the independently retained
export commitment and the desired non-genesis block ID:

```sh
cupidcoin-history locate regtest ./history-archive.bin EXPECTED-COMMITMENT BLOCK-ID
cupidcoin-history recover-body regtest ./history-archive.bin OFFSET BLOCK-ID BODY-HASH ./block.bin
```

`locate` replays the complete archive, including inactive branches, and reports
the record offset, block ID, body checksum and export commitment only after
verification succeeds. Keep the ID and checksum independently of the archive.
The offset is a lookup hint, not authority. A caller building an index through
`verify_history_archive_locations` or `verify_history_archive_locations_disk`
must stage its results until the whole replay and commitment comparison succeeds.
The resident visitor does not require a second resident index; the disk variant
also avoids retaining the reference ledger and complete metadata in C++ maps.

`recover-body` reads the fixed archive header and seeks to the supplied record
prefix. It bounds the length by the canonical block limit and file extent,
checks the record checksum, canonical encoding, block ID and independently
supplied body checksum, then syncs and rereads the staged binary file before
exclusive publication. The destination parent must be owner-controlled. An
existing destination is never replaced. Recovery can succeed even if an
unrelated archive record is damaged: it establishes the identity of these bytes
only. It does not prove archive completeness, freshness, membership, or block
validity when the expected identity came from an unverified source. It does not
insert a block into a live node or recover missing parent state.

### Repair one stored body

For an existing schema v4, v5 or v6 node with a damaged body and intact metadata,
stop the node and make a complete backup of its directory, including any
SQLite sidecars. Schema v5 also accepts repair of a checked omission.
Recover the canonical body as described above. Run the repair on a stopped
copy first.

```sh
cupidcoin-history repair-body regtest ./node-copy BLOCK-ID BODY-HASH ./block.bin
cupidcoin --network regtest --datadir ./node-copy verify
```

Use the same independently retained block ID and checksum as for
`recover-body`. The repair takes the node's directory lock and reads the
replacement as a bounded canonical block. Its identity must agree with both
stored commitments and the durable header. The operation replaces only the
body of the existing record. It revalidates all retained history, including
inactive branches, and checks undo, branch roots, the selected ledger and
indexes within the same SQLite write transaction before committing. Wallet
and pending files are outside the repair. [SQLite WAL](https://www.sqlite.org/wal.html)

The node stays offline for a full history scan. Plan for the memory used by
ordinary resident startup and the disk space needed by the write transaction.

If validation fails elsewhere in the database, the attempted replacement
rolls back. After an interrupted commit, reopen the stopped copy and retry
with the same exact bytes. The command validates an exact repeat without
rewriting the body. A missing block row or damaged metadata requires a
different recovery path, such as restoring a verified archive to a fresh
directory. A complete body set is required before the node can reopen.

### Omit selected bodies

Stop the node and use a schema v5 or v6 store. Before omitting a body, retain
a verified archive outside the node directory, along with its export
commitment and the node's restart anchor. Obtain both commitments from known
validated history and store them separately from the files they authenticate.

```sh
cupidcoin-history omit-bodies regtest ./history-archive.bin ./node-copy \
  EXPECTED-COMMITMENT BLOCKS:DIGEST FIRST_BLOCK_ID SECOND_BLOCK_ID
cupidcoin --network regtest --datadir ./node-copy \
  --restart-anchor BLOCKS:DIGEST --allow-omitted-bodies info
```

The command streams the bound archive in a single SQLite write transaction.
Each requested ID must be inside the supplied restart prefix. The command
checks the archive record against the local header and body commitment, and
compares the complete bytes if the body is still present. Missing requested
records, anchors that end before a requested block and failures at the
archive trailer roll back the whole batch. Exact retries report zero changes.
The same anchor can authenticate startup after omission. SQLite can reuse
the freed space without immediately shrinking the database file.
[SQLite WAL](https://www.sqlite.org/wal.html) · [SQLite free pages](https://www.sqlite.org/lang_vacuum.html)

An earlier verified archive can supply the requested bodies if it contains
all of them. Full verification requires restoring missing bodies. The node
can also recover those bytes from peers using the same local commitments.

### Prune old bodies and undo

`prune-history` applies a height window to a stopped schema v6 node. Use an
independently retained restart anchor that covers the complete accepted
history. The final argument is the number of recent block heights to keep.
For example, with selected height 1,000, a window of 288 prunes through height
712. The archive must cover every accepted block through that height, including
inactive branches. Older branches can arrive late, so an archive that reaches
the required height can still lack a required block.

```sh
cupidcoin-history prune-history regtest ./history-archive.bin ./node-copy \
  EXPECTED-COMMITMENT BLOCKS:DIGEST 288
cupidcoin --network regtest --datadir ./node-copy \
  --restart-anchor BLOCKS:DIGEST --allow-omitted-bodies info
```

The command streams the archive and matches targets by ID through a
file-backed temporary index. It checks each body's identity, replays it
against the authenticated parent tree and compares the computed undo bytes
with the stored commitment. The archive must pass its final commitment check
before SQLite commits any body or undo omission. A repeat checks the archive
again and replays undo against retained parents. If the parent tree is already
explicitly omitted, an existing undo marker must match the authenticated
arrival, block, undo commitment and item count. No new undo can be omitted
without replay against its parent. The report counts bodies and undo records
changed separately because previous manual operations may have omitted one
without the other.
[SQLite transactions](https://www.sqlite.org/lang_transaction.html)

The window is local storage policy. Branch roots and their reachable nodes
stay available for older forks. A running node can request missing bodies
from peers and reconstruct undo before retrying a fork. For stopped recovery,
use `restore-omissions --reindex` or `restore-peer --reindex` to materialize
both bodies and undo. Ordinary startup and full verification can then use
the restored history.

### Restore all omitted bodies

For several body omissions in a stopped schema v5 or v6 node, restore them in one
operation from a local archive that contains every required body. Use the
complete backup procedure above before repairing the node directory.

```sh
cupidcoin-history restore-omissions regtest ./history-archive.bin ./node-copy EXPECTED-COMMITMENT
cupidcoin --network regtest --datadir ./node-copy verify
```

Use the export commitment saved independently of the archive. Recovery
matches candidate bytes by block ID against the accepted local header and
body checksum. The local accepted record determines where the body belongs.
An archive of an earlier prefix can supply bodies when it covers every
omission. The complete local history, including any suffix, is verified
before commit.

The command reads one archive record at a time and stages replacements in
one SQLite write transaction. The archive trailer and independently
retained commitment must agree before the node checks every accepted branch
and the selected state. If the archive leaves an omission unresolved or
validation finds corruption, the transaction rolls back. The command
writes only explicit omissions. Use `repair-body` for a damaged retained
body. A repeat after successful recovery validates the store and reports
zero replacements. [SQLite transaction handling](https://www.sqlite.org/lang_transaction.html)

If the store has checked omissions and damaged derived state, add
`--reindex` to the restore command. In schema v6 this also materializes
checked undo omissions.

```sh
cupidcoin-history restore-omissions regtest ./history-archive.bin ./node-copy EXPECTED-COMMITMENT --reindex
cupidcoin --network regtest --datadir ./node-copy verify
```

This mode replays all accepted bodies in arrival order, including bodies
retained only in the local directory. It rebuilds cumulative work, undo,
the selected ledger, the owner index and authenticated branch state from
the replay. Recovery and reindex commit together after verification. A
failure leaves the omissions and derived state as they were before the
command. The report adds `"reindexed":true`, including on a successful
repeat with zero replacements. Allow WAL space for the rebuild as well as
the restored bodies. The accepted headers, body identities and retained
bodies must still pass validation.

The node stays offline for the archive read and full history scan. Allow
space for the batch in the WAL and memory for an ordinary unanchored
startup. The archive utility's `verify` command qualifies the archive
as a standalone source of history.

The storage fixtures inject disk-full and WAL sync failures and interrupt
the process during sync. Reopen sees the original state or the restored
bodies and rebuilt indexes together. A separate signed-fork fixture restores
an active and an inactive body, rebuilds damaged undo and branch state,
then runs a 34-block disconnection and verifies the resulting chain. A
rehearsal on a fresh 14-block public testnet copy
restored arrivals 1 and 14 together. The verified tip, chainwork, restart
anchor, and export commitment matched the original copy.

GCC 13.3 Release and Clang 18.1 Debug with address and undefined-behavior sanitizers each
passed the expanded 220-check archive suite and 34-check CLI suite. The tests
cover both active and inactive bodies, malformed offsets and lengths, incorrect
profiles and independent identities, recomputed local checksums, unrelated
record damage, incomplete location streams, destination collisions and process
interruption around publication. The new direct lookup is bounded by one
canonical body; these tests do not measure a live archival index or physical
device failure.

For future live history recovery, separate knowledge of a validated block from
local availability of its body. Bitcoin's [BIP 159](https://github.com/bitcoin/bips/blob/master/bip-0159.mediawiki)
is an example of peers advertising a limited block-serving capability. Its
288-block service promise is a networking policy, not a consensus fork horizon.
CupidCoin has no such negotiated service today. Before deleting accepted bodies,
we need durable availability metadata, a bounded lookup into verified local
archives or a retryable peer request, and independent validation of reconstructed
parent state. A missing body in the current schema remains a storage error.

## Version 1 format

All integer fields are unsigned little-endian. The 224-byte header is:

| Field | Bytes |
| --- | ---: |
| Magic/version, ASCII `CUPHIS01` | 8 |
| Genesis block identifier | 48 |
| Consensus parameter hash | 48 |
| Non-genesis block count in acceptance order | 8 |
| Selected tip identifier | 48 |
| Selected cumulative work | 64 |

The parameter hash uses the domain `CupidCoin/history-parameters/v1` and
the complete versioned chainstate parameter encoding. It binds rules beyond
genesis and network identity, including maturity, difficulty rules and
consensus limits. An encoding change needs a reviewed compatibility policy.

Each record consists of a four-byte canonical body length, a 48-byte
`block_body_checksum` and the canonical body. Length must be within existing
consensus bounds. The record count must be possible given the file length;
there is no new maximum chain length, fork age, or consensus rule. The footer
is ASCII `CUPHEND1` followed by the 48-byte transcript commitment. Starting
from the tagged hash of the header under `CupidCoin/history-header/v1`, each
record updates it with the previous commitment and its exact 52-byte prefix
under `CupidCoin/history-record/v1`. The prefix commits to the canonical body.
Truncation, duplicates, extra trailing bytes, wrong order, invalid work,
invalid signatures and wrong selected tip are rejected. Unlike journal-tail
recovery, the parser never truncates an input.

## Publication and verification

Export streams canonical bodies to a fresh private sibling file. After
flushing it, the tool reads the staged bytes through the strict archive parser
and replays every body through the ordinary consensus validator, including
historical ML-DSA signatures. It compares each reconstructed block's header,
work, body digest and reversible state and the complete selected ledger and
arrival sequence with the source. Only then does it close and exclusively
rename the file into place.

Restore reads one canonical record at a time into a fresh authoritative
SQLite store through `Chainstate::accept_block`. It verifies the expected
commitment and selected state before closing the store. The legacy log stays
at its 64-byte prologue; the restored canonical bodies exist once in SQLite.
The tool also computes a separate internal rolling digest of all derived
block records and the selected coins and historical transaction IDs. After
closing the validated store, it reopens it through normal cached integrity
checks, compares the actual canonical archive commitment and the derived-state
digest, and checks that no pending transactions were introduced. This checks
persisted inactive undo without retaining two complete ledgers during
readback. The internal digest is not an archive field.

The staged directory is synced and renamed without replacement; its parent
is synced afterward. Linux uses `renameat2(RENAME_NOREPLACE)`, and the
Darwin implementation uses `renameatx_np(RENAME_EXCL)`. An unsupported
filesystem fails publication. The parent must be owned by the caller and not
writable by other users. The local owner is trusted against concurrent
tampering with staging files. On ordinary errors, the tool attempts to
remove only its own unpublished staging object. An interruption can leave a
hidden `.cupid-history-*.partial` sibling; it is not a completed export or
restored node. An error after rename can leave a complete final object, so
inspect and verify it before retrying. Never delete the source or its archive
to recover from a failed publication.

## Resource and pruning boundaries

Body buffering is proportional to one canonical block, bounded by the
existing 4 MiB limit, plus temporary decoding/validation allocations. The
derived-state comparison uses one encoded undo record at a time (existing
16 MiB limit). The archive adds 280 bytes of fixed framing and 52 bytes per
body; it stores no derived state. These are logical bytes rather than actual
filesystem allocation, SQLite page usage or total working memory.

Ordinary verification retains a chain index, undo and selected ledger. Resident
export also retains the source index and ledger during independent replay. The disk
verifier moves these growing structures to a temporary v3 store and private
indexes, at the cost of writing another copy of the bodies, undo and derived
state. Its winning-reorganization preparation uses the existing indexed disk
workspace. SQLite's [cache size documentation](https://www.sqlite.org/pragma.html#pragma_cache_size)
describes page-cache targets as suggestions; SQLite and system allocations,
WAL bookkeeping, temporary files (which may use a separate temporary filesystem)
and obsolete index paths still have resource costs. This is not a total memory
or disk-space bound. `restore-disk` uses the same indexed storage approach for
replay and readback, rather than retaining the complete ledger and metadata in
memory. Both restore variants need space for the complete new SQLite database
and transient WAL; the disk variant also needs its private indexes. `export-disk`
uses indexed storage for both the source and its independent replay, with space
for the staged archive and the disposable replay database. No startup authority
or pruning policy changes.

## Measurements and failure tests

The [raw measurements](../benchmarks/history-archive-2026-12-03.json) were
collected on December 3, 2026 from the implementation based on `92614a1`.
GCC 13.3.0 compiled Release binaries with OpenSSL 3.5.10 and SQLite 3.54.1.
The host exposed 20 logical CPUs from an Intel i7-13700H to x86-64 WSL2
with Linux 5.15.153.1 and glibc 2.39. Linked archive SHA-256 values were:

- `libcrypto.a`: `1b5c108a9d991cf4b99dac7caa42f59ade48c7c8d884bb430bfc2026bbfe19f9`
- `libsqlite3.a`: `231a901ebb8d1005a4ea582fbf19cf77e6416ea2c60d9dbc58f2ce099fa48b43`

Each disposable fixture uses standard regtest parameters and a fresh ephemeral
key, and confirms one self-payment every fourth block after maturity permits
spending. The collector measures fresh processes with GNU time and a monotonic
wall clock. All phases include process initialization and termination; OS caches
were not evicted. The recorded workloads are single branches, with one sample
per size, so the timings are observations rather than comparative estimates.

| Stored blocks | 100 | 1,000 | 3,000 |
| --- | ---: | ---: | ---: |
| Confirmed payments / input signatures | 0 / 0 | 225 / 225 | 725 / 725 |
| Canonical body bytes | 23,900 | 1,473,350 | 4,694,350 |
| Archive bytes | 29,380 | 1,525,630 | 4,850,630 |
| Source / restored SQLite bytes (each) | 147,456 | 2,777,088 | 8,638,464 |
| Export peak RSS, KiB | 9,924 | 15,304 | 25,992 |
| Verify peak RSS, KiB | 8,312 | 9,436 | 12,140 |
| Restore peak RSS, KiB | 9,840 | 13,980 | 22,312 |
| Export wall time, ms | 23.4 | 214.4 | 630.7 |
| Verify wall time, ms | 6.8 | 109.4 | 377.8 |
| Restore wall time, ms | 423.0 | 2,160.3 | 5,894.7 |

The exported, independently verified and restored commitments agreed in
every run. Ordinary node full verification also reproduced the selected tip,
work and record count after restoration. The source and restored closed SQLite
file lengths happened to agree in these fixtures; byte-identical physical
databases are neither required nor claimed. Each restored legacy log remained
64 bytes. Archive files were smaller because they omit the derived index and
ledger and are not live databases.

After building pinned dependencies, reproduce with:

```sh
cmake -S . -B build-gcc -DCMAKE_BUILD_TYPE=Release -DCUPID_BENCHMARKS=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-gcc --target cupidcoin cupidcoin-history history_archive_fixture -j4
python3 contrib/measure-history-archive.py build-gcc --blocks 100 1000 3000
```

GCC 13.3.0 and Clang 18.1.3 Debug builds with address and undefined-behavior
sanitizers passed the 176-check archive suite, 20-check CLI suite and existing
394-check storage suite. Tests cover signed inactive branches and subsequent
reorganizations, same-tip incomplete archives, recomputed framing around an
invalid signature, malformed sizes, truncation, trailing data, incorrect
network/rules, existing and concurrently created destinations, and a
checksummed inactive undo change between replay and readback. A test-only
instrumented object interrupts child processes after writing archive data,
after a committed restore block, before exclusive rename and after exclusive
rename. Prior to rename no final name appears; afterward the complete visible
object can be verified. The production library contains no test hook.
These tests exercise process interruption, not actual device power loss,
disk-full conditions or native Darwin publication. The growth measurements do
not cover adversarial forks or maximum-sized records.

The December 4 disk-verification extension passed 382 archive checks and 45
CLI checks in both GCC Release and Clang Debug with address and
undefined-behavior sanitizers. The new cases compare complete resident and
indexed replay reports and all streamed locations, exercise a signed fork
that wins and then loses again, reject an invalid signature with valid archive
framing, and check cleanup after a visitor exception and a renamed scratch
parent. The latter test preserves an unrelated replacement directory and the
archive. These tests assume a stable, owner-controlled scratch workspace;
they are not a guarantee against a malicious concurrent process running as
the same user.

The [December 4 measurements](../benchmarks/history-archive-disk-verification-2026-12-04.json)
compare both verification modes on the same archive at each size, using the
GCC Release build and the same WSL2 environment. Reproduce with the collector
above, adding `--disk-verify` to its arguments.

| Stored blocks | 100 | 1,000 | 3,000 |
| --- | ---: | ---: | ---: |
| Resident peak RSS, KiB | 8,168 | 9,728 | 12,324 |
| Disk-selected peak RSS, KiB | 11,096 | 21,544 | 21,832 |
| Resident wall time, ms | 88.3 | 176.5 | 356.2 |
| Disk-selected wall time, ms | 371.2 | 3,022.4 | 11,459.1 |

Both modes reproduced the export report and the disk verifier removed its
scratch directory. The disk mode used more memory and took longer at every
tested size. Its indexed representation avoids the growing resident reference
maps, but the cost of the database and indexes dominates these small fixtures.
These single-run observations do not establish a crossover point, a memory
bound or a maximum temporary disk requirement. Keep resident verification
as the default until larger and more varied workloads justify a change.

On December 5, `export-disk` and `restore-disk` completed a round trip of the
public `testnet-v1` history downloaded separately from the existing seed and
Ohio AWS peer. Both bounded syncs completed at height 14 and full verification
reported the same selected tip, work and 15 UTXOs. The indexed and resident
exports matched byte-for-byte (9,840 bytes), the restored chain verified with
the same state and restart anchor, and replay scratch was empty. See
[`indexed-archive-testnet-2026-12-05.json`](../benchmarks/indexed-archive-testnet-2026-12-05.json)
for binary hashes, commitments and both sync reports. Reproduce against these
explicit testnet endpoints using:

```sh
python3 contrib/check-testnet-archive.py BUILD 45.56.117.237:39454 3.144.252.148:39454
```

This check uses new temporary node directories and bounded downloads. It does
not modify either public service, mine blocks, use existing wallets or broadcast
payments. The two endpoints are under project control; they do not constitute
independent operator qualification. The small current chain does not establish
long-history scalability.

## Comparing resident and indexed export

The archive collector can compare both export paths on the same stopped,
authenticated schema-v3 source. It copies a generated regtest database and
migrates that copy before measuring either export. The collector times fresh
processes, reverses the order of the two modes in successive pairs and checks
each result against the ordinary export of the original source. It compares
the archive bytes directly, verifies that the replay workspace is empty and
checks the source ledger and retained records again after the comparison.

To collect matched samples with the build above, run:

```sh
python3 contrib/measure-history-archive.py build-gcc --blocks 100 1000 3000 \
  --disk-export --export-pairs 4
```

The December 5 samples used GCC 13.3 Release, OpenSSL 3.5.10 and SQLite
3.54.1 in WSL2 on an Intel Core i7-13700H. The table gives medians of four
matched pairs per size. [Raw samples](../benchmarks/history-archive-export-2026-12-05.json)
[Core source revision](https://github.com/cupidthecat/cupidcoin/commit/502c16c3667698e4bd43786d84504e656e4bedc5)

| Stored blocks | Signed payments | Resident wall time | Indexed wall time | Resident peak RSS | Indexed peak RSS |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 0 | 20.1 ms | 292.2 ms | 10,940 KiB | 12,662 KiB |
| 1,000 | 225 | 321.2 ms | 3,567.4 ms | 21,298 KiB | 32,494 KiB |
| 3,000 | 725 | 1,372.5 ms | 14,133.4 ms | 25,854 KiB | 33,514 KiB |

Every pair produced byte-identical archives. Indexed export took longer and
used more peak memory at all three sizes.

A separate 10,000-block trial contained 2,475 signed self-payments. Both
paths wrote the same 16,268,426-byte archive. Resident export took 4.40 seconds
and peaked at 40,128 KiB. Indexed export took 54.31 seconds and peaked at
34,788 KiB. This single pair shows a memory saving at that size on this host.
Locating where the saving starts requires matched samples at intermediate
sizes and both run orders.
[10,000-block sample](../benchmarks/history-archive-export-10000-2026-12-05.json)

```sh
python3 contrib/measure-history-archive.py build-gcc --blocks 10000 --disk-export
```

These trials cover single-chain workloads with periodic self-payments and
ordinary host caching. Peak temporary disk space and export costs on histories
with many accepted side branches remain unmeasured here.

## Retention and recovery

Archive-backed retention checks an archive supplied by the operator.
[`prune-branch-state`](branch-state-retention.md) applies an explicit policy
for keeping recent trees and periodic ancestors. Unattended retention still
needs a policy for durable availability and wallet and history coverage.
The restart anchor authenticates the local prefix. Full verification replays complete
canonical history, including bodies restored from an archive or a peer.
The stopped node can reclaim unreachable branch nodes before restore by
supplying its independent anchor to [branch collection](verified-branch-gc.md).
Collection retains each accepted root and every node it can reach.
If a historical tree has missing nodes, `restore-branch` can rebuild them
from an intact ancestor and the exact accepted archive bodies.
[Archived branch recovery](archived-branch-recovery.md)
Recovery still needs a source that can supply the exact bytes. A limited
history advertisement, like Bitcoin's BIP 159 service bit, could help choose
peers for historical downloads. [BIP 159](https://bips.dev/159/)
