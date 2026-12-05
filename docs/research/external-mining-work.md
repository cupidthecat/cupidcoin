# Offline mining work exchange

The `mining-work` command uses the existing mining-only Unix RPC. It exports the
nonce-zero header retained by a running node, lets other processes or machines
search disjoint portions of its 64-bit nonce space, and submits a proof through
the node's usual acceptance path. No wallet key or RPC credential is in either
file. It works with the existing regtest, private-test and testnet-v1 profiles.

Workers who need to review the payout and transaction set can export the
complete block from the same retained job:

```sh
cupidcoin --network regtest --datadir ./node mining-work fetch-template template.bin
cupidcoin --network regtest mining-work inspect-template template.bin
cupidcoin --network regtest mining-work review-template template.bin JOB PARENT ADDRESS ATOMS work.bin
```

The offline inspector recomputes the Merkle commitment and reports the ordered
transaction and witness IDs, payout address and integer payout in atomic units.
Use independently established job and parent hashes and the agreed address and
amount (for example, 5000000000 atoms for 50 test coins). The review command
requires one payout to that address for exactly that amount. It creates the
same header-only work format used by `search` and `submit`. Empty coinbases can
be inspected, but cannot satisfy a review requiring a payout. No file is
overwritten. The template discloses public transaction data, not wallet keys.

The review establishes that the disclosed body and payout match the chosen
header. It does not establish the parent's chainwork, the required difficulty,
input availability, authorization, or whether the reward is allowed by
consensus. Those checks require independent chain state. The submitting node
still validates the complete solved block. Miners selecting transactions
independently should operate their own full node.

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

## Independent proof creation and block submission

An external hashing program can return a decimal nonce instead of implementing
the proof file format. Use the job and parent identities established during
template review:

```sh
cupidcoin --network regtest mining-work prove work.bin JOB PARENT NONCE proof.bin
cupidcoin --network regtest mining-work seal-template template.bin proof.bin JOB PARENT block.bin
cupidcoin --network regtest --datadir ./independent-node import-block block.bin
```

`prove` checks the work profile, job, parent, unsigned 64-bit nonce and proof
target before publishing a proof. `seal-template` checks the complete template,
the reviewed identities and the proof before writing a canonical solved block.
Both commands run offline, leave existing files untouched and report the job,
block ID, height and decimal nonce. The solved block uses the existing canonical
block encoding, without a mining file prefix. Neither command validates ancestry,
transaction authorization or the consensus reward against a chain state.

An independent full node can import the block and validate it against its own
chain, even after the issuing service stops or replaces its retained template.
The independent node must already have the parent. Acceptance and selection
remain subject to the ordinary consensus rules. The exported block preserves
the reviewed template's transactions and reward address; exporting it does not
change the payout or grant authority to spend it.

## Coordinated nonce ranges

Several local workers can request separate portions of the retained job. The
node operator starts the mining-enabled service as above. Each allocation
publishes the ordinary work file and reports the job, parent, `epoch`, `first`
and `count` in JSON. Keep this report with the file when distributing work to
an external hashing program or machine.

```sh
cupidcoin --network regtest --datadir ./node mining-work allocate work.bin
cupidcoin --network regtest --datadir ./node mining-work fetch-template template.bin
cupidcoin --network regtest mining-work review-template template.bin JOB PARENT ADDRESS ATOMS reviewed.bin
cupidcoin --network regtest mining-work search reviewed.bin JOB PARENT FIRST COUNT proof.bin
cupidcoin --network regtest --datadir ./node mining-work submit-range reviewed.bin proof.bin JOB PARENT EPOCH FIRST
```

Use the identities and interval from the allocation report. If the separately
fetched template differs from the allocated job, discard the range and obtain
another allocation. An external hashing program can also use `prove` to encode
its nonce. The submission checks the proof, job and parent as before, and both
the CLI and node check range membership. The node additionally checks that the
range was issued for the current epoch. A stale reply is explicit; a missing
acknowledgment still requires checking the chain before retrying. The job and
proof formats remain unchanged. `seal-template` remains available if the issuing
service is no longer available.

Each allocation contains 1,048,576 consecutive nonces and starts at a multiple
of that size. The node advances its cursor for every issued range, even when
the caller discards it, loses the reply or cannot publish the work file. The
cursor never rewinds during the runtime, including after a job change. A node
restart starts a new cursor and generates a new epoch, so nonce work can be
repeated after restart if the same header returns. The server rejects old
epochs. The epoch is public lifecycle metadata; the Unix socket authenticates
only the effective local UID. All processes running under that UID can submit
issued ranges. Do not mix this interface with uncoordinated legacy workers on
the same template if avoiding duplicate hashing matters.

The [local protocol](mining-worker.md#coordinated-mining-ranges) uses two
additional version-one operations. It has no remote listener, per-worker
credentials, share difficulty, pool payout or accounting protocol.

## File format, version 1

All hashes are 48 bytes in the same byte order as their displayed hex. Integers
use unsigned little endian. Work and proof files require exactly the specified
size; there are no optional or variable length fields.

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

| Full template file (up to 4,194,360 bytes) | Bytes |
| --- | ---: |
| ASCII CUPTPL01 | 8 |
| Genesis block ID | 48 |
| Canonical nonce-zero block, including all transactions and witnesses | Up to 4,194,304 |

The same-UID RPC version-one operation 16 accepts the existing network and
genesis request body and returns the canonical block. It shares the cached job
and refresh rules with operation 11 (header). Only operation 16 can receive a
block-sized reply; the legacy header and proof limits stay unchanged. The local socket
serves one request at a time with the existing five-second deadline and
64 KiB transport quantum. Template encoding and verification are synchronous
bounded work; the deadline does not interrupt CPU or storage work.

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

This is interoperability for full-target work, with optional allocation through
the local Unix socket. It does not implement an authenticated remote transport,
distribute shares, manage payouts for pools, or provide job notifications. Full template
disclosure allows workers to reject a job with an unexpected payout or
transaction set. The node operator still selects the transactions and payout.
[Stratum V2 job declaration](https://stratumprotocol.org/specification/06-job-declaration-protocol/)
provides a separate mechanism for miners to propose their own transaction set.
Remote pool operation and decentralized job selection need separate protocol
and security review.
