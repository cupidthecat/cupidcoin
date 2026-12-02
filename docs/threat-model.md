# Threat model

This model describes the local regtest implementation. It records which boundaries the code checks and which assumptions still need engineering or review before a public network. The [whitepaper](whitepaper.tex) specifies the protocol; [validation.md](validation.md) records executed checks.

## Assets and trusted components

The assets are signing keys, the owner's ability to recover those keys, the accepted transaction history, monetary conservation, and a node's ability to make progress without exhausting its resources. Accepted history includes losing branches because they may later accumulate more work.

The node trusts its operating system, process memory, compiler and runtime, installed cryptographic provider, and the storage implementation's documented durability behavior. A process running with the owner's privileges can read unlocked secrets or replace local files. Database checksums and wallet encryption do not protect an already compromised running process. The current wallet requires an intact encrypted backup and its passphrase; it has no independent mnemonic recovery path.

The production cryptographic dependency is OpenSSL. SQLite supplies local transactional storage. The independent ML-DSA implementation used for interoperability tests is linked into test executables only. Dependency pinning establishes which sources were tested; it does not establish that those sources, their build toolchain, or distributed binaries are free of defects.

## Boundaries enforced by the current implementation

| Boundary | Attacker-controlled input | Enforced behavior and relevant code |
| --- | --- | --- |
| Decoding | Counts, lengths, versions, amounts, witness bytes and trailing data | Canonical decoders reject unsupported or excessive representations before accepting an object. See [codec.cpp](../src/codec.cpp). |
| Transaction authorization | Inputs, signatures, public keys, outputs and transaction metadata | Every input binds the complete unsigned transaction, input index and all spent outputs under the fixed network and signature context. Ownership, maturity, duplicate-input and checked-value rules apply. See [consensus.cpp](../src/consensus.cpp) and [crypto.cpp](../src/crypto.cpp). |
| Block selection | Candidate bodies, timestamps, claimed targets and competing branches | Independent validation checks the branch's required target and transactions; exact cumulative work selects the tip. Equal work preserves the current tip. See [pow.cpp](../src/pow.cpp) and [chain.cpp](../src/chain.cpp). |
| Peer framing | Message types, declared payload lengths, checksums and message order | The transport bounds each message before payload allocation, validates the full advertised header page before downloading bodies, and accepts a body only through core consensus. See [network.cpp](../src/network.cpp). |
| Durable state | Interrupted writes, corrupt rows and incomplete migration metadata | A single database transaction records accepted blocks and derived state. Required authoritative storage cannot be recreated from the obsolete journal. Ambiguous commit failures make the live node unavailable until reopened. See [chainstate.cpp](../src/chainstate.cpp). |
| Wallet files | Wrong passphrases, altered headers/ciphertext, malformed lengths and unsafe paths | Fixed Argon2id costs bound decryption work, AES-GCM authenticates the header and ciphertext, and file publication checks owner control and overwrite conditions. See [crypto.cpp](../src/crypto.cpp) and [storage.cpp](../src/storage.cpp). |
| Mempool policy | Valid payments competing for bounded space | Confirmed-input admission reserves inputs, compares fee rates exactly, and validates a replacement candidate before evicting lower-rate entries. This eviction policy does not allow replacement of a conflicting spend. See [node.cpp](../src/node.cpp). |

These boundaries do not turn a peer, a stored database, or a successful test run into an authority over consensus. A database accepted through ordinary cached startup must come from trusted local operation. Loading a third party's database as already validated history is unsupported. Full verification checks retained block bodies, while reindex requires readable canonical bodies and intact migration and parameter metadata.

## Adversarial work and availability

