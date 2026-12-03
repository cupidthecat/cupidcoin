# Offline mining work exchange

The `mining-work` command uses the existing mining-only Unix RPC. It exports the
nonce-zero header retained by a running node, lets other processes or machines
search disjoint portions of its 64-bit nonce space, and submits a proof through
the node's usual acceptance path. No wallet key or RPC credential is in either
file. It works with the existing regtest, private-test and testnet-v1 profiles.

Start a test node using an explicitly selected reward address for its profile:

```sh
cupidcoin --network regtest --datadir ./node run --mine-to ADDRESS
cupidcoin --network regtest --datadir ./node mining-work fetch work.bin
cupidcoin --network regtest mining-work inspect work.bin
cupidcoin --network regtest mining-work search work.bin JOB PARENT 0 1000000 proof.bin
cupidcoin --network regtest --datadir ./node mining-work submit work.bin proof.bin JOB PARENT
```

Use the independently reviewed job and parent hashes from the fetch report for
JOB and PARENT. Review the node's selected tip and configured payout separately.
A header commits to the ordered transaction witnesses but does not disclose the
transactions or prove the payout. A remote worker cannot fully validate the
block from this file. Do not trust a hash supplied only by the same untrusted
party that supplied the work file.

Each search takes 1 to 10,000,000 attempts. The inclusive final nonce must fit in
a uint64. Assign different workers disjoint ranges of the *same* job; changing
the job changes the search space. The command reports attempts and milliseconds
and writes a proof only on success. Use a fresh destination each time; an existing
file is never overwritten. A miss returns `found:false` and leaves the destination
untouched. Nonce values are decimal strings in JSON so clients using binary64
numbers need not round a 64-bit integer. A new template or changed selected
parent can make previously issued work stale. Submit does not fetch a fresh job,
automatically retry, or mine another block. After an uncertain acknowledgement,
inspect the chain before retrying. A successful acknowledgement records the
exact solved block; it does not guarantee that it remains selected after a reorg.

## File format, version 1

All hashes are 48 bytes in the same byte order as their displayed hex. Integers
use unsigned little endian. Both formats require exactly the specified size;
there are no optional or variable length fields.

| Work file (188 bytes) | Bytes |
| --- | ---: |
| ASCII CUPWRK01 | 8 |
| Genesis block ID | 48 |
| Canonical nonce-zero block header | 132 |

| Proof file (112 bytes) | Bytes |
| --- | ---: |
| ASCII CUPPRF01 | 8 |
| Genesis block ID | 48 |
| Job ID (nonce-zero block ID) | 48 |
| Solved nonce | 8 |

The header layout is version u32, network u32, previous hash, Merkle root,
timestamp u64, compact target u32, height u64, nonce u64. The job and solved IDs
use the existing domain-separated SHA3-384 block hash: hash the u32 little
endian byte length of the ASCII tag `CupidCoin/block/v1`, the tag, and the header.
Interpret the digest and expanded target as unsigned big-endian values; a
digest at or below the target is a proof. The work parser rejects noncanonical
targets, a target exceeding the profile limit, a nonzero nonce and wrong
network/genesis. The node independently checks the retained job and full block
before acceptance. A work file is not a signature or a trusted consensus record.

## Design comparison

[BIP 22](https://bips.dev/22/) exposes full Bitcoin block templates and work
identities. [BIP 23](https://bips.dev/23/) adds optional search-space constraints,
mutation capabilities, proposals and share targets.
[Stratum V2 mining protocol](https://stratumprotocol.org/specification/05-mining-protocol/)
defines channel-scoped jobs and allocation of extranonce space to downstream
miners. CupidCoin's first offline exchange keeps the current immutable template
and partitions only its native 64-bit nonce field. This avoids introducing
Bitcoin's different header, target and coinbase conventions.

This is file interoperability for full-target solo work. It does not allocate
ranges automatically, implement an authenticated remote transport, distribute
shares, manage payouts for pools, provide job notifications, or expose full
templates for independent transaction selection. The same node operator controls
the payout and transaction selection. Remote pool operation and decentralized
job selection need separate protocol and security review.
