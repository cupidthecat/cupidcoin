# Development work

The current milestone is a usable local regtest core. A public testnet needs further protocol decisions and engineering. Mainnet is not enabled by a build flag or a hidden runtime option.

## Decisions for the project owner

| Decision | Current public proposal | Effect |
| --- | --- | --- |
| Supply and subsidy | 21-million range limit, 50-coin initial reward, halvings every 210,000 blocks | Defines issuance; the exact integer schedule is slightly below the range limit |
| Block cadence | 600-second target | Affects confirmation latency, propagation tolerance and annual issuance timing |
| Initial distribution | All spendable issuance earned through mining, no premine or reserved allocation | Determines whether launch includes a separate allocation rule |

The independent questions are economic policy, cadence and distribution. Changing one should not silently change the others. If the cadence changes, choose the halving interval deliberately to retain either the intended calendar schedule or the block-count schedule.

## Public testnet engineering

1. Specify and review the public proof-of-work policy, initial difficulty, genesis commitment, timestamp rules and adjustment behavior under low or changing hashrate. The current fixed easy target is only for local testing.
2. Add inventory and headers-first synchronization, block locators, bounded orphan handling, peer scheduling, multiple peers and restartable downloads. Replace the all-history localhost transport before introducing public peers.
3. Persist the reversible ledger changes used by the current in-memory reorganization engine. Add a disk-backed UTXO store, indexes, bounded caches and pruning; eliminate full-chain replay on ordinary startup. Benchmark adversarial workloads and long histories.
4. Specify fee and mempool policy, eviction, unconfirmed ancestry and transaction replacement if wanted. Measure signature validation on modest hardware before changing block limits.
5. Extend the encrypted single-key test wallet and its backup, restore and migration commands with address rotation, a defined seed/derivation scheme, isolated signing, transaction history and a usable GUI. Review side-channel exposure and key import/export behavior.
6. Publish complete positive and negative consensus vectors, expand NIST key-generation/signature coverage, and verify signatures with a second independent implementation. Run sustained multi-node and crash-injection testing.
7. Complete independent cryptographic and consensus review, dependency/errata review, reproducible binary builds and release procedures. Document remaining findings and how upgrades are activated.

## Scope beyond the first payment rule

Multisignature, general scripts, smart contracts, confidential transactions, light-client proofs, mining pools, hardware wallets and automatic algorithm migration are not implemented. Each needs its own specification and acceptance criteria. A possible SLH-DSA authorization type should be evaluated as a separate consensus proposal, with a migration path for existing funds.
