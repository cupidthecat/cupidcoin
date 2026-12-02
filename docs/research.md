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

NIST vectors and a standardized provider improve test quality, but do not make CupidCoin FIPS validated or independently audited.

## Chainstate and public-network design, December 1, 2026

Bitcoin Core's pinned `src/validation.cpp`, `src/coins.h`, and `src/undo.h` describe connecting and disconnecting blocks, cached UTXO views, and spent-coin undo records. CupidCoin now retains net reversible ledger changes for each accepted block. The common ancestor, rather than genesis, determines which changes must be undone or reapplied. Transactions created and spent within one block need no boundary UTXO record, although their identifiers remain in branch history. This is an in-memory implementation; the changes are rebuilt from the journal at startup.

Two persistent-store candidates merit measurement: [LevelDB](https://github.com/google/leveldb/blob/main/doc/index.md) provides ordered key-value access and atomic batches, with explicit synchronous writes for durability. [SQLite WAL](https://www.sqlite.org/wal.html) supports indexed queries and transactional writes; [synchronous FULL](https://sqlite.org/pragma.html#pragma_synchronous) is needed for committed WAL transactions to survive power loss under its filesystem assumptions. Both require crash tests and controlled cache settings. Neither database is selected or implemented here. A future store must commit its chain tip, UTXO updates, transaction identifiers, block indexes and undo records consistently, or provide a tested recovery protocol between separate files.

For a public testnet, evaluate [ASERT](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/) and its [published vectors](https://download.bitcoincashnode.org/misc/data/asert/test_vectors/). Its fixed-anchor exponential adjustment avoids waiting for a complete retarget interval after hashrate changes. The specification uses integer arithmetic with a cubic approximation; adapting it to 384-bit targets requires independent vectors, explicit anchor conventions, and extreme-value tests. [BIP 94](https://github.com/bitcoin/bips/blob/master/bip-0094.mediawiki) documents problems with special minimum-difficulty and timestamp rules on Bitcoin test networks. No public difficulty parameters are approved yet.

[Bitcoin Core's headers synchronization changes](https://bitcoincore.org/en/releases/24.0.1/) illustrate why proof-of-work checking alone is insufficient to bound an attacker-controlled header index. CupidCoin's next transport must page header and body requests, bound message types before allocating, impose per-peer and global work budgets, and verify each block independently. [BIP 155](https://github.com/bitcoin/bips/blob/master/bip-0155.mediawiki) informs address handling; [BIP 324](https://github.com/bitcoin/bips/blob/master/bip-0324.mediawiki) uses classical elliptic-curve key exchange and cannot be described as a post-quantum transport. Research into ML-KEM and authenticated encryption belongs in a separate transport proposal.

[RFC 9106](https://www.rfc-editor.org/rfc/rfc9106.html) recommends Argon2id with a 16-byte salt, a 32-byte derived key, 64 MiB memory, three passes and four lanes when its higher-memory recommendation is impractical. The encrypted local wallet uses this profile and OpenSSL's AES-256-GCM implementation, with a fresh salt and nonce on each write. The versioned format fixes the KDF costs and bounds file lengths before decryption; the authentication tag covers the header as associated data. Recovery currently restores an encrypted private-key backup. Deterministic key derivation still needs a separate design. Do not derive public child keys by assuming that the algebra used in Bitcoin's elliptic-curve wallets applies to ML-DSA.
