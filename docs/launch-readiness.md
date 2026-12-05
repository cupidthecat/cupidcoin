# Mainnet launch requirements

Mainnet is disabled. The supported application profiles are `regtest`,
`private-test` and `testnet-v1`. Their blocks, wallets and rewards are test
data and carry no claim on future mainnet funds. The project owner has
authorized public testnet infrastructure for development. This permission
does not authorize a value-bearing network.

## Before preparing the mainnet launch

Keep the [development roadmap](roadmap.md) open until its requirements are
demonstrated on a named source revision. The core implementation and the
complete [whitepaper](whitepaper.pdf) must be ready before work begins on
the mainnet genesis, inaugural client, inaugural mining and first payment.
The test profiles can exercise generic mining, client and payment code in
the meantime.

Record the following evidence against the release candidate:

| Requirement | Evidence needed |
| --- | --- |
| Consensus and storage | Deterministic cross-compiler and cross-platform validation, crash and corruption recovery, bounded long-history operation and adversarial fork results. |
| Wallet and cryptography | Test transaction authorization, encrypted storage, key derivation and offline signing. Test custody and recovery under interrupted writes, old backups and reorganizations. |
| Network and mining | Passing regtest and private-network suites, testnet verification, partition and restart recovery. Measure the inaugural miner for the initial difficulty proposal. |
| Releases | Pinned sources, dependency inventory, signed provenance, repeatable builds, and installation and recovery tests. |
| Whitepaper | LaTeX source and compiled PDF describing the actual implementation, approved economic choices when available, reproducible measurements, references and unresolved assumptions. |

Known issues that threaten funds or consensus block launch. On December 5,
2026, the owner authorized preparing for a public launch after the local
qualification above, with sustained independent testnet operation, external
security review, and independently operated rebuilds to follow. Initial
availability and chainwork depend on the initial miner until other miners
join. Keep each deferred qualification item open and publish its evidence
as it becomes available. [Independent review scope](production-review.md)

A hosted build attestation identifies the build's origin. A second operator
can establish reproducibility by building the same source and comparing
artifact digests. Bitcoin Core's
[Guix release process](https://github.com/bitcoin/bitcoin/blob/master/doc/release-process.md)
and [builder attestations](https://github.com/bitcoin-core/guix.sigs) illustrate
how separately operated builders publish matching digests. CupidCoin's
existing double-build and hosted attestation checks precede independent
rebuilds. The
[NIST Secure Software Development Framework](https://csrc.nist.gov/pubs/sp/800/218/final)
also provides guidance for integrating release integrity and vulnerability
handling into development.

## Owner decisions and launch sequence

Once the prerequisites are met, present a proposed launch sequence and the
remaining decisions to the owner. Record each approval with its scope and the
reviewed revision or parameters. Approval to continue ordinary development,
merge a pull request, publish a testnet release or operate infrastructure is
not approval of any of the steps below.

1. Obtain explicit approval of the permanent monetary policy, distribution,
   block cadence, initial difficulty and other irreversible consensus choices.
   The baseline for qualification is an empty genesis, 50 CUP initial
   subsidy, halvings every 210,000 blocks, a 600-second target, 100-block
   reward maturity, SHA3-384 proof of work with ASERT, and transparent
   ML-DSA-65 spends. From block one, miners may claim the entire allowed
   subsidy and transaction fees. [Options and outstanding parameters](research/launch-rule-options.md)
2. Obtain explicit approval before creating, configuring, committing or
   mining the actual mainnet genesis block. Do not generate it in advance.
   After approval, independently verify the agreed genesis bytes and identity.
3. Prepare and qualify the first mainnet client against the approved rules and
   genesis. Obtain approval before activating the value-bearing network.
4. Obtain separate approval before the first mainnet mining session. The
   owner decides when to carry out that mining; subsequent participation must
   remain permissionless.
5. The owner will designate the recipient and perform the first real
   transaction. Obtain their explicit approval before preparing a transfer of
   real funds. Do not invent a recipient, sign or broadcast the inaugural
   payment on the owner's behalf. Review the actual amount, fee, destination
   and network with the owner.

No step grants the project owner or the initial infrastructure any special
consensus authority after activation. Ordinary validation, mining and wallet
use must work without the original server or a developer-controlled service.
