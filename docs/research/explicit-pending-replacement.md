# Explicit replacement of a pending payment

The confirmed-input mempool has no descendants to remove when a pending payment is replaced. A local operator can replace one unexpired transaction by supplying an independently signed transaction, the pending base ID to remove, the new base ID and the exact approved absolute fee. The node verifies the signature and previous outputs against the selected coin view and checks that the two input sets are identical. The new fee must exceed the old fee, its exact signed framed-byte rate must be higher, and the fee increment must cover at least one atomic unit per new framed byte. The increment is initial local policy, not a measured relay price or a consensus parameter. The replacement takes a new admission time and position. It may not evict unrelated payments or exceed the existing count and byte limits.

Ordinary submission and peer relay still reject conflicts. The original payment remains valid for inclusion in a block if its inputs are still available. A base ID does not include the signature. The node validates the signed file independently and retains its exact canonical bytes. An operator must review the replacement's outputs, local change and fee before authorizing it. The replacement command accepts signed bytes and never needs a wallet secret.

## Offline fee preparation

Keep the original unsigned request and its independently reviewed ID. Use
the same network profile that produced the request.

```sh
cupidcoin --network testnet-v1 prepare-fee-bump original.cprq "$OLD_ID" "$NEW_FEE" bumped.cprq
```

The command authenticates the original request and derives a new unsigned
request with the same inputs, parents, recipient and payment amount. It
takes the entire fee increase from the original, separately addressed
change. When the increase consumes all change, the resulting transaction
has one output. A payment without distinct change has no funds available
for this operation. A lower or unchanged fee, or an increment smaller than
one atomic unit per new signed framed byte, is rejected. The JSON review
contains both IDs, both fees, the new signed byte count with framing and
the usual payment details. The output file uses the existing request
format and exclusive publication.

Use the usual offline signing command with the new ID, the independently
reviewed recipient, amount and fee, and the original HD change index when
applicable. Then use `replace-pending` or `rpc-replace-pending` with
the signed file and both IDs. The node checks that the original remains
pending and the replacement satisfies current local admission policy.
The preparer works without a wallet or chainstate. Its report leaves
chain status unverified. The unsigned replacement workflow follows the
established separation of preparation from signing. [Bitcoin Core offline fee bump](https://bitcoincore.org/en/doc/30.0.0/rpc/wallet/psbtbumpfee/)

## Publication and restart

The node prepares the entire bounded replacement in memory. It checks that the current `mempool.dat` exactly matches the live signed transaction bytes and that the matching `mempool.age` snapshot agrees with every live admission time. A mismatch requires reopening the node before replacement. It synchronizes the observed directory entries, then atomically stages the two fee-estimator snapshots, followed by the existing old/new age publication and pool-file replacement. The pool rename is the commit point. A failure before it leaves the original live pool and fee observations intact. A failure after it publishes the new live pool and observations without allocation, reports uncertain durability and requires checking both IDs. On restart the old or new pool can recover the matching fee and age snapshots; an interrupted write cannot mix their admissions. This does not combine the pool with the chain database in one durable transaction.

`fee-estimator.dat` version two contains the eight-byte magic `CUPFEE\x02\x00`, two entries (old then new), and a 48-byte SHA3-384 checksum in the `CupidCoin/confirmation-fees/replacement/v2` domain. Each entry holds the 48-byte pool commitment, a little-endian u32 byte length, and its existing version-one snapshot (or zero bytes when the estimator was unavailable). The maximum file size is 664,256 bytes. The reader rejects oversized, duplicate or malformed entries and checks the envelope checksum. It selects only the entry matching the recovered ordered validated pool scores, including the persisted admission times, then applies all version-one network, genesis, policy, tip and record validation. A replaced admission is a removal; only a separately tracked new ID can count as a later success. The snapshot is an observation cache, not an authority for coin validity.

Before another ordinary same-tip pool mutation, the node stabilizes a staged snapshot's directory entry and durably invalidates it as before. After a selected-tip change, the old tip commitment cannot match the new selected chain, and ordinary fee publication rewrites the current snapshot. A subsequent explicit replacement stages only the current pool and its proposed replacement. This avoids reviving an old observation when identical pool contents are later recreated. Earlier binaries may discard the version-two fee cache; remove the cache when downgrading rather than relying on its continuity.

The pool and snapshot sizes remain bounded. Preparing a replacement copies the current pool, serializes the old and proposed pool files, and holds two bounded estimator snapshots. The tests inject file and directory synchronization failures at each publication boundary. They check rejection, restart, exact signed bytes, unrelated entries, fee rate and absolute fee, and confirmation of the original payment by a valid block. These are local application failure tests, not proof of device power-loss behavior.