A peer may supply valid proof of work while trying to consume memory, storage, bandwidth or validation time. Per-frame limits and header-first checks constrain individual inputs. The active-height index removes full-chain temporary allocations from greetings and page construction. A sparse ledger view removes full-ledger copying from ordinary block validation and active-tip acceptance, but side-branch reconstruction and mining-template selection retain separate copies. The index no longer retains complete block bodies or witnesses; disk reads return owned bodies and restoration streams one record at a time. Headers, transaction history, ledger state and undo records still grow in memory. Reorganization recovery also collects disconnected transactions before committing. These improvements do not establish bounded total node resources.

Body reads check canonical encoding and identity against stored and loaded-index digests. A coherent change to a body and its database checksum after startup still disagrees with the retained digest. These checks assume the running index is intact; they do not authenticate an attacker-controlled database at startup. A reorganization reads its disconnected bodies before the commit boundary, so missing or corrupt recovery data cannot publish a partial chain change.

Consensus coin views require an immutable backing snapshot for the entire validation call. Returned coins own their values, so another lookup cannot invalidate an input already being checked. An absent entry is an authoritative lookup result; unavailable, stale or corrupt storage must raise `CoinViewError`. Mempool filtering propagates that operational error instead of discarding the transaction as invalid. Transaction submission now uses a scoped SQLite read transaction: a metadata read pins its snapshot and verifies the selected tip before the callback. Every lookup and normal return require that the snapshot is still active. Nested views, loads and commits on the same store are rejected while it is active. Cleanup finishes before pending state can be published; an unresolved read transaction makes the store unusable until reopen. Point reads do not authenticate a rewritten database or detect every unrelated missing row, so the full startup comparison remains in place. Block acceptance and pending-state refresh continue to use the resident ledger.

An outbound synchronization now shares one block-request allowance, frame-byte counter and monotonic deadline across every connection. Defaults are 256 unknown bodies, 128 MiB of charged frames and 30 seconds. Valid frame lengths are checked against the remaining allowance before payload allocation; admitted payloads remain charged after a partial transfer. Deadline-aware socket polling prevents each blocking read or connection retry from granting a new timeout. The deadline remains cooperative around validation and persistence, so an already started acceptance unit may finish after expiry. Repeated calls and inbound service still require a node-level scheduler and resource policy for public operation.

The local transport accepts manually selected IPv4 loopback peers. It has no public address discovery, independent outbound-peer selection, public connection scheduler, encrypted session or eclipse-resistance guarantee. Checksums detect accidental frame changes; they do not authenticate a peer or encrypt traffic. Public operation needs measured node-wide work budgets and peer diversity as well as independent validation.

Proof-of-work safety assumes sufficient honest work and suitable network delivery. Post-quantum signatures do not remove majority attacks, partitions, censorship, mining concentration or a possible quantum advantage in proof-of-work search. The regtest difficulty is deliberately easy and provides no economic attack-cost evidence.

## Cryptographic assurance and migration

ML-DSA-65 and SHA3-384 are standardized constructions with distinct security assumptions. Conformance vectors and cross-implementation checks can reveal encoding, context and arithmetic disagreements. They do not establish resistance to all side channels, fault injection, compiler transformations or future cryptanalysis. The [research archive](research.md) records parameter-set alternatives and the limits of measured performance.

Unknown spending schemes fail under the current protocol. Introducing a new scheme requires specified bytes, activation behavior, interoperable tests and a way for owners to move existing funds while their original authorization is still safe. Adding a scheme does not change the protection of existing outputs. Emergency actions must not silently reassign ownership or introduce a privileged signing key.

## Evidence and release decisions

Evidence is attached to a source revision and configuration. Tests use disposable keys and regtest blocks. Sanitizer findings, negative-control failures, injected storage faults and finite vector sets must be reported with their actual scope. Internal engineering reviews are distinct from independent professional cryptographic and consensus reviews.

The outstanding public-network, wallet, release and review work remains tracked in [roadmap.md](roadmap.md). Completion of individual regressions does not close those parent requirements. The owner requires the core implementation and complete whitepaper before launch-genesis and first-public-client work, will perform the first mining, and will later designate the first transfer recipient. Permanent economics and genesis remain subject to explicit approval.
