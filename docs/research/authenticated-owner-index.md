# Authenticated owner queries

Disk-selected operation derives a private owner index while checking the selected primary tree at startup. Wallet queries then visit the requested owner's authenticated range and compare it with the existing SQL owner index. They do not enumerate unrelated UTXOs. This changes a local derived representation, not the persistent schema or any consensus, network, economic, or RPC parameter.

**Subsequent implementation — issue #151.** Commit `1faee1546e511a0e518fd0f0726521a15dfeac64` adds explicit idle collection of obsolete owner and metadata paths. Owner collection preserves the complete current selected tree; metadata collection also preserves every live snapshot lease. [Private index collection](private-index-collection.md) describes that operation and tracks its separate qualification. The check counts and measurements below remain evidence for the earlier owner-index implementation.

## Authority and encoding

The index is a compressed binary radix tree with content-addressed nodes. Each leaf key is the 48-byte owner commitment followed by the canonical 52-byte outpoint. The leaf contains the canonical 67-byte coin value. A decoder checks that the value's owner matches the key, the outpoint is valid, and the coin encoding is canonical. Output indices fit in one byte under the existing `MAX_OUTPUTS <= 256` invariant, so the little-endian index encoding preserves `OutPoint` order.

Internal nodes contain a masked key prefix, its bit length, and two distinct nonzero child hashes. Child traversal verifies the parent's prefix and extends it by the selected branch bit. The empty root is all zeroes. The node domain is `CupidCoin/owner-coin-index-node/v1`, distinct from the primary branch tree. The private in-memory publication contains only the owner root, selected tip, primary root, and coin count. A query must match all three selected-state fields.

These commitments authenticate both presence and absence. A query follows the owner's prefix until it reaches the corresponding subtree or a verified prefix mismatch. It visits every leaf of a matching owner subtree in outpoint order. A missing referenced node or an invalid encoding is a storage error; a failed SQL lookup never establishes absence. Well-formed extra scratch nodes remain unreachable unless their hash is already committed by the private root.

The independently authenticated sequence is merged with `coins_by_owner`. Each consumed coin must match the next SQL row exactly. A complete traversal also requires SQL exhaustion, including when the owner has no coins. An early stop verifies the consumed prefix and reports that traversal is incomplete; it makes no completeness claim for an unread suffix.

## Startup and publication

Startup uses the primary tree and the existing SQL materialization check as the independent source. It inserts one streamed coin at a time and checks the resulting cardinality against the source's count. The private builder commits in batches of 256 coins and removes superseded path nodes. The completed build has one compact tree with `2N - 1` reachable nodes for `N > 0` coins. No selected owner root is exposed before the complete source has passed validation.

For a selected transition, the source tip and primary root must equal the existing owner publication. Preparation applies the validated disconnect deltas in reverse, then the connect deltas and the candidate delta forward. Every removal requires the exact authenticated previous coin; every insertion requires authenticated absence. A same-outpoint coin whose height changes across forks is therefore removed and reinserted with its exact new metadata. The primary validator remains responsible for global outpoint uniqueness across different owners.

Preparation begins after the policy callback and the primary-root and affected-row checks succeed. It commits the scratch transaction before the primary database's COMMIT. The old owner root remains published throughout preparation. Only after primary acknowledgement does a nonthrowing assignment publish the new owner root, tip, primary root, and count. Ordinary policy and preflight failures leave the previous publication usable and support retry. After owner preparation, root-authority publication and primary COMMIT both require reopening on failure. Scratch corruption and scratch transaction failures also require reopening. Reopen rebuilds the index from whichever primary state actually became durable.

## Resource bounds and remaining work

The workspace is a private file-backed SQLite database with a 1 MiB page-cache target, spill enabled, and memory mapping disabled. Configuration is checked at open; an SQLite build that forces temporary databases into memory is rejected. Tree paths have at most 800 bits. Update memory does not grow with unrelated coins or the number of previously processed reorganization deltas: each delta is consumed before the next one is loaded.

For an owner with `M > 0` coins, traversal reads at most 384 owner-prefix ancestors plus its `2M - 1` subtree nodes. An absent owner needs at most 385 authenticated node reads; an empty global tree needs none. The bounds are independent of unrelated UTXO count. A caller may stop earlier. Each read is charged before it begins, and existing payment/watch budgets still apply. Charge and consumer exceptions propagate without invalidating the index or changing its publication.

Live updates retain obsolete immutable path nodes until explicit idle collection or reopen. Collection removes only nodes outside the authenticated current tree; freed pages can be reused without guaranteeing physical file shrink. Reopen still discards the workspace and builds a compact selected tree. Collection is not automatic and cannot reclaim paths during a single active deep reorganization. The page-cache target and owner-range query bounds do not establish a total node-memory bound or provide historical pruning. The [combined reorganization path](bounded-reorganization-preparation.md) addresses suffix vectors separately. Temporary storage carries no cross-restart authority and requires no migration procedure.

## Validation

The focused tests are in `tests/owner_coin_index_tests.cpp` and `tests/disk_selected_tests.cpp`. They compare complete owner ranges with independent fixtures; require exact, unchanged read counts as unrelated state grows from 64 to 25,000 coins; check absence and early stops; and exercise exact and exhausted caller budgets. They also cover missing and modified scratch nodes, unreferenced extra scratch leaves, missing and extra SQL rows, delta preconditions, same-owner/outpoint fork metadata, final-coin removal, policy refusal, scratch preparation/commit failures, nonallocating publication after WAL acknowledgement, primary commit veto, lost WAL acknowledgement, and reconstruction on reopen. A primary-read fault after policy preparation must permit immediate retry. A second guard denies any primary-root read after the owner scratch commit, so future changes cannot add an unguarded failure between preparation and publication.

The implementation lives in `src/owner_coin_index.cpp`. `src/chainstate.cpp` supplies the verified startup stream, the validated transition suffix, and the selected SQL snapshot. The primary `persistent_branch_tree` encoding and root authority are unchanged.

The December 3, 2026 qualification used GCC 13.3.0 in Release mode, OpenSSL 3.5.10, and SQLite 3.54.1 under WSL Ubuntu. All 16 selected storage, consensus, and wallet suites passed in 14.43 seconds with two CTest workers. The owner-index suite passed 173 checks in 2.14 seconds; the disk-selected integration suite passed 715 checks in 1.29 seconds. The new commit-order guard was also run against the previous ordering in an isolated source copy, where it rejected a primary-root read after owner preparation. The corrected source passed that guard and the immediate-retry check.

The owner-index component fixture kept three coins under one owner and increased unrelated coins. SQLite reported the following workspace sizes after construction:

| Total coins | Retained nodes | File bytes | Page-cache bytes after queries | Reads for three owned coins | Reads for absent owner |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 | 127 | 45,056 | 52,752 | 6 | 2 |
| 25,000 | 49,999 | 14,151,680 | 1,075,472 | 6 | 2 |

These measurements concern this derived index and these fixed fixtures. Page-cache use is not total process memory, and file size does not include the primary database, root authority, metadata index, or retained live-update paths.
