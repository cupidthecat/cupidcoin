# Private integration network

December 3, 2026

The executable accepts two named, fixed test profiles. Regtest remains the default, preserving its existing genesis, test vectors and directories. The private-test profile is for separately running nodes and controlled partition, mining, payment and restart fixtures. It is not a public testnet specification or a candidate mainnet launch.

| Field | Regtest | Private-test |
| --- | --- | --- |
| Transaction/header network identifier (u32) | `0x43555052` | `0x43555049` |
| Genesis timestamp (Unix seconds) | 1796169600 | 1796169601 |
| Proof-of-work limit (compact) | `0x300fffff` | Same |
| Retargeting | Disabled | Disabled |
| Target spacing (seconds) | 600 | Same |
| Retarget interval (heights; inactive) | 2016 | Same |
| Subsidy halving (heights) | 150 | Same |
| Coinbase maturity (heights) | 100 | Same |
| Future timestamp allowance (seconds) | 7200 | Same |
| Bech32m HRP | `cprt` | `cpvt` |
| Legacy hexadecimal address | `cpr1` | Rejected |
| Default data-directory suffix | `cupidcoin/regtest` | `cupidcoin/private-test` |

Both genesis blocks use the existing deterministic empty-block construction with no spendable outputs. The distinct identifier and timestamp commit to different headers. Both schedules are development fixtures; no permanent supply, initial distribution, launch difficulty or production genesis is assigned here.

The regression genesis ID remains `02a5441bc37454fc121e0a1c3a0a29410a6e1cacdd499f663be8dac4838869c41d21296d34cf4820f98b1b5dad8da02f`. The private fixture ID is `0a4411e50b429d6adcf2a2f4408c82aacac20e91ddab04ec3844152daeb9c934adc6dcc960077745ece7657130483340`. The CLI test independently encodes and hashes both headers in Python.

## Why a separate profile

[BIP 325](https://bips.dev/325/) explains why an inexpensive regression chain does not provide predictable operation when independent miners can easily produce more work. Bitcoin Signet adds a block challenge to control that behavior. CupidCoin's private fixture deliberately keeps inexpensive proof of work and has no challenge key. It can exercise reorganization and recovery without waiting for real mining intervals or introducing a privileged block signer. An isolated test lab still needs network access controls; the name is not an authentication scheme.

[BIP 94](https://bips.dev/94/) documents how testnet-specific minimum-difficulty exceptions interacted with retargeting and block timing in Bitcoin Testnet 3. The private profile retains a fixed target and does not test realistic difficulty transitions. Future public parameters need their own explicit identity, difficulty research and adversarial validation. Publishing this easy profile as a value-bearing network would be inappropriate.

[BIP 350](https://bips.dev/350/) describes Bech32m and its checksum and length rules. CupidCoin retains the existing type and 48-byte owner encoding, selecting a four-character HRP per test profile. No Bitcoin witness program or address format is implied.

## Enforcement

* The CLI resolves one explicit profile before opening storage or networking. Unknown, repeated or launch-network options fail. Default directories differ.
* Block headers, transaction signatures, transaction identifiers, frame checksums and the greeting carry or commit to the selected network. The greeting also binds the genesis. Standalone and automatic runtime relay use the selected network and genesis rather than accepting a transaction's network as a configuration source.
* The SQLite authority marker and metadata commit the genesis and full consensus parameters. The block journal binds network and genesis. Peer caches bind network and genesis independently.
* Bech32m decoding checks the expected HRP; legacy addresses remain valid only on regtest. `owner-address HASH` explicitly encodes an existing public commitment. It does not certify how the corresponding key was obtained.
* Mining and balance queries on private-test require an explicit matching address. Private-test signing and key management are not exposed by the CLI. The existing encrypted CPW format lacks a network field, and CHD version 1 derives regtest-specific keys. The CLI therefore rejects wallet, HD, offline payment-request and local RPC commands before opening a private-test data directory. The standalone and integrated RPC server APIs also reject non-regtest parameters. The node can import or relay already signed private-test transactions. Tests use ephemeral in-memory keys through the shared node API.

## Tests and remaining work

The integration fixture creates independent regtest and private-test histories with disposable signing keys. The CLI test uses three private-test node directories and separate service processes. It checks cross-profile address, storage, transaction, signature and block rejection, real TCP synchronization and relay, persisted pending activity, partition recovery, confirmation after reorganization, and bounded synchronization resumed by a third node. It also checks the [automatic relay scheduler](runtime-tx-relay.md) on the private profile, including multi-hop receipt of a recovered payment and a second live TCP submission after a receiver restarts. This is a one-host Linux test, not evidence of geographically distributed operation or resistance to sustained hostile traffic.

Private-test needs a separately reviewed, network-bound wallet format and derivation profile, authenticated wallet-client network selection, persistent wallet history and long-running multi-host tests. Public peer discovery, realistic mining and fee economics, public testnet deployment and all mainnet decisions remain separate.
