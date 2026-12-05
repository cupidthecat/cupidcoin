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

The [NIST FAQ](https://csrc.nist.gov/Projects/Post-Quantum-Cryptography/faqs) permits an ML-DSA key-generation seed as an alternative private-key representation. CupidCoin delegates its PKCS#8 representation to OpenSSL. The [private derivation profile](research/private-wallet-derivation.md) and [encrypted deterministic vault](research/deterministic-vault.md) use such seeds in a separate regtest wallet; neither assigns a public-network recovery mnemonic or proves the security of the wallet construction.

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

The database has one commit boundary for accepted blocks and their state changes. An old block journal is fully validated during an atomic import and then retained unchanged. Reference-format restart checks the database format, consensus parameter binding, checksums and cached-state consistency without repeating historical ML-DSA verification. Unanchored schema-v3 startup also validates every retained block against its authenticated parent state, including input signatures on losing branches. Explicit verification and reindex validate all retained block bodies. Database checksums detect corruption under the trusted-local-storage model; they do not authenticate an attacker-rewritten database. Recovery from unreadable canonical block storage needs a sound backup or independent peers.

For a public testnet, evaluate [ASERT](https://upgradespecs.bitcoincashnode.org/2020-11-15-asert/) and its [published vectors](https://download.bitcoincashnode.org/misc/data/asert/test_vectors/). Its fixed-anchor exponential adjustment avoids waiting for a complete retarget interval after hashrate changes. The specification uses integer arithmetic with a cubic approximation; adapting it to 384-bit targets requires independent vectors, explicit anchor conventions, and extreme-value tests. [BIP 94](https://github.com/bitcoin/bips/blob/master/bip-0094.mediawiki) documents problems with special minimum-difficulty and timestamp rules on Bitcoin test networks. No public difficulty parameters are approved yet.

The [private-test profile](research/private-test-network.md) separates the existing regression fixtures from manual multi-node exercises. Bitcoin's [BIP 325](https://bips.dev/325/) motivates predictable multi-party testing through a separate signed-block network. CupidCoin's private profile instead retains the inexpensive, permissionless test puzzle and intentionally permits competing branches. Its network identifier, genesis and address prefix are distinct, but it does not authenticate peers or offer the operational guarantees of a signet. Public testnet rules remain a separate decision.

The [offline difficulty study](research/difficulty-response-2026-12-02.md) checks ASERT against all 14,000 published compact targets and compares three half-lives to CupidCoin's interval rule under abrupt hash-rate and timestamp changes. A separate stochastic experiment compares the work on two branches at a fixed partition duration. The [mining revenue study](research/miner-budget-2026-12-02.md) measures the proposed capped schedule through its last subsidy era and compares fees and dilution with a permanent subsidy floor. Both policies remain open for evaluation.

[Bitcoin Core's headers synchronization changes](https://bitcoincore.org/en/releases/24.0.1/) illustrate why proof-of-work checking alone is insufficient to bound an attacker-controlled header index. CupidCoin's version 2 local transport pages at most 16 headers, checks their consensus rules before requesting bodies, and bounds each message type before allocation. It persists accepted bodies and resumes from available active or side-branch ancestors. Global retained-history limits and public peer scheduling remain unresolved. [BIP 155](https://github.com/bitcoin/bips/blob/master/bip-0155.mediawiki) informs address handling. [BIP 324](https://github.com/bitcoin/bips/blob/master/bip-0324.mediawiki) uses classical elliptic-curve key exchange. The [TLS probe](research/peer-tls-probe.md) tests a hybrid ML-KEM exchange and separates that result from peer identity and consensus validation.

[RFC 9106](https://www.rfc-editor.org/rfc/rfc9106.html) recommends Argon2id with a 16-byte salt, a 32-byte derived key, 64 MiB memory, three passes and four lanes when its higher-memory recommendation is impractical. The encrypted local wallet uses this profile and OpenSSL's AES-256-GCM implementation, with a fresh salt and nonce on each write. The versioned format fixes the KDF costs and bounds file lengths before decryption; the authentication tag covers the header as associated data. Recovery currently restores an encrypted private-key backup. Deterministic key derivation still needs a separate design. Do not derive public child keys by assuming that the algebra used in Bitcoin's elliptic-curve wallets applies to ML-DSA.

## Parameter-set comparison and build review

FIPS 204 Table 2 assigns ML-DSA-65 to category 3 and ML-DSA-87 to category 5. ML-DSA-87 uses a 2,592-byte public key and a 4,627-byte signature. With CupidCoin's existing one-input/two-output framing, that would increase a payment from 5,482 to 7,440 bytes, a 1,958-byte or approximately 35.7% increase. This is an encoding calculation, not a throughput benchmark. The regtest choice remains ML-DSA-65 while representative hardware, relay and production-selection work remain open. Increasing the lattice parameter set does not supply the independent assumptions of an additional hash-based authorization rule.

The first [signature measurement](benchmarks/crypto-2026-12-01.md) compares ML-DSA-65, ML-DSA-87 and SLH-DSA-SHAKE-192s using OpenSSL 3.5.10 on an Intel Core i7-13700H under WSL. Median timed EVP verification was 0.160, 0.262 and 1.813 ms respectively. The corresponding signing medians were 0.792, 0.834 and 1,758.691 ms. The report retains raw samples, exact source/library hashes and timing boundaries. Context setup, public-key import and transaction parsing are outside these timers, so these values are not complete transaction-validation latency. There were 100 samples for each ML-DSA set and only five for SLH-DSA. Consumer-hardware diversity, relay measurements and independent review remain necessary before selecting production spending rules.

The [category-3 comparison](benchmarks/crypto-category3-2026-12-04.md) adds
all four FIPS 205 variants to the benchmark. SHA2-192s had the lowest
verification time among those variants on the measured host and uses a
16,224-byte signature. SHA2-192f signed faster with a 35,664-byte signature.
The study includes raw timings, payment-size calculations and recovery
considerations for alternative schemes.

The legacy single-key wallet v1 has no network field and remains regtest-only, while the transaction transcript binds its network. The separate [private-test deterministic wallet](research/private-wallet-profile.md) uses network-specific derivation, an authenticated envelope identifier and explicit suspension for backup and recovery destinations. A public-network wallet still requires reviewed network and recovery design and further secret-memory and publication testing. The [Linux passphrase rotation design](research/wallet-passphrase-rotation.md) preserves the authenticated private-key encoding and uses the existing wallet lock and a verified atomic replacement. Earlier backups remain usable with their original passphrases.

[BIP 174](https://bitcoin.org/bip/174/) describes separate preparation and signing roles, including checking the referenced transaction hash and identifying change. CupidCoin's [offline payment design](research/offline-payment.md) authenticates previous-output contents against the input transaction IDs before computing the fee and uses its existing all-prevout signing transcript. The offline operator reviews the transaction ID, supplies it along with the independently established recipient, amount and fee, and signs only on a match. The format does not establish chain membership, support partial signatures or assign a public-network wallet profile.

The dependency review found that checking an OpenSSL archive was insufficient while its builder reused an existing extracted source directory. The builder now always extracts the checked archive into a fresh temporary directory, preserves unrelated developer sources, and serializes installations with a build lock. CI cache keys include both dependency scripts. Archive provenance and a clean build do not by themselves establish bit-for-bit reproducible releases or an independent audit.

The [dependency rebuild check](research/staged-dependency-rebuild.md) compares two fresh builds of the node and its pinned libraries. In the December 3 x86-64 run, setting a fixed OpenSSL runtime prefix and staging installation removed the differences introduced by checkout paths.

## Fee-rate policy

[Bitcoin Core's mempool design at the pinned revision](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/doc/policy/mempool-design.md) describes mining and eviction using fee rates of ordered transaction clusters. [Its fee and size terminology](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/doc/policy/mempool-terminology.md) also accounts for signature operations when calculating virtual size. CupidCoin currently admits only confirmed inputs, so independent transactions can be ranked without constructing dependency graphs. The policy ranks fees per canonical serialized byte plus the four-byte length prefix, with no witness discount. It retains the independent consensus signature limit. The comparison uses integer quotients and cross-multiplied remainders to avoid overflow and floating-point ties.

Admission validates the payment before considering eviction, rejects conflicting pending spends, and removes the lowest-rate entries only if the new payment strictly exceeds every rate it must displace. An equal-rate arrival does not displace an existing entry. Within a tied eviction group the most recent entry is removed first; block selection favors the earlier arrival. Reopening the node revalidates persisted payments against the active ledger and rebuilds the fee metadata. This is a bounded serialized pool, not an absolute process-memory limit. It is not a package-selection optimizer, a dynamic fee estimator, or a complete public relay policy. A deep reorganization can still require revalidating many disconnected payments.

## Authoritative storage and indexed synchronization

SQLite's [`user_version`](https://www.sqlite.org/pragma.html#pragma_user_version) is an application-owned field, and [WAL journal mode](https://www.sqlite.org/pragma.html#pragma_journal_mode) persists in the database. A valid SQLite header therefore cannot establish that a file is a usable CupidCoin chainstate. The node must check its own format, required metadata and migration state before initialization or journal-mode changes. The review reproduced a height-one node silently reopening at height zero after its authoritative database was replaced with a valid empty SQLite database. Regression checks distinguish a legitimate unfinished first import from an inconsistent database under `chainstate.required`.

SQLite normally checkpoints the final WAL connection on close. A second regression showed that rejecting a malformed import marker could still change the database and delete its uncheckpointed WAL during exception cleanup. [`SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE`](https://www.sqlite.org/c3ref/c_dbconfig_defensive.html) prevents that cleanup while format preflight remains incomplete; normal checkpoint behavior resumes after preflight succeeds. Reindex still repairs derived state from canonical bodies, including the selected tip. Required migration metadata remains a condition of recovery. These are recovery-state checks under trusted local storage, not authentication of a maliciously rewritten database.

Bitcoin Core's pinned [`CChain`](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/src/chain.h) indexes its selected branch by height; [`SetTip`](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/src/chain.cpp) replaces the changed suffix. CupidCoin uses a vector of selected block identifiers with the same height invariant, reserving capacity before its persistence callback. A greeting reads the genesis identifier directly. A locator reads selected heights, and serving a page examines at most 80 locator entries and copies at most 16 headers. This removes full-chain temporary paths from network requests. The retained index itself remains proportional to height. These per-request changes preceded the shared synchronization budgets described below.

## Independent ML-DSA conformance checks

The expanded [fixture manifest](../tests/data/mldsa65_vectors.json) pins NIST ACVP revision `c719d09ba78c58c8a2083f0967c23fafb2e088bc` and records original source hashes. It selects ML-DSA-65 key-generation group 2 (25 cases), external pure-signature generation groups 3 and 15 (15 deterministic and 15 explicitly randomized cases), and external pure verification group 3 (15 cases). Expected key and signature bytes are copied from upstream vectors. Deterministic seeds and signing entropy are used only in the test helpers; production signing remains unchanged.

The same fixture contains all 210 ML-DSA-65 verification cases from [Wycheproof revision `c0cfeee0654850a5f407628a00381e6e685227cd`](https://github.com/C2SP/wycheproof/blob/c0cfeee0654850a5f407628a00381e6e685227cd/testvectors_v1/mldsa_65_verify_test.json). The finite set contains 79 valid and 131 invalid cases. The generator enforces the selected modes and counts and reproduces a 1,808,803-byte fixture with SHA-256 `b900bd37473ed14a3d025d0f9734e91de967a1c95b7cee77ab3b2ac0aea80068`. Tests reject a changed or incomplete fixture rather than accepting reduced coverage.

The independent oracle is [mldsa-native v2.1.0](https://github.com/pq-code-package/mldsa-native/releases/tag/v2.1.0), revision `c9999d77599a9f0f0281ad745ad59a83f177b22c`. Its source archive has SHA-256 `188ab60e397777464eea17f718be9474f6c72c8f0902ca8b4c66ee94b15494f3`. The preparation script verifies the archive and compares every fetched source file with the checked archive before CMake can build it. The portable C/SHAKE implementation is linked only into the interoperability test executable. Both implementations are checked against the official data, and production CupidCoin signatures are exchanged with the independent implementation under the actual application context. The tests also admit an independently signed consensus transaction and reject altered outputs, previous-output amounts and network-bound transcripts.

This establishes a reproducible test method and finite interoperability coverage. It does not establish independent review of CupidCoin, full FIPS validation, complete provider-errata coverage, side-channel resistance, or correctness on every compiler and architecture. The production provider remains OpenSSL; changing the spending algorithm requires a separate protocol decision and migration analysis.

## Sparse block validation and publication

Bitcoin Core's pinned [`CCoinsCacheEntry` and `CCoinsViewCache`](https://github.com/bitcoin/bitcoin/blob/5c4e8374074f1c247e88c4fc12fc5b8858e6ff6f/src/coins.h) distinguish a changed parent coin from a new coin created and spent wholly within a cache. Its `FRESH` and `DIRTY` comments explain why confusing these states can change consensus results. CupidCoin's narrower block overlay uses separate owned maps for spent-parent coins and surviving new coins. Spending a newly created output removes it from the new-coin map without adding a parent spend. Every accepted transaction ID remains in the delta, even when all its outputs have already been consumed.

The overlay reads newly created coins first, rejects tombstoned parent coins, and otherwise reads the immutable parent ledger. Transactions see only earlier accepted transactions; the current coinbase is staged last. The compatibility API that returns a complete ledger now materializes the same validator's delta, avoiding a second set of consensus rules. Regression expectations are separately assembled from fixture values because agreement between wrappers sharing a validator is insufficient evidence of correctness.

Normal active-tip acceptance allocates the retained undo delta, block entry, index capacity and separate publication nodes before calling persistence. After a successful callback, default-allocator map/set nodes transfer into the unchanged ledger. The C++ draft's [associative-container requirements](https://eel.is/c++draft/associative.reqmts) specify compatible allocators and node transfer, with merge throwing only when its comparison object throws. The implementation uses nonthrowing value comparisons. The synchronous callback may inspect the chain but cannot mutate it or retain borrowed update references. Failure injection verifies rejection before publication and forbids C++ allocation after a successful callback for both an extension and a winning reorganization.

This change removes a copy proportional to the entire parent ledger from normal block acceptance. It does not make every chain operation proportional to one block: retained indexes still grow, vector capacity can expand, and side branches reconstruct a private ledger. At the measured revision, mining-template selection also copied its candidate view; the later persistent mining change is described below. The benchmark compares sparse and materialized APIs over explicitly synthetic parent states; it does not measure whole-node throughput or total resident memory.

## Synchronization budgets across connections

The transport review found that individually bounded pages did not bound an entire synchronization: each new channel reset its byte counter and deadline, and connection retry granted another five seconds. The revised operation holds one budget across channels. Unknown body requests consume block slots; all admitted frame data in both directions consumes the same byte allowance. A valid advertised payload must fit before allocation, and its full reservation remains charged if the transfer later times out. Invalid types and lengths are protocol errors rather than ordinary budget exhaustion.

The implementation uses one checked `steady_clock` deadline. Nonblocking I/O and `poll` use the earliest operation, connection and idle deadline; positive remaining intervals round upward to milliseconds. Checking the clock only before a blocking five-second syscall would not enforce a shorter operation allowance. Validation and storage are not interrupted midway: the client checks between bounded parsing/header steps and before and after `Node::accept_block`. One acceptance unit may overrun the time allowance, which is documented as cooperative.

Normal limit exhaustion returns accepted progress and a typed stop reason. Other transport, consensus and storage failures remain errors. The existing active/side-branch locator resumes durable progress on a later call or after restart. Completion records the peer's reported end, without establishing that it knows the best chain. The wire encoding and consensus rules are unchanged. A negative control that reset the shared byte counter for each page reproduced the cross-page regression. Repeated operations, inbound service and retained history still need node-wide resource policies before public operation.

## FIPS 204 corrections mapped to the provider

The [source-only correction report](research/fips204-openssl-2026-12-01.md) maps all twelve entries in NIST's July 31, 2026 potential-updates workbook to the pinned OpenSSL 3.5.10 pure ML-DSA-65 paths. It records exact artifact hashes, source comparisons and line references. The workbook describes prospective clarifications, not a newly issued standard. The inspected message-prefix, challenge-order and hint-range paths agree with the intended behavior. The unsigned Montgomery representation and optional signing-loop cap require the distinctions explained in the report. This mapping did not execute runtime fault tests or prove all arithmetic bounds; broader provider and deployment review remains a release requirement.

## Block bodies and retained application state

The storage audit found two sources of body retention despite persistent SQLite storage: every `ChainEntry` owned a full decoded block, and cached startup/reindex first collected all bodies into a vector. Post-quantum witnesses made this cost especially large. Entries now retain headers, the existing domain-separated body digest, cumulative work and reversible changes. A synchronous source streams one checked record into a temporary restore chain; publication follows the final header, delta, selected-tip and ledger checks. Reindex closes its read cursor before rebuilding derived rows. These changes preserve the schema and serialized protocol.

`Node::block` returns an owned value, checks store usability and handles the unstored genesis explicitly. Ordinary reads verify canonical encoding, header identity and agreement between stored and loaded-index digests. Header-only callers use metadata. During reorganization, the node reads and allocates pending recovery candidates before the database commit, keeping existing pending transactions first and disconnected transactions in ancestor-to-tip order. This preserves failure behavior but leaves a temporary list proportional to the disconnected transaction data.

At this revision, startup scanned body records, built header, undo and history containers, and reconstructed a second ledger for comparison. A later change removed that second copy. [Cached startup measurements](research/cached-ledger.md). SQLite documents [`quick_check`](https://www.sqlite.org/pragma.html#pragma_quick_check) as linear in total rows. Its [`cache_size`](https://www.sqlite.org/pragma.html#pragma_cache_size) setting controls the pager's suggested maximum; it does not cap C++ state, and [`temp_store=MEMORY`](https://www.sqlite.org/pragma.html#pragma_temp_store) keeps temporary tables and indexes in memory. Persistent candidate-branch validation, bounded caches, streamed branch recovery and an explicit startup-integrity policy are needed before claiming bounded node memory or startup work independent of history.

The body-residency benchmark separates fixture preparation from fresh-process open, verify and reindex operations. Its observed-allocation executable counts requested sizes and lifetimes; the ordinary executable supplies process measurements without that allocation header. A positive control deliberately retains owned blocks and canonical buffers, then checks their release. SQLite's [allocator counters](https://www.sqlite.org/c3ref/memory_highwater.html) and Linux's [process-memory accounting](https://docs.kernel.org/filesystems/proc.html) measure different quantities and are reported separately. The fixed fixture retains one live UTXO while increasing block witnesses and historical metadata; it is not a measurement of every node workload or a historical speedup comparison.

The [measured report and raw captures](benchmarks/block-bodies-2026-12-02.md) cover 42 fresh processes at `bd4327d0530b7484c6251b829176254a4b4020a6`, before the following CoinView change. With 256 and 1,024 regular blocks containing eight signed spends each, the observed requested-size peaks remained eight 1,952-byte buffers, eight 3,309-byte buffers and one 43,605-byte buffer. All returned to zero after open, verification and reindex; deliberate retention controls accumulated the expected full histories and then released them. Total C++ live requested bytes after cached open still rose from 628,321 to 2,502,248 as metadata/history grew. This separates body lifetime from total-memory growth. The report retains RSS, SQLite counters, timing ranges, cache conditions and clock-accounting caveats without treating them as interchangeable measurements.

## Immutable coin lookup and transaction history

Consensus validation now accepts `CoinView`, an immutable source of owned coins, historical-ID membership and combined coin/history emptiness. Existing `Ledger` entry points use a single adapter and the same validator. Returning values avoids retaining pointers into an evictable cache or a database statement's scratch buffer. Validation keeps resolved spent coins for its sparse undo delta; it does not re-read them while staging a successful transaction. The view and backing snapshot must remain alive and unchanged for the whole call.

`CoinViewError` distinguishes unavailable, stale or corrupt reads from authoritative absence and invalid transactions. The error propagates unchanged, including through mempool filtering. `std::bad_alloc` retains its normal propagation. The initial interface change added no database adapter; the following implementation supplies one for transaction submission. Candidate-branch snapshots and atomic publication still need a broader storage integration before the node can release its resident ledger.

The [transaction-ID history analysis](research/transaction-id-history-2026-12-02.md) gives a conditional earliest-repeat argument for histories validated from the current empty genesis. It compares Bitcoin's BIP30/BIP34 rules and records counterexamples outside its collision-free, reachable-state premises. It does not establish unconditional equivalence between permanent history and live-output collision checks. Historical IDs also occur in undo records, cached-state comparisons and database encoding. The interface therefore preserves every existing history and genesis-emptiness rule; removing that state requires a separate protocol and migration decision.

## Scoped SQLite submission reads

The [persistent-view decision](research/sqlite-coin-views-2026-12-02.md) connects transaction submission to indexed coin and history queries within one read transaction. Reading and checking the selected tip establishes the WAL snapshot before the callback. Owned results survive later queries and callback completion. The view checks that its original read transaction remains active before each query and on normal return, because a SQLite error can end a transaction automatically. Storage errors retain their operational classification; callback and allocation exceptions retain their types.

Every callback exit finalizes statements and ends its read transaction. Pending-state publication starts only after successful cleanup. An unresolved transaction poisons the store until reopen; reentrant operations rejected before any write do not. This bounded lifetime limits accidental retention of WAL readers, but it does not impose a deadline on callbacks or bound total WAL growth. At that milestone, block acceptance, fork reconstruction and pending-state refresh remained on the resident ledger. The later active-tip coordinator described below extends persistent access to direct block validation and its pending preparation. Side-branch validation and a bounded replacement for the startup comparison remain outstanding.

## Wallet recovery and checked publication

The [wallet recovery audit](research/wallet-recovery-2026-12-02.md) found that wallet-only commands unnecessarily constructed the node first, allowing damaged chainstate or a running node to block recovery of an intact key. Dispatch now checks wallet arguments before filesystem changes and handles those operations under a separate stable lock covering both wallet filenames. Missing directory ancestors are created privately and their new names synchronized; existing permissions remain unchanged.

The existing Linux writer already flushed a private temporary file, published without replacement and synchronized the directory. The repair adds checked close before publication, disowns a released descriptor before examining the result, and gives every encrypted save a full-public-key readback check. Linux documents that file `fsync` alone does not persist a directory entry and that retrying a failed `close` can affect a reused descriptor; the audit links those primary references. A failure after publication preserves the final file and reports its uncertain status. The container and cryptographic parameters are unchanged.

Tests use the independently encrypted v1 fixture and separate test-only filesystem callbacks. They exercise short/interrupted writes, I/O errors, descriptor reuse, six process exits, lock exclusion and unsafe lock paths. CLI checks preserve damaged node files and source backups, recover while a node runs, and require a restored wallet to sign a payment accepted by consensus. Those checks do not simulate a power outage or establish native Windows/macOS guarantees. Deterministic recovery, address rotation, a production GUI and independent wallet review remain separate requirements.

## Pending-state publication around a durable block commit

The [publication analysis](research/mempool-publication-2026-12-02.md) found that filtering pending payments after committing a selected block could leave the old pending set in memory when an allocation failed. Known-block retry skipped the failed filtering. The regression reproduces that stale membership against the previous library, then checks the repaired operation at the same boundary.

The persistence callback now exposes an immutable prospective selected view and height. An active extension overlays its validated delta; a winning fork uses its already reconstructed state; a losing branch exposes the unchanged selected state. The node validates and allocates the complete replacement pending state before committing. Successful chain publication is followed by a nonthrowing move of that prepared state. Existing pending priority, disconnected ancestor-to-tip order and the confirmed-input policy remain intact.

The pending file is still a separate publication. Its failure does not undo the accepted block or make the live pending set stale, but an unsaved recovered payment may require rebroadcast after restart. Tests distinguish those outcomes, retain storage-error classifications and exercise a refused commit and file errors. At that revision the node still collected candidates from the entire disconnected suffix. The streaming recovery described below removes that list.

## Mining assembly from persistent coins

The [mining analysis](research/mining-coin-view-2026-12-02.md) replaces the remaining full-ledger copy in block-template assembly with a scoped persistent coin view. Because the current pool accepts confirmed inputs only, all selected inputs can be checked against the same immutable parent snapshot. Mining uses the existing consensus transaction validator, derives fresh fees, sizes and identifiers for every candidate, and checks selected inputs and identifiers for cross-transaction conflicts.

The selected-tip check also runs for an empty pool. Cleanup must finish before reward construction, Merkle calculation or nonce search, so proof-of-work search does not hold the SQLite reader open. A candidate that does not fit a capacity limit is skipped; the remaining candidates are still considered. Since all candidates are revalidated before selection, an invalid omitted candidate or a failed read aborts assembly. The completed block still goes through independent consensus validation and durable acceptance.

The regression suite uses real signed transactions, stale cached-score fixtures, separate byte and signature limits, persistent-read failures and an 8,192-UTXO allocation guard. The same allocation assertion fails against the previous core library. [Recorded results](validation.md#mining-from-persistent-coins-december-2-2026) state the source revisions, observed counts and limits. Removing this copy does not remove the resident ledger or make whole-node memory bounded.

## Bounded inbound peer scheduling

The [scheduler analysis](research/peer-scheduler-2026-12-02.md) identifies why the previous inbound loop stalled unrelated peers: it waited for one connection's entire exchange before accepting the next. The replacement owns admitted sockets in one nonblocking poll loop and gives each bounded read/write and dispatch turns. Node and database operations remain serial, with no borrowed snapshot crossing a scheduling wait.

The aggregate frame allowance accounts for fixed headers and reserved exact-sized payload arrays. Known output obligations are admitted before body reads or transaction submission, pending output gates further reads, and incomplete transfers retain their reservation until completion or closure. Only actual byte progress renews idle time; a separate absolute lifetime applies to trickling traffic. Cleanup consumes the entire poll snapshot before releasing descriptors and accepting replacements.

Primary Bitcoin Core disclosures document failures from receive-buffer allocation, undrained responses, secondary queues behind paused peers, exceptional readiness bypassing backpressure and repeated orphan work within one frame. The analysis maps those lessons to current checks and future inventory/orphan requirements. Frame and peer limits do not bound synchronous validation latency, total process memory or historical state, and do not establish peer diversity. The later numeric-endpoint work supplies manual IPv4/IPv6 addressing; discovery, peer selection and sustained public-network validation remain unfinished.

## Active-tip validation in the persistent transaction

The [persistent-validation decision](research/persistent-tip-2026-12-02.md) moves direct block extensions into one SQLite write transaction owned by the high-level acceptance coordinator. Complete parameter binding precedes acquisition. Parent SQL values are checked against the resident ledger; after applying the validated net delta, a separate selected view supplies pending preparation before commit. Chain retains one validator and one prepared-publication path, and arbitrary prepared deltas are no longer accepted through the public storage API.

SQLite's ownership, isolation and WAL-callback contracts determine the cleanup rules. A normal precommit exception can roll back and retry, but unexpected loss of ownership on continuation, a demonstrated mirror disagreement, unresolved cleanup or failed commit acknowledgement requires reopening. Tests distinguish rollback from a durable commit that reports a later callback error, compare manually specified chained-spend state, and reach real pager/allocation failures. Runtime evidence is recorded by source revision in the validation log. At that milestone the resident ledger and materialized side-branch path remained; the later sparse-branch change below has its own scope and evidence.

## Explicit numeric IPv4 and IPv6 peers

The [endpoint decision](research/numeric-endpoints-2026-12-02.md) separates a checked binary address from native socket layout and from future public-address selection. Mapped IPv4 normalizes before equality and policy, while other embedded-address IPv6 forms retain their identity. Parsing is numeric only, IPv6 listeners explicitly set their family policy, and scoped/link-local IPv6 is rejected until scope can be preserved end to end. The review compares RFC address/zone guidance, documented Linux/Windows defaults and pinned Bitcoin Core address handling.

The endpoint overloads share the existing wire and scheduling path. CLI validation precedes node or transaction-file access; synchronization keeps one deadline across pages and connections. Tests retain port-only behavior, reject malformed native records with owned descriptor cleanup, exercise IPv6 resume and signed relay, and run actual non-loopback nodes in an isolated namespace. The old executable fails the new IPv6 capability test at its integer parser. This is manual regtest connectivity; public discovery, independent peer selection and multi-host validation remain separate requirements.

## Sparse reconstruction of competing branches

The [branch decision](research/sparse-branches-2026-12-02.md) replaces the complete selected-ledger copy with an owning overlay of touched original/current coins and historical-ID membership. Ordered disconnect/connect checks preserve the previous reconstructed parent. The same validator handles the candidate; losing or tied branches retain the selected view, and winning branches prepare exact removals and insertion nodes before durability. Complete Coin equality preserves replacements when the same transaction occurs at different heights.

The analysis compares Bitcoin Core's cache cancellation rules, C++ node-transfer contracts and a separate SQLite-savepoint alternative. Independently specified signed forks, reverse reorganizations, stored undo/recovery, actual commit outcomes and allocation failures exercise the implementation. A fixed touched suffix uses the same ordinary allocation counts as unrelated coin and history sets grow independently; the preserved previous library fails the same allowance. This removes the branch copy while retaining the resident ledger, stored undo, startup comparison and deep-fork costs. It does not establish persistent branch reads or a total-memory bound.

## Coordinated manual peer runtime

The [runtime decision](research/peer-runtime-2026-12-02.md) compares explicit peer scheduling with Bitcoin Core's separate address-management and outbound-selection roles, BIPs 31/130/155/324, and published eclipse-attack research. One calling-thread owner now interleaves listeners and repeated bounded outbound passes using shared incremental protocol states. Each outbound slot reserves frame credit before inbound admission; each configured peer retains its own validated progress hint and checked retry schedule. Complete Node units remain serial, and no borrowed SQL scope crosses a wait.

Shutdown wakes the poll loop through an owned pipe and finishes an executing Node unit before closing sessions. It preserves an unreported Node error and never invents a successful partial-pass result. The CLI uses bounded best-effort reporting for pipes, sockets and direct devpts slaves without changing inherited open-file-description flags. The analysis states the limits for files, other devices, callbacks, retained history and repeated bandwidth. Initial paired focused gates exposed two failures and are preserved in the evidence record; scheduling, shutdown and reporting claims require the subsequent corrected gates. Manual coordination supplies neither decentralized discovery nor authenticated peer diversity.

## Local peer cache

The [peer cache decision](research/peer-cache.md) compares restart convenience with the address-poisoning risks studied in Bitcoin. An opt-in regtest command retains up to 64 explicitly selected destinations after complete synchronization, with network and genesis binding, bounded decoding and atomic local publication. The file does not contain validation cursors, and no wire-supplied address is admitted. Public address discovery and independent peer selection require a separate design.

## Shared block downloads

The [download coordination record](research/shared-block-downloads.md) compares Bitcoin Core's shared request tracking with CupidCoin's sequential header-page sessions. A bounded runtime table now gives each block hash one active outbound requester. Waiting peers spend no body allowance, retry after a failed owner releases its claim, and reuse accepted bodies. Every received body still passes independent Node validation. The table changes local scheduling; it introduces no wire message, consensus rule or public-network parameter.

## Identity-preserving ML-DSA seed recovery

The [seed recovery decision](research/mldsa-seed-recovery-2026-12-02.md) uses the documented OpenSSL seed import to recover an existing owner. It records the distinction between an absent retained seed and a provider error, the evidence from official key-generation fixtures and an independent implementation, and the open design questions around wallet-wide recovery.

## Witness inclusion

Core derives a single witness path from the existing block body. Bitcoin's simplified payment verification uses a Merkle branch and a chain of headers. BIP 37 adds a server-side filter and a partial tree for multiple matches. Neither filter state nor a peer message is needed to prove one known position offline. A future protocol for retrieving proofs will have to account for what a peer learns from a request. [Bitcoin whitepaper, section 8](https://bitcoin.org/bitcoin.pdf), [BIP 37](https://github.com/bitcoin/bips/blob/8455d73ddfd763c1057e176d4919b0b061c786f6/bip-0037.mediawiki).

The experimental Certificate Transparency RFC describes a recursive split at the largest power of two below the leaf count. That split gives the same tree shape as carrying an unmatched rightmost node upward. Core builds levels iteratively. A separate Python test splits the tree recursively, serializes synthetic transactions and derives the expected path, root and proof bytes with SHA3-384. For five transactions, the last witness needs only the four-leaf left subtree as its sibling. For 4,096 transactions, each witness needs twelve siblings. [RFC 9162, section 2.1.3](https://www.rfc-editor.org/rfc/rfc9162.html#section-2.1.3).

The caller supplies the expected header root independently of the proof. A match commits to the full witnessed bytes at the specified position. It supplies no evidence of current spendability or confirmation depth. The version-one offline encoding and its verification algorithm are specified in the [whitepaper](whitepaper.pdf).

For example, a caller with a validated local node can construct the bytes with `encode_witness_proof(make_witness_proof(node.block(id).transactions, index))`. To check a supplied transaction and proof against the current chain, the verifier obtains the block ID independently, checks `node.chain().is_active(id)`, decodes the proof and calls `verify_witness_proof(witness_id(tx), proof, node.chain().header(id).merkle)`. A caller requiring a specific position also compares `proof.index` with that position. After a reorganization, the same proof can still verify against the old header.

## Streaming disconnected payments

The earlier pending-publication change collected every disconnected candidate before filtering. Core now reconsiders each stored block directly against the prospective selected view. It retains the replacement mempool, its reserved input set and one disconnected body at a time. Eviction releases the evicted transaction's input reservations. Older pending payments still take priority over recovered payments of equal fee rate. A failure before commit discards the entire prepared state.

In the regression fixture 16 disconnected blocks each contain a signed payment, in order of increasing fee rate. The pool admits two. The test counts live ordinary C++ allocations of exactly 3,309 bytes first allocated during the winning reorganization. This measures signature-sized buffers, including any unrelated buffers of that size. It excludes provider allocations, SQLite memory, the chain's undo data and allocations predating the measurement. The previous implementation retained 18 such buffers at peak. Streaming reduced that peak to three in the tested fixture and recovered the same highest-fee pair. A longer fork still requires more disk reads and validation work.

## Indexing owner balances

To display balances, the test wallet used to visit the active UTXO map twice. In schema version 2, SQLite maintains a secondary index on `substr(value,11,48)`. A coin starts with an eight-byte amount and a two-byte scheme. SQLite counts BLOB positions from one, so the expression extracts the complete owner commitment. Indexing the existing bytes avoids a second application-written owner field that could diverge when a branch disconnects. A future coin encoding that moves the owner must include an index migration. [SQLite expression indexes](https://www.sqlite.org/expridx.html).

The balance lookup names the index and uses the indexed expression verbatim. A tip read pins the WAL snapshot before the first coin. For each matching row the node checks the checksum, owner and decoded coin against its loaded ledger. It adds the amount to the confirmed total and, when eligible at the next height, the mature total. The caller receives both totals after the read transaction closes. SQLite updates index entries in the same write transaction as coin additions, removals and reversals. [SQLite snapshot isolation](https://www.sqlite.org/isolation.html).

Normal startup checks the derived coin table and index against one another. SQLite's quick check alone skips missing and surplus index entries. On a populated version 1 cache, Core restores and checks the ledger, then creates and verifies the index and sets the schema version in one transaction. If the version write fails, the old database can reopen and retry. Reindex reconstructs the derived table and index from validated stored blocks. Normal startup still reads history, and checking the index adds work proportional to the size of the database and its index searches. A party able to write arbitrary local database files is outside the storage model. In particular, checking returned rows cannot detect a hostile writer who removes all matches after startup. [SQLite integrity checks](https://www.sqlite.org/pragma.html#pragma_integrity_check).

The regression test holds one owner's balance fixed and adds 4,096 outputs paying another owner. The balance query used 16 SQLite virtual-machine instructions before the additions and 16 or 17 afterward, depending on key order. It took zero full-scan steps in all cases. Disqualifying the indexed predicate with unary plus made the control scan all 4,097 rows, recording 4,096 steps between rows. Dropping the index on the populated fixture released 127 pages in one run and 125 in another, with 4,096-byte pages. The test uses fresh keys, so page occupancy can vary. These measurements cover the SQL lookup and database pages. End-to-end CLI latency includes startup, and production storage sizing requires representative histories and owner distributions. Payment selection uses the same owner index and checks the resident entry for each row it visits. An exact eligible amount ends its scan early. [Selection costs](research/wallet-input-selection.md). [SQLite statement counters](https://www.sqlite.org/c3ref/c_stmtstatus_counter.html).

To reproduce the measurements in a configured build, run `cmake --build build --target owner_balance_tests` and `ctest --test-dir build -V -R '^owner_balance$'`.

## Confirmed address history

The [history design](research/wallet-history.md) records the bounded address query and its relationship to Bitcoin Core's wallet history. It uses selected block bodies and parent undo records, plus earlier transactions in each block to resolve outputs created and consumed within that block. Pages carry their selected tip so a caller can reject a continuation after a reorganization or extension. The pending query reads local admitted payments against a single checked selected-tip snapshot. It distinguishes gross receipts and debits without counting them as confirmed funds. Durable transaction records and removal notifications remain separate work.

The deterministic-wallet integration uses one authenticated vault snapshot to reserve fresh change and select inputs across its issued owners. The shared consensus validator checks the final signed transaction. Watch-only queries take an explicit finite owner set, independent of the private vault. The [selected-chain fee observation](research/selected-fee-observation.md) computes a historical weighted rate with exact framed transaction sizes and distinguishes empty from sparse samples. It does not predict confirmation targets. The [wallet interface study](research/wallet-interfaces.md) records the native UI and local authenticated RPC boundaries. The optional [Qt client](qt-wallet.md) implements direct, RPC and offline regtest operation.

## Public peer observation

The [test-network peer probe](research/testnet-peer-probe.md) uses a fresh chain directory for each selected numeric endpoint and reports only fully verified views after bounded synchronization. It compares selected tips and accumulated work, with distinct outcomes for a single peer, agreeing views, differing views and incomplete observations. This supports operator diagnostics without treating a seed's report as authoritative. Its first public observation reproduced the earlier height-14 tip using the attested Linux preview 5.

## Selected-root restoration

An ordinary unanchored version-3 restart already validates retained history and
derives authenticated roots. Resident restoration now uses that selected root
instead of decoding the selected chain's undo records a second time. It still
validates inactive branches and compares every selected coin and history ID
against the SQL materialization, through exhaustion, within one pinned snapshot.
The [design and measurements](research/selected-root-restart.md) explain the
failure rules, trace boundaries and preserved reference-format path.

Five signed workloads compare the qualified candidate with the qualified old
core linked to the same benchmark objects. Three paired repetitions of plain,
SQL-observed and allocation-observed opens produce 90 samples. Cumulative C++
allocation requests fall in all five workloads; plain constructor medians fall
in two and rise in three. All timing ranges overlap, and every constructor
reports zero kernel-attributed read bytes. The selected-tree walk exchanges one
undo query per selected block for one root query and one query per tree node.
This supports consolidating restoration around established authority, while
leaving large selected-state and cache-pressure costs unresolved. The
[archive](research/data/selected-root-restart-2026-12-04/README.md) retains the
raw commands, signed fixtures, clone comparisons, component identities and
independent evidence checks. Reusable authority across process restarts remains
the separate design question in [issue #155](https://github.com/cupidthecat/cupidcoin/issues/155).

## Reusable restart authority

The [proposed authority and recovery decision](research/restart-cache-authority.md)
separates a cache's authenticated contents from evidence that they represent
the latest independently retained generation. It keeps full ordinary
verification as the default and treats primary commits, disposable cache state
and external descriptor retention as separate durability events. A stale
independent descriptor can authenticate its retained prefix without proving
that no later accepted records were lost.

The [metadata shadow experiment](research/restart-metadata-shadow.md) captures
one fully verified generation, exports reachable metadata nodes, reopens
normally and compares an isolated import with the rebuilt index. Its internal
implementation uses canonical framing, complete dependency checks and an owning
session that refuses reentry. Tests distinguish disposable-file failures from
live-store failures that require reopening. Source `ec5117a4d357` passed all 56
selected suites under GCC and Clang sanitizers, along with startup, collection
and metadata-observer smokes. A 52-command experiment records added export and
comparison costs after ordinary verification. Its two fixed-UTXO fixtures retain
66 and 322 arrivals; neither establishes large-history performance or a restart
speedup. The [retained evidence](research/data/metadata-shadow-2026-12-04/README.md)
includes the failed development and qualification attempts. The authority
decision remains a proposal: these files supply no startup shortcut, persisted
authority or production guarantee.

The [startup attribution study](research/startup-attribution.md) measures
validation and private index construction during the existing startup path.
It retains paired raw samples across four signed histories, both indexed
state layouts, and three anchor choices.
