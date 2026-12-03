# Testnet-v1 profile

`--network testnet-v1` selects a versioned proof-of-work chain for valueless
test coins. The CLI accepts the built-in parameter set. Nodes that use
different rules need a new profile and identity.

| Parameter | Value |
| --- | --- |
| Network identifier | `0x43555054` |
| Genesis time | `1796292000` (2026-12-03 10:00 UTC) |
| Genesis nonce | `341` |
| Genesis identifier | `000bbe49ac64ac8d2bf7ed1b6bf4738ffd51969c060c2958528e7b5c13f0cec818e4b9561c077147527fe22feb93f3cf` |
| Proof-of-work limit | `0x2f100000` |
| Height-one target | `0x2f010000` |
| ASERT half-life and target spacing | 3,600 and 60 seconds |
| Median-time window and maximum future offset | 11 ancestors and 120 seconds |
| Initial subsidy and halving interval | 50 test coins and 21,000 blocks |
| Coinbase maturity | 12 blocks |
| Address and data directory | `cpt1…` and `cupidcoin/testnet-v1` |

The limit and height-one target require about 4,096 and 65,536 hash trials
in expectation. These values let CPU miners start a low-participation test
chain. The 60-second target and 12-block maturity let node and wallet
operators exercise spending after roughly 12 minutes at the target cadence.
The 3,600-second half-life corresponds to 60 target intervals. A 120-second
change in a parent's timestamp at fixed height multiplies the ideal next
target by about 1.023 before compact rounding and clamping. Sustained miner
behavior, clock disagreement and bootstrap delays can move observed results
away from these calculations. [ASERT specification](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/)

This chain uses the absolute height-one schedule throughout, with no
timestamp-triggered minimum-difficulty exception or privileged signing key.
Those features solve different problems in Bitcoin Testnet 4 and Signet.
[BIP 94](https://bips.dev/94/) · [BIP 325](https://bips.dev/325/)

## Genesis and replay boundaries

Genesis has an empty body and no spendable outputs. Its root field holds the
SHA3-384 digest tagged `CupidCoin/testnet-v1/rules/v1`. This digest uses the
following fields in order, all fixed width and little endian.

| Fields | Width in bytes |
| --- | ---: |
| Network identifier, difficulty limit | 4 each |
| Genesis timestamp, target spacing, ASERT half-life | 8 each |
| Height-one compact target | 4 |
| Halving interval, maturity, future allowance, initial subsidy, units per coin, maximum amount | 8 each |
| Signature scheme identifier | 2 |
| Public key bytes, signature bytes, maximum transaction bytes, maximum block bytes, maximum inputs, maximum outputs, maximum block transactions, maximum block signatures, median-time window | 8 each |

The block version, serialization, ASERT anchor rule and signature semantics
are part of the versioned protocol. The committed digest is
`124c0e48212b4c97080a17c8ec2e2b8bbfc47fb74d93e7c1bf09f6e6a0877d539d9fe63e720a172407b5b5a1bd732b26`.
The node checks the pinned genesis identifier and proof at startup. Peer
greetings and the chain database bind the genesis, while transaction
authorization binds the network identifier. Later block roots commit to
their transaction witnesses as usual.

The encrypted HD wallet has its own `CUPHDT` version-one identifier and
`CupidCoin/testnet-v1-wallet-root/v1` HKDF salt. It uses the same suspension
and recovery procedures as the private wallet. Start with a new vault for
this profile and keep independent records of issued addresses for recovery.
The [local RPC interface](local-rpc.md) binds wallet queries, preparation and
submission to the testnet-v1 network and genesis.

## Validation and operation

The wallet CLI fixture checks the genesis bytes against an independent
encoder, checks the first mining target, and rejects cross-network storage,
block import, peer handshakes, offline requests and wallet files. It mines
test funds, synchronizes separate TCP processes, signs and confirms a
payment, restores a suspended backup, scans history and spends again after
explicit recovery. The [node guide](../test-node-guide.md) gives local
commands. See [issues #6](https://github.com/cupidthecat/cupidcoin/issues/6)
and [#7](https://github.com/cupidthecat/cupidcoin/issues/7) for public
qualification.

Versioned Linux previews and a public IPv4 seed are available. The [public
wallet exercise](public-testnet-wallet-2026-12-03.md) records a paced chain
from genesis to height 14, a confirmed offline-signed payment, and recovery
from an encrypted backup. Independent operators can use the [Linux operator
guide](../deployment/testnet-v1-linux.md) to join. A [local mining
worker](mining-worker.md) can refresh work while its node continues serving
peers and synchronize its submissions with changes to the selected tip.
