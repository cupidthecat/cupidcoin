# Development work

The current milestone is a regtest core with durable indexed state and a single owner coordinating listeners and bounded synchronization through explicit numeric IPv4/IPv6 peers. A public testnet needs further protocol decisions and engineering. Mainnet is not enabled by a build flag or a hidden runtime option.

## Launch sequence

The project owner requires the main core implementation and an implementation-accurate, complete whitepaper before work on the launch genesis and first public client. Existing regtest blocks, test-wallet payments, and automated mining fixtures exercise the core; they do not establish the first public block or allocate launch funds.

After that prerequisite is met, prepare the launch parameters and client for review. Permanent monetary policy, initial distribution, and genesis need the owner's explicit approval. The owner will perform the first mining and later designate the recipient of the first transfer. Public infrastructure authorization does not advance this sequence or remove the required security reviews.

## Decisions for the project owner

| Decision | Current public proposal | Effect |
| --- | --- | --- |
| Supply and subsidy | The owner kept both the capped halving schedule and a permanent subsidy open for study | A cap eventually leaves fees as the entire block reward. A permanent subsidy increases supply to fund part of that reward. [Comparison and assumptions](research/miner-budget-2026-12-02.md) |
| Block cadence | 600-second target | Affects confirmation latency, propagation tolerance and annual issuance timing |
| Initial distribution | All spendable issuance earned through mining, no premine or reserved allocation | Determines whether launch includes a separate allocation rule |

The independent questions are economic policy, cadence and distribution. Changing one should not silently change the others. If the cadence changes, choose the halving interval deliberately to retain either the intended calendar schedule or the block-count schedule.

## Public testnet engineering

1. Specify and review the public proof-of-work policy, initial difficulty, genesis commitment, timestamp rules and adjustment behavior under low or changing hashrate. The current fixed easy target is only for local testing.
2. Extend locator/header pages and requested bodies with inventory relay, bounded orphan handling, independent outbound-peer management, discovery and public testnet operation. Current synchronization resumes through accepted side branches and accepts explicit numeric IPv4/IPv6 endpoints. The `run` owner coordinates one listener per family and bounded outbound slots with reserved frame credit, per-peer progress, retries and graceful stop. Downloads within a pass remain sequential, and Node operations stay serial. Active-height indexing bounds per-request path work. Each pass shares block, byte and time allowances. Extend this foundation with persistent public address management and selection, measured node-wide work and bandwidth budgets, peer diversity and sustained testing across independent hosts.
3. Extend the SQLite block, UTXO, history and undo store with bounded application caches and pruning. The index retains metadata and reversible changes; complete bodies are read on demand, and startup/repair stream them. Normal startup still scans history and materializes ledger, header, transaction-ID and undo state. The immutable `CoinView` interface separates consensus lookup from concrete maps. Submission and mining use scoped SQLite read snapshots; direct extensions and competing branches validate from the selected SQLite base and prepare pending changes in one owned write transaction. Fork reconstruction checks requested rows against the resident ledger. Repeated side-branch imports can revisit the same divergent suffix. The balance command now uses one indexed owner snapshot. Coin selection still walks the resident ledger. Bound repeated fork reconstruction and extend persistent access to coin selection and recovery while preserving atomic publication and startup consistency checks. The resident base and deep-fork recovery costs remain. Preserve historical-ID rejection unless a separately reviewed protocol change replaces it. Measure long histories and adversarial reorganizations, compare database alternatives, and extend I/O failure and power-loss testing.
4. Extend confirmed-input fee-rate ordering and bounded eviction with measured relay costs, expiry, fee estimation, a dynamic admission floor, and bounded work during reorganizations. Pending replacement is now prepared before the selected chain commits, preserving live-state coherence after allocation or file errors; its file remains a separate durability boundary. Evaluate stronger pending recovery, unconfirmed ancestry and transaction replacement separately. Measure signature validation on modest hardware before changing block limits.
5. Extend the encrypted single-key test wallet with address rotation, a defined derivation scheme, isolated signing, transaction history and a usable GUI. The key API recovers existing owners from retained ML-DSA seeds, and the CLI restores encrypted backups independently of node data. Specify backup encoding, network binding, discovery and rescans before exposing wallet-wide recovery. Extend Linux publication testing to realistic power-loss and device scenarios and validate the corresponding operations on other platforms.
6. Extend the finite NIST and Wycheproof coverage and the mldsa-native interoperability tests with broader consensus vectors, additional architectures and provider-errata review. Run sustained multi-node and crash-injection testing. The independent test implementation supplies interoperability evidence; professional cryptographic and consensus reviews remain separate requirements.
7. Complete independent cryptographic and consensus review, dependency/errata review, reproducible binary builds and release procedures. Document remaining findings and how upgrades are activated.

## Scope beyond the first payment rule

Core supports offline witness inclusion proofs. A light client still needs header synchronization, a chain-selection policy and a way to obtain proofs. Multisignature, general scripts, smart contracts, confidential transactions, mining pools, hardware wallets and automatic algorithm migration each need their own specification and acceptance criteria. A possible SLH-DSA authorization type should be evaluated as a separate consensus proposal, with a migration path for existing funds.
