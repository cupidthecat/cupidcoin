# Research and protocol decisions

Research date: December 1, 2026. This document records the sources and reasoning behind the first local-regtest implementation. Economic values described as proposals are not approved launch parameters.

## Bitcoin references

| Source | Pinned revision or checksum | Use |
| --- | --- | --- |
| [Bitcoin whitepaper](https://bitcoin.org/bitcoin.pdf) | SHA-256 `b1674191a88ec5cdd733e4240a81803105dc412d6c6708d53ab94fc248f4f553` | UTXO-style ownership, hash-linked proof of work, accumulated work, fees and probabilistic confirmation |
| [Bitcoin 0.1 archive](https://github.com/0xMagnuz/Bitcoin-v0.1/tree/2c7a4c9bbb793c5029fc9363d504944b62f1ec4d) | `2c7a4c9bbb793c5029fc9363d504944b62f1ec4d` | Original transaction/block structures, input connection, difficulty and reorganization |
| [Bitcoin Core](https://github.com/bitcoin/bitcoin/tree/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f) | `5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f` | Modern monetary-range, duplicate-input, target, work and Merkle validation |

The paper's chain-selection concept becomes exact accumulated work in the implementation. Height alone does not determine the winning branch. Modern Bitcoin Core's `src/chain.cpp` and `src/pow.cpp` provide the relevant integer arithmetic; CupidCoin uses a 384-bit hash width in its numerator and target.

The original archive's `bitcoin0.1/src/main.h` and `main.cpp` explain the early design, but its transaction checks precede later inflation and duplicate-input fixes. Current `src/consensus/tx_check.cpp` explicitly identifies those historical failure modes. CupidCoin checks duplicate outpoints and every monetary aggregate before changing its ledger.

Bitcoin Core's `src/consensus/merkle.cpp` warns new designs about the duplicate-last-leaf ambiguity. CupidCoin carries an odd node unchanged, separates leaf and internal-node hash domains, and commits the exact leaf count in its final root. [BIP 141](https://github.com/bitcoin/bips/blob/master/bip-0141.mediawiki) informs the separation between a transaction's effects and its witness bytes; the formats and network remain distinct.

## Signature and library choice

[FIPS 204](https://doi.org/10.6028/NIST.FIPS.204) specifies ML-DSA. The selected ML-DSA-65 parameter set has a 1,952-byte raw public key, a 3,309-byte signature and NIST security category 3. This category is a comparative attack-cost classification, not a literal quantum-security bit count.

The implementation uses pure ML-DSA through [OpenSSL's EVP interface](https://docs.openssl.org/3.5/man7/EVP_SIGNATURE-ML-DSA/) with one fixed application context. It signs the complete canonical transcript. It does not use old Dilithium encodings, an externally supplied internal digest, HashML-DSA, or a classical fallback.

OpenSSL 3.5.10 is the tested dependency, at source commit `938b2b47eb2a7c2d12fd0f23aa14b560249883ca`. Its [release archive](https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz) has SHA-256 `809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03`. The local bootstrap verifies that digest. The [release timeline](https://openssl-library.org/news/timeline/) and advisory history should be reviewed when updating the pinned dependency.

[FIPS 205](https://doi.org/10.6028/NIST.FIPS.205) provides the stateless hash-based SLH-DSA family. SLH-DSA-SHAKE-192s offers a different family of assumptions, but its 16,224-byte signature makes it less attractive as the first payment signature. It remains a research candidate for a separately specified future spending rule. Stateful signature schemes introduce backup and concurrency obligations that are unsuitable for this initial wallet.

The [NIST FAQ](https://csrc.nist.gov/Projects/Post-Quantum-Cryptography/faqs) permits an ML-DSA key-generation seed as an alternative private-key representation. CupidCoin delegates its PKCS#8 representation to OpenSSL; no recovery mnemonic or deterministic wallet derivation scheme is specified.

The [FIPS 204 publication page](https://csrc.nist.gov/pubs/fips/204/final) links a [potential-updates workbook](https://csrc.nist.gov/files/pubs/fips/204/final/docs/fips-204-potential-updates.xlsx), last updated July 31, 2026. The research reviewed its 12 entries. They include corrections to explanatory NTT and challenge-hash expressions, Montgomery-reduction bounds and signed representation, the `UseHint` output bound, and signing-repetition estimates. The proposed minimum cap for internal signing iterations changes from 814 to 821. NIST describes these entries as potential corrections rather than new technical requirements or already-issued official changes.

The reviewed workbook has SHA-256 `5bc93ce63bc647e6d1d456cb2d3a171426c15aca4a7a0e0edd40d08b7a34c793`. CupidCoin calls the OpenSSL provider rather than implementing these internal algorithms. Reading the errata and passing the included NIST verification case do not establish that every provider path conforms to every correction. A complete errata-to-provider review remains required before a production release.

## Hashes and quantum assumptions

[FIPS 202](https://doi.org/10.6028/NIST.FIPS.202) defines SHA3-384. CupidCoin uses its 48-byte outputs for identifiers, public-key commitments, Merkle nodes and mining. Tags are encoded with a four-byte length, so their boundaries are explicit. The new address format avoids Bitcoin's 160-bit HASH160 commitment.

[Shor's work](https://arxiv.org/abs/quant-ph/9508027), [Grover's search algorithm](https://arxiv.org/abs/quant-ph/9605043), and [Brassard, Hoyer and Tapp's collision algorithm](https://arxiv.org/abs/quant-ph/9705002) concern different mathematical tasks. Their idealized query bounds do not constitute a hardware forecast. [NIST IR 8547](https://doi.org/10.6028/NIST.IR.8547) distinguishes collision and preimage properties when discussing migration.

A larger digest does not remove a quantum advantage in finding hashes below an adjustable mining target. The [analysis of quantum attacks on Bitcoin](https://arxiv.org/abs/1710.10377) helps separate mining and signature risks. CupidCoin therefore claims standardized post-quantum authorization as a design choice, while retaining explicit assumptions about mining participation and network behavior.

## Design consequences

The initial protocol enables one typed payment rule. Every signature binds all inputs, their actual values and owners, every output, the network, metadata and the signing input's index. Unknown schemes fail. A future scheme needs activation and migration rules; it does not change the protection of existing outputs automatically.

The block commits full witnesses but spends refer to the unsigned transaction ID. This prevents signature randomness from changing output identifiers. Integer value conservation, coinbase maturity and reward limits remain necessary regardless of signature algorithm.

A standard one-input/two-output payment is 5,482 bytes. This is calculated from the wire specification rather than estimated from a Bitcoin transaction: 213 base bytes, eight witness-length bytes, 1,952 public-key bytes and 3,309 signature bytes. Both the four-MiB block cap and the 512-signature cap apply. Sustainable public limits require measurements and operational evidence.

## Verification sources

The crypto tests embed a public [NIST ACVP verification case](https://github.com/usnistgov/ACVP-Server/blob/c719d09ba78c58c8a2083f0967c23fafb2e088bc/gen-val/json-files/ML-DSA-sigVer-FIPS204/internalProjection.json), group 3, case 32. They also test the same signature under the wrong CupidCoin context. Serialization/hash expectations were calculated independently with Python's SHA3-384 implementation. See [validation.md](validation.md) for observed build and test results.

The [wallet v1 fixture](../tests/data/wallet_v1_fixture.md) fixes a 184-byte encrypted container for a disposable public test key. Its generator uses the reference Argon2 library and Libgcrypt AES-256-GCM, assembles the authenticated header separately, and cross-checks GCM with Python cryptography. The C++ test loads the exact bytes, recovers the expected identity, signs, and rejects tampering and an independently computed tag that omitted the header. This exercises wallet-format compatibility across separate KDF and primary AEAD implementations. ML-DSA key generation still uses the same OpenSSL provider family, so this is not a second signature implementation.

NIST vectors and a standardized provider improve test quality, but do not make CupidCoin FIPS validated or independently audited.

## Chainstate and public-network design, December 1, 2026

Bitcoin Core's pinned `src/validation.cpp`, `src/coins.h`, and `src/undo.h` describe connecting and disconnecting blocks, cached UTXO views, and spent-coin undo records. CupidCoin retains net reversible ledger changes for each accepted block. The common ancestor determines which changes must be undone or reapplied. Transactions created and spent within one block need no boundary UTXO record, although their identifiers remain in branch history. SQLite now persists these changes with block bodies, active UTXOs, transaction identifiers and the selected tip. The application still materializes them in memory.

[LevelDB](https://github.com/google/leveldb/blob/main/doc/index.md) provides ordered key-value access and atomic batches, with explicit synchronous writes for durability. [SQLite WAL](https://www.sqlite.org/wal.html) supports indexed queries and transactional writes; [synchronous FULL](https://sqlite.org/pragma.html#pragma_synchronous) adds synchronization of each committed WAL transaction. SQLite is selected for this development milestone because a single transaction can include block bodies and all derived state without coordinating durability across separate stores. This is an implementation choice, not a measured claim that SQLite outperforms LevelDB. Large-history comparisons, bounded application caches and pruning remain open.

The pinned SQLite dependency is 3.54.1. The [upstream download page](https://www.sqlite.org/download.html) publishes SHA3-256 `b6ced585c750916b1052667239a12c25a7ff34e7f06e1e6e01ecb0427657d9c4` for [sqlite-autoconf-3540100.tar.gz](https://www.sqlite.org/2026/sqlite-autoconf-3540100.tar.gz). The builder verifies that digest and compiles a fresh extraction, with extension loading disabled. The minimum supported version is 3.51.3: SQLite documents a [WAL-reset corruption bug](https://www.sqlite.org/wal.html#walreset) fixed in that release, with backports to some older branches. Requiring a newer version avoids depending on platform-specific backport identification.

The database has one commit boundary for accepted blocks and their state changes. An old block journal is fully validated during an atomic import and then retained unchanged. Normal restart checks the database format, consensus parameter binding, checksums and cached-state consistency; it does not repeat historical ML-DSA verification. Explicit verification and reindex do validate all retained block bodies. Database checksums detect corruption under the trusted-local-storage model; they do not authenticate an attacker-rewritten database. Recovery from unreadable canonical block storage needs a sound backup or independent peers.

For a public testnet, evaluate [ASERT](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/) and its [published vectors](https://download.bitcoincashnode.org/misc/data/asert/test_vectors/). Its fixed-anchor exponential adjustment avoids waiting for a complete retarget interval after hashrate changes. The specification uses integer arithmetic with a cubic approximation; adapting it to 384-bit targets requires independent vectors, explicit anchor conventions, and extreme-value tests. [BIP 94](https://github.com/bitcoin/bips/blob/master/bip-0094.mediawiki) documents problems with special minimum-difficulty and timestamp rules on Bitcoin test networks. No public difficulty parameters are approved yet.

[Bitcoin Core's headers synchronization changes](https://bitcoincore.org/en/releases/24.0.1/) illustrate why proof-of-work checking alone is insufficient to bound an attacker-controlled header index. CupidCoin's version 2 local transport pages at most 16 headers, checks their consensus rules before requesting bodies, and bounds each message type before allocation. It persists accepted bodies and resumes from available active or side-branch ancestors. Global retained-history limits and public peer scheduling remain unresolved. [BIP 155](https://github.com/bitcoin/bips/blob/master/bip-0155.mediawiki) informs address handling; [BIP 324](https://github.com/bitcoin/bips/blob/master/bip-0324.mediawiki) uses classical elliptic-curve key exchange and cannot be described as a post-quantum transport. Research into ML-KEM and authenticated encryption belongs in a separate transport proposal.

[RFC 9106](https://www.rfc-editor.org/rfc/rfc9106.html) recommends Argon2id with a 16-byte salt, a 32-byte derived key, 64 MiB memory, three passes and four lanes when its higher-memory recommendation is impractical. The encrypted local wallet uses this profile and OpenSSL's AES-256-GCM implementation, with a fresh salt and nonce on each write. The versioned format fixes the KDF costs and bounds file lengths before decryption; the authentication tag covers the header as associated data. Recovery currently restores an encrypted private-key backup. Deterministic key derivation still needs a separate design. Do not derive public child keys by assuming that the algebra used in Bitcoin's elliptic-curve wallets applies to ML-DSA.

## Parameter-set comparison and build review

FIPS 204 Table 2 assigns ML-DSA-65 to category 3 and ML-DSA-87 to category 5. ML-DSA-87 uses a 2,592-byte public key and a 4,627-byte signature. With CupidCoin's existing one-input/two-output framing, that would increase a payment from 5,482 to 7,440 bytes, a 1,958-byte or approximately 35.7% increase. This is an encoding calculation, not a throughput benchmark. The regtest choice remains ML-DSA-65 while representative hardware, relay and production-selection work remain open. Increasing the lattice parameter set does not supply the independent assumptions of an additional hash-based authorization rule.

The first [signature measurement](benchmarks/crypto-2026-12-01.md) compares ML-DSA-65, ML-DSA-87 and SLH-DSA-SHAKE-192s using OpenSSL 3.5.10 on an Intel Core i7-13700H under WSL. Median timed EVP verification was 0.160, 0.262 and 1.813 ms respectively. The corresponding signing medians were 0.792, 0.834 and 1,758.691 ms. The report retains raw samples, exact source/library hashes and timing boundaries. Context setup, public-key import and transaction parsing are outside these timers, so these values are not complete transaction-validation latency. There were 100 samples for each ML-DSA set and only five for SLH-DSA. Consumer-hardware diversity, relay measurements and independent review remain necessary before selecting production spending rules.

Wallet v1 has no network field. The executable supports regtest only, while the transaction transcript already binds its network. A public-network wallet requires an explicit network and recovery design, together with passphrase rotation, secret-memory handling and wallet publication fault tests.

The dependency review found that checking an OpenSSL archive was insufficient while its builder reused an existing extracted source directory. The builder now always extracts the checked archive into a fresh temporary directory, preserves unrelated developer sources, and serializes installations with a build lock. CI cache keys include both dependency scripts. Archive provenance and a clean build do not by themselves establish bit-for-bit reproducible releases or an independent audit.

## Fee-rate policy

[Bitcoin Core's mempool design at the pinned revision](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/doc/policy/mempool-design.md) describes mining and eviction using fee rates of ordered transaction clusters. [Its fee and size terminology](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/doc/policy/mempool-terminology.md) also accounts for signature operations when calculating virtual size. CupidCoin currently admits only confirmed inputs, so independent transactions can be ranked without constructing dependency graphs. The policy ranks fees per canonical serialized byte plus the four-byte length prefix, with no witness discount. It retains the independent consensus signature limit. The comparison uses integer quotients and cross-multiplied remainders to avoid overflow and floating-point ties.

Admission validates the payment before considering eviction, rejects conflicting pending spends, and removes the lowest-rate entries only if the new payment strictly exceeds every rate it must displace. An equal-rate arrival does not displace an existing entry. Within a tied eviction group the most recent entry is removed first; block selection favors the earlier arrival. Reopening the node revalidates persisted payments against the active ledger and rebuilds the fee metadata. This is a bounded serialized pool, not an absolute process-memory limit. It is not a package-selection optimizer, a dynamic fee estimator, or a complete public relay policy. A deep reorganization can still require revalidating many disconnected payments.
