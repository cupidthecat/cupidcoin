# Public testnet-v1 payment and wallet recovery

On December 3, 2026, the public seed on `45.56.117.237:39454` advanced from
the pinned genesis to height 14. The server and a WSL 2 client used Linux
preview 2, source commit `901127c416ee22abb315bbe182f0ba4dbe08dff9`, archive
SHA-256 `6aa99c8a34fbad0399e996b2796bfd9a8ccb33b13d731290ed2c0cd985de5eb0`.
The same operator controlled both hosts. The exercise used disposable vaults
and valueless testnet-v1 coins. [Linux preview 2](https://github.com/cupidthecat/cupidcoin/releases/tag/testnet-v1-linux-preview.2)

## Payment and recovery

The operator created two encrypted deterministic wallets. Wallet creation,
address issuance, backup, request inspection and signing ran in an isolated
Linux network namespace. The recipient backup was made before any receiving
address was issued.

An outbound-only miner published its blocks to the public systemd seed with
`--announce-blocks`. The operator started one solve roughly every 60 seconds
and checked the active tip over TCP after every acceptance. Blocks 1 through
13 were coinbase-only. At height 13, a synced node prepared an offline
payment of 1.25000000 test coins with a 0.00100000 fee. The signer used the
reviewed transaction ID, recipient, amount and fee to authorize the request.
The seed acknowledged the signed transaction over public TCP. The miner
confirmed it in block 14, and the synced observer verified the recipient
balance of 1.25000000 and the change balance of 48.74900000.

- Transaction ID `b7666d5a8bea057881e19db04caf7bd2be415946696608f93f5731a6ee026735c9cdd54cc2d9bcdcbf12681797f1f44b`
- Confirmation block `00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e`

Restoring the recipient backup produced a suspended wallet. A bounded
recovery scan against the verified block 14 tip found the 1.25000000 receipt
at receiving index zero. Issuance stayed suspended, the recovery counters
stayed unchanged, and the restored vault was byte-identical after the scan.
The disposable miner and observer stopped after verification. The public
seed continued running with zero automatic restarts during the exercise.

## Chain replay and difficulty

An empty observer fetched the same history in four bounded `sync` passes.
Each pass opened a fresh process, and a separate `verify` process checked the
persisted tip. The byte column reports protocol budget charges.

| Height after sync | Blocks accepted | Stop | Charged bytes |
| ---: | ---: | --- | ---: |
| 4 | 4 | `block_limit` | 3,561 |
| 8 | 4 | `block_limit` | 3,225 |
| 12 | 4 | `block_limit` | 2,889 |
| 14 | 2 | `complete` | 7,330 |

The first block's timestamp was 9,524 seconds after genesis. Heights 1 to
14 span 784 seconds, with each of the 13 intervals either 60 or 61 seconds.
Height one used the fixed compact target `0x2f010000`. Height two used
`0x2f062f70` after the initial delay, and height 14 used `0x2f06305c`.

The exported block bytes supplied the header and body count to a Python
check. It recomputed each SHA3-384 header ID, checked its parent link and
proof against the decoded target, and computed its expected compact target
using the integer [difficulty model](../../contrib/difficulty-study.py).
The model matched all 14 targets. Block 14 contained two transactions, the
coinbase and the reviewed payment. [Public header and replay data](../benchmarks/testnet-v1-public-wallet-2026-12-03.json)

The exercise covers one paced public payment and recovery from an older
encrypted snapshot. Sustained operation with independent operators, longer
WAN partitions and wallet behavior under larger production loads remain
open. [Public testnet milestone](https://github.com/cupidthecat/cupidcoin/issues/7#issuecomment-7378985050)
