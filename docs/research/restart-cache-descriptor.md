# Exact-generation restart descriptor

This internal shadow experiment extends the [metadata shadow](restart-metadata-shadow.md)
under [issue #155](https://github.com/cupidthecat/cupidcoin/issues/155).
The [restart-authority proposal](restart-cache-authority.md) remains open.
The descriptor supports an explicit exact-generation metadata import in
addition to the shadow comparison. The import uses an independently
retained digest and still performs ordinary full startup validation.

## Capture and comparison

The experiment requires ordinary unanchored indexed schema-v3 startup with
disk-selected state. The owner index is not available in resident mode.
Both operations use the existing owning metadata shadow session and pinned
primary snapshot. They leave the original 520-byte metadata shadow format
unchanged.

Capture checks every primary arrival against the verified metadata entry
and obtains each block root through the process-local root authority.
The primary arrival sequence and root cardinality must match the published
generation. The complete entry and active metadata trees are traversed.
Active bindings must follow the verified ancestry from genesis to the
selected tip. The selected coin and transaction-history tree is compared
against SQL, then every owner leaf is authenticated and matched against
the selected tree. The independently checked owner count and canonical
owner/outpoint keys establish complete coverage.

The root-map transcript commits genesis (with its empty root) and every
non-genesis block/root pair in accepted arrival order. For zero-based
ordinal `i`, using existing tagged SHA3-384:

- `D0 = H("CupidCoin/restart-root-map/start/v1", genesis || zero_hash)`
- `D(i+1) = H("CupidCoin/restart-root-map/record/v1", Di || LE64(i) || id || root)`
- `map = H("CupidCoin/restart-root-map/end/v1", DN || LE64(N))`

This transcript is reproducible in bounded working memory but does not
permit authenticated point queries without scanning the sequence. A
directly queryable block-to-root tree, its persistent node inventory, and
independent import of owner and selected-tree nodes are still needed for
cache reuse.

The capture API returns canonical bytes. A combined export returns those
bytes and writes the original metadata artifact under the same snapshot.
The caller may independently
retain `tagged_hash("CupidCoin/restart-cache-descriptor/v1", bytes)`.
The comparison API requires that separately supplied digest, verifies the
encoding and digest, recaptures all bindings under one pinned snapshot,
and compares the existing metadata artifact with its disposable import.
It rejects an older or conflicting generation even when the selected tip
is unchanged. It does not validate a newer suffix against an older
descriptor. A valid old primary and old descriptor still agree if no
newer reference was retained independently.

The CLI writes the artifact and descriptor as separate exclusive new files.
It checks each file's flush, synchronization and close, followed by
synchronization of its parent directory. It prints the descriptor digest
only after both publications succeed. An interrupted or unsuccessful
export can leave new files, and the pair is not an atomic publication.
Keep the last independently retained digest until the new export succeeds;
use new destinations for retries. Local synchronization does not provide
independent retention or automatic freshness. No startup checks, consensus,
defaults or primary schema have changed.

## Verified metadata startup import

`VerifiedMetadataRestart` is an optional final argument to the Node
constructor and Chainstate::load. It supplies the artifact path, canonical
descriptor bytes, independently retained digest, and explicit nonzero
node and file-byte limits. It requires existing schema v3, indexed
metadata, disk-selected state, and no restart anchor or omitted-body
policy. Ordinary opens continue to reconstruct the metadata index.

The descriptor's encoding, retained digest and configured network,
parameters and genesis must agree. The pinned primary snapshot must
have the exact selected tip and accepted-arrival count. The artifact's
existing version-one header must match the complete metadata binding.
Its strictly ordered unique frames are inserted directly into the
unpublished, file-backed metadata workspace in bounded batches. Before
any lookup uses those roots, traversal authenticates every dependency,
incoming prefix, leaf domain and complete ordinal range. Shared
dependencies cannot occur within a tree at incompatible prefixes or
across these trees with different leaf domains. The number of reached
nodes must therefore equal the declared and stored inventory. This
checks for missing and unreachable nodes without constructing a second
index.

The ordinary unanchored history replay still reads and validates every
canonical body and undo, including losing branches and input signatures.
Before imported metadata can supply a parent's validation ancestry,
the parent must already be in the independently derived root authority
(or be configured genesis). Every replayed entry and arrival ordinal
must exactly match the import. The selected active ancestry is checked
against every active-height binding, with exact exhaustion. The restart
prefix and root-map transcripts are recomputed from the checked records
and derived roots. Selected state and SQL comparison, root cardinality,
primary structure and coins-index checks remain. The owner index is
rebuilt from selected state, then every owner dependency and the bound
owner root/count are checked. Only the successfully verified private
index can become the Node's published metadata index.

Failed import or replay discards the candidate workspace. An explicit
input mismatch never falls back to ordinary startup. A user may open
without the option to independently verify the primary database.
An intact newer suffix also rejects this exact-generation option; suffix
reuse is not implemented. A descriptor for an old primary still agrees
with it when no newer independent digest has been retained.

`StartupStorageReport::metadata_nodes_imported` counts the imported
nodes on a successful open; it is zero on ordinary startup.
Integration fixtures trace SQL and require one metadata workspace, one
insert per imported node, no path-copy deletions, and no shadow spool.
They compare selected state, complete arrivals and metadata, and exercise
live reorganization, copied leases, collection and independent verify.
Malformed and forged artifact cases reject before publication, including
a late corruption after private batches commit. A reminted block with an
invalid signature in an inactive branch is rejected by consensus replay,
and a future parent cannot supply validation ancestry. These tests
establish actual index reuse, not a startup speedup. Root authority and
owner workspaces are still rebuilt; full history and primary checks
remain.

## Version-one encoding

Exactly 640 bytes, no optional fields, trailing bytes or native padding.
All integer fields are unsigned little-endian. Hash and work bytes use
the existing canonical byte order. Unknown format, validation-rules,
hash-domain or primary-schema versions reject. The validation-rules field
identifies this local descriptor's checked capture contract, not a new
consensus activation.

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 8 | ASCII `CPRCDS01` |
| 8 | 4 | Format version, 1 |
| 12 | 4 | Encoded length, 640 |
| 16 | 4 | Validation-rules version, 1 |
| 20 | 4 | Primary schema, 3 |
| 24 | 4 | Supported test-network identity |
| 28 | 4 | Hash-domain version, 1 |
| 32 | 48 | Parameter commitment |
| 80 | 48 | Genesis ID |
| 128 | 8 | Accepted arrivals `N`, excluding genesis |
| 136 | 48 | Existing restart-prefix digest |
| 184 | 48 | Block-to-root transcript digest |
| 232 | 48 | Selected tip |
| 280 | 8 | Selected height `H` |
| 288 | 64 | Selected cumulative work |
| 352 | 48 | Selected coin/history tree root |
| 400 | 8 | Selected coin count |
| 408 | 8 | Selected historical transaction-ID count |
| 416 | 48 | Metadata entry root |
| 464 | 8 | Entry count, `N` |
| 472 | 48 | Metadata arrival root |
| 520 | 8 | Arrival count, `N` |
| 528 | 48 | Metadata active-height root |
| 576 | 8 | Active count, `H+1` |
| 584 | 48 | Owner tree root, bound to selected root and tip above |
| 632 | 8 | Owner coin count, equal to selected coin count |

The decoder checks count relationships, supported networks, empty-root
conventions, selected height/genesis consistency and nonzero identity
fields. Those structural checks cannot establish that a nonempty hash
actually names a valid dependency; the comparison with the verified
generation is required.

The original metadata artifact carries the actual metadata node inventory
and is authenticated by its comparator and the startup import. Other
domains have bindings only. Until those domains have independently
verified persistent inventories and an accepted lifecycle, neither this
format nor the metadata artifact provides a complete restart cache.
