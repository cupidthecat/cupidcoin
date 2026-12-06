# Validation record

Latest evidence for `3e321eb98998db10019da058881cd97ea0348ef8` is in the
[shipping-package recovery qualification](research/sustained-recovery-3e321eb98998-2026-12-05.md)
and the separate [focused winning-reorganization profile](research/winning-reorg-profile-2026-12-05.md).
They preserve the earlier failures, exact configurations and remaining qualification limits.
The [whitepaper](whitepaper.pdf) gives the concise protocol description;
this page retains results at their original revisions.

The optional [authenticated branch state](persistent-branch-state.md) and lazy undo integration merged in [PR 135](https://github.com/cupidthecat/cupidcoin/pull/135) on December 3, 2026. Hosted validation on `d9d13667b680e37b9b8fcfa7b0aae24875dea15c` passed GCC x86-64 and ARM64, Clang sanitizers, Linux and Ubuntu packaging/installation for both architectures, and native Windows x64 and macOS arm64/x86-64 wallet storage. Default-branch attestation jobs were skipped on the PR by design. The focused integration and fault-injection results, raw benchmark data and limits are recorded in the branch-state document. Full-history startup, retained roots and selected state, storage growth and pruning still require qualification; the passing checks do not establish production readiness or independent review.

The deterministic wallet, watch-only queries, UTXO pages and fee observations passed ten focused CTest suites under both GCC 13.3 and Clang 18.1 with address and undefined-behavior sanitizers on WSL x86-64, using OpenSSL 3.5.10 and SQLite 3.54.1. The end-to-end wallet CLI reported 101 checks, including multi-key spending, backup and stale-backup recovery, explicit legacy migration, exact amounts and fees, conflicting spends, two-node partition/reorganization recovery, and cursor rejection. The wallet-history suite reported 478 checks, watch CLI 81, and fee observation 115. The existing offline-payment suite still reported 121 checks. The vault tests include process-exit and injected publication failures, not device power loss. Two 31-page whitepaper builds produced the same SHA-256 digest `f8dbf844279704ab759c9cf64387f16999bf48a8cbbe5db3740300a126a3c059`. These runs are development tests, not independent security review or native Windows/macOS qualification.

The [authenticated offline payment tests](research/offline-payment.md#validation) passed eight focused suites under GCC 13.3 Debug on WSL x86-64 with OpenSSL 3.5.10 and SQLite 3.54.1. After adding the signed-file ID check, GCC passed the CLI, endpoint CLI and offline-payment suites again (121 offline-payment checks). The two-node fixture relays the signed payment, restarts the receiving node, mines and synchronizes its confirmation. The signer rejects parent amount tampering and substituted transaction IDs, while stale authenticated requests still require independent online validation. The 30-page whitepaper rebuilt twice with the same SHA-256 digest.

The pending address-history query was checked on December 3, 2026, under
WSL x86-64 with GCC 13.3 Release and Clang 18.1 Debug (ASan, UBSan and leak
detection), using OpenSSL 3.5.10 and SQLite 3.54.1. Both focused CTest runs
passed the wallet-history and CLI suites. The GCC executables reported 119
history checks and 70 CLI checks, covering gross change, pending receipts,
confirmation, reorganization, conflict removal, restart and missing
persisted inputs. The local query does not establish a durable wallet
index or public-network acceptance.

The [private wallet derivation experiment](research/private-wallet-derivation.md#validation) compares 252 disposable HKDF-SHA384 seed vectors with an independently encoded HMAC calculation and checks provider failure erasure. All 36 configured local suites passed under GCC Release and Clang ASan/UBSan; the separately built ML-DSA interoperability suite passed 1,087 checks under each compiler, including two derived-key imports. No wallet format or production recovery profile is assigned.

The [shared download tests](research/shared-block-downloads.md#validation) cover concurrent request ownership, failover, exact allowances and waiting deadlines. All 35 local configured suites passed under GCC and Clang sanitizers across focused and remaining runs. That record includes the diagnosed fortified-poll test failure, its correction, the previous-runtime negative control and the scope of the internal reviews.

The [peer cache tests](research/peer-cache.md#validation) cover bounded decoding, opt-in publication and reconnection after restart. The [frame checksum tests](research/frame-checksums.md#validation) cover the segmented hashing implementation and its old-code allocation control. The earlier integrated result covers [witness inclusion, fork recovery and mining studies](#witness-inclusion-fork-recovery-and-mining-studies). Earlier sections preserve the results at their named revisions.

Observed on December 1, 2026, for the initial 0.1.0 local-regtest core published in [commit 47e2100681a1387948e18bd2d9d277941cd7fbf5](https://github.com/cupidthecat/cupidcoin/commit/47e2100681a1387948e18bd2d9d277941cd7fbf5). Both local builds tested the same implementation. These are development checks, not an independent security audit or public-network qualification.

## Build environment

The tests ran on x86-64 Linux under WSL. OpenSSL 3.5.10 was built from source commit `938b2b47eb2a7c2d12fd0f23aa14b560249883ca` and linked statically. Python 3.12.3 ran the CLI integration suite. See [research.md](research.md) for dependency and reference-source pins.

| Build | Compiler | Configuration | Result |
| --- | --- | --- | --- |
| `build` | GCC 13.3.0 | Release; sanitizers and fuzzing off | 6 of 6 CTest suites passed |
| `build-sanitize` | Clang 18.1.3 | Debug; AddressSanitizer, UndefinedBehaviorSanitizer and parser fuzz target enabled | 6 of 6 CTest suites passed; no sanitizer report |

The core and CLI compiled with `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion`. The final builds produced no compiler diagnostics. The OpenSSL dependency itself was not built with the sanitizers, so this is not a fully instrumented provider audit.

## Observed checks

| Suite | Reported checks | Examples of behavior exercised |
| --- | ---: | --- |
| Cryptography | 69 | Actual ML-DSA signatures, tampering and context separation, pinned NIST verification data, independent SHA3-384 expectations, wallet permissions and malformed key files |
| Codec | 5,570 | Canonical transaction/block encoding, field and size boundaries, truncation, trailing data, hashes, Merkle commitments and address checksums |
| Consensus | 141 | Value conservation, duplicate spends, ownership, maturity, rewards, target arithmetic, timestamps and atomic rejection |
| Node | 62 | Signed payments, persistence, competing branches, pending conflicts, reorganization and interrupted/corrupt block logs |
| Local network | 17 | Actual localhost exchange, synchronization, transaction relay, protocol rejection and competing node histories |
| CLI | 23 | Wallet creation/reload, mining, exact decimal amounts, payment confirmation, restart replay and command rejection |

These are assertion counts reported by six suites. They are not a count of independent protocols, threat classes or exhaustive input combinations.

The CLI test creates two temporary wallets, mines 101 blocks, sends 1.25 coins with a 0.00001-coin fee, and mines one more block. It observes the recipient's balance as exactly `1.25000000`, an empty mempool, and the same height-102 state after reopening and fully verifying the stored chain. Invalid decimal amounts and an unsupported mainnet request preserve the chain.

Fork tests include a height-2 branch replacing a height-3 branch because it has greater cumulative work. Equal-work ties preserve the existing active tip. Injected persistence failure leaves the in-memory tip, UTXO state and accepted-block history unchanged, allowing a valid retry.

Storage tests distinguish an incomplete final write from a complete corrupt record. Partial final headers and payloads recover to the previous committed block. Complete records with bad headers, checksums, payloads or consensus contents fail without discarding their bytes. This does not simulate every filesystem, hardware failure, process-kill boundary or power-loss ordering.

## Parser fuzzing

Clang libFuzzer completed two bounded runs of 20,000 executions each without a crash or sanitizer report. The first began with an empty corpus. The second used the three structural seeds produced by `contrib/make-fuzz-corpus.py`: a 99-byte coinbase transaction, a 5,482-byte payment and a 239-byte block.

The seeded run used random seed `2145822667`, a maximum input length of 16,384 bytes, and completed all 20,000 executions. The seeds exercise parsing and canonical reserialization; their dummy public keys and signatures are not valid spending credentials. This short run is not sustained fuzzing, does not cover the full four-MiB block range, and does not establish the absence of parser defects.

## Reproduce locally

Build the pinned dependency with `sh contrib/build-openssl.sh`, or supply an independently installed OpenSSL 3.5 or newer. The dependency script verifies the official release archive's SHA-256 before extraction. It disables OpenSSL's own test executables; CupidCoin's suites remain enabled.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE
cmake --build build -j4
ctest --test-dir build --output-on-failure

cmake -S . -B build-sanitize -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Debug -DCUPID_SANITIZERS=ON -DCUPID_FUZZING=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE
cmake --build build-sanitize -j4
ctest --test-dir build-sanitize --output-on-failure
python3 contrib/make-fuzz-corpus.py build-sanitize/fuzz-corpus
./build-sanitize/codec_fuzz build-sanitize/fuzz-corpus \
  -runs=20000 -max_len=16384 -seed=2145822667
```

The [CI workflow](../.github/workflows/ci.yml) builds the pinned OpenSSL release on Ubuntu 24.04 and runs GCC and Clang configurations, CTest, and the seeded Clang fuzz smoke test. [The initial hosted run](https://github.com/cupidthecat/cupidcoin/actions/runs/46794041093) passed both jobs for commit `47e2100681a1387948e18bd2d9d277941cd7fbf5`. Both clean runners downloaded, checked and built the dependency; GCC passed its tests, and Clang passed its sanitizer tests and seeded fuzz run. Later revisions should be assessed against their own GitHub checks.

The whitepaper compiles with Tectonic 0.17.0. Its PDF was rendered and each page inspected; the final build had no overfull or underfull box warnings.

## Remaining validation

For this initial revision, native Windows was not a supported node build. No public peer network, production wallet, long-chain performance claim, independent consensus implementation or second cryptographic implementation had been tested. Later sections record subsequent measurements and interoperability coverage. NIST errata were read, but a full correction-by-correction provider review remains open. [Development work](roadmap.md) lists the engineering and review needed before a public testnet or release.

## Reversible chainstate development, December 1, 2026

The chainstate change based on `47d5136` passed all six CTest suites using the same GCC Release and Clang address/undefined-behavior sanitizer configurations described above. The observed consensus and node counts were 162 and 147 checks respectively. Both compiler builds completed without reported diagnostics or sanitizer errors.

New regressions compare the selected ledger against a complete branch replay after competing branches confirm the same signed transaction at different heights, including an output created and spent in one block. Switching in both directions checks the recovered coin metadata and transaction history. Restart reconstructs the same tip and ledger from the block journal. A 36-block retarget test compares the bounded validation header window with the complete ancestry at every height. Existing invalid transaction and injected persistence-failure cases continue to pass; read-only admission is tested against the same invalid transactions.

This removes repeated historical signature checks during side-branch reconstruction and full-ledger copies during individual transaction admission. It does not establish a sustained throughput or memory-use benchmark. Accepted blocks and their deltas still reside in memory; block-level copies and startup replay remain.

## Encrypted wallet integration, December 1, 2026

The combined chainstate and wallet implementation (`e3013d1`) passed all six CTest suites under GCC Release (24.18 seconds) and Clang with address/undefined-behavior sanitizers (37.38 seconds). No sanitizer error was reported. The crypto suite reported 123 checks, consensus 162, and node 147. The seeded parser fuzz target completed another 20,000 executions. These are local WSL results.

Wallet tests exercise encryption, wrong passphrases, modified authentication data and ciphertext, malformed lengths, file permissions, overwrite prevention, migration, backup, restore and signed payments. The wallet implementation still holds a single signing key. Passphrase rotation, deterministic recovery, memory locking and independent security review remain outstanding. The migration command does not delete the original plaintext wallet. The Linux file-publication path was tested; the non-Linux POSIX fallback was not.

## Durable chainstate and paged synchronization, December 1, 2026

The integrated implementation in `8c89f0af96268728e8e6d5a2997eacc258c55cbc` passed eight CTest suites with GCC 13.3.0 Release and Clang 18.1.3 Debug using AddressSanitizer and UndefinedBehaviorSanitizer. Both linked freshly built, pinned OpenSSL 3.5.10 and SQLite 3.54.1. The final incremental builds emitted no compiler diagnostics. The initial clean GCC build on the Windows-mounted source directory reported sub-second filesystem clock skew; a subsequent build completed without that warning. OpenSSL and SQLite themselves were not sanitizer-instrumented.

| Configuration | CTest result | Elapsed time |
| --- | ---: | ---: |
| GCC Release | 8/8 passed | 40.28 s |
| Clang ASan/UBSan | 8/8 passed | 63.99 s |

| Suite | Reported checks | Added or retained coverage |
| --- | ---: | --- |
| Cryptography | 141 | NIST verification, application context, encrypted wallet, independent Argon2/Libgcrypt container fixture |
| Codec | 5,705 | Canonical encoding, bounded framing, truncation and malformed messages |
| Consensus | 162 | Monetary bounds, signatures, maturity, cumulative work, targets, timestamps and reversible state |
| Node | 148 | Signed payments, competing branches, pending conflicts, restart and reorganization |
| Network | 84 | Paged headers, retarget boundaries, interrupted synchronization, side-branch continuation and malformed peers |
| Storage | 62 | Atomic migration, cached restore, full verification, reindex, corruption and injected WAL failures |
| CLI | 41 | Encrypted wallet workflows, height-102 confirmed payment, verify/reindex equivalence and rejection without state change |
| Dependency builders | 23 | Verified source extraction, corrupt archives, preserved developer sources, failure cleanup and build locks |

These are reported assertion counts, not a measure of independent threat coverage. The dependency suite compiles synthetic fixture sources with stubs; separate real builds successfully produced both pinned libraries. A negative control against the former OpenSSL builder failed because it reused an unverified extracted directory. The current builders extract fresh sources from checked archives.

The storage suite installs a forwarding SQLite VFS to inject WAL write failure, `SQLITE_FULL`, synchronization failure and abrupt child-process exits. Reopening must recover a complete old or new accepted state. An ambiguous write failure makes the live Node unavailable until reopened. Tests cover missing and empty authoritative databases, old-binary appends to the frozen journal, the import-commit/marker-publication gap, corrupted derived rows, and reindex rejection of damaged or consensus-invalid canonical block bodies. A separate internal reviewer reproduced the migration and repair defects before their correction and rechecked the fixes. This was an internal engineering review, not an independent professional security audit.

Both parsers completed seeded Clang libFuzzer runs without a reported sanitizer failure:

| Target | Executions | Seed | Configured maximum input | Observed run time |
| --- | ---: | ---: | ---: | ---: |
| `codec_fuzz` | 20,000 | 591657627 | 16,384 bytes | 15 s |
| `chainstate_fuzz` | 20,000 | 3489511884 | 16,384 bytes | 92 s |

The codec corpus begins with the three structural transaction/block seeds. The chainstate corpus begins with five independently assembled outpoint, coin and undo-delta encodings. Both targets require successful parsing to round-trip canonically. The chainstate run paused while its external symbolizer resolved a newly covered function, then completed normally. These short runs do not cover the full four-MiB block or sixteen-MiB delta range and do not establish sustained fuzzing coverage.

Reproduce the integrated configuration from a fresh checkout:

```sh
sh contrib/build-openssl.sh
sh contrib/build-sqlite.sh
cmake -S . -B build-gcc -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite" -DCUPID_BENCHMARKS=ON
cmake --build build-gcc -j4
ctest --test-dir build-gcc --output-on-failure

cmake -S . -B build-clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Debug -DCUPID_SANITIZERS=ON -DCUPID_FUZZING=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-clang -j4
ctest --test-dir build-clang --output-on-failure
python3 contrib/make-fuzz-corpus.py build-clang/fuzz-corpus
./build-clang/codec_fuzz build-clang/fuzz-corpus \
  -runs=20000 -max_len=16384 -seed=591657627
python3 contrib/make-chainstate-corpus.py build-clang/chainstate-fuzz-corpus
./build-clang/chainstate_fuzz build-clang/chainstate-fuzz-corpus \
  -runs=20000 -max_len=16384 -seed=3489511884
```

The signature measurements, raw samples and build identities are recorded in [the cryptographic benchmark report](benchmarks/crypto-2026-12-01.md). The storage measurements and their narrower timing scope are recorded in [the chainstate benchmark report](benchmarks/chainstate-2026-12-01.md). These local results do not establish public-network operation, bounded total memory, pruning, production wallet recovery, cross-platform reproducibility, or independent cryptographic and consensus review.

The updated whitepaper compiled with Tectonic 0.17.0. Its 11 pages were rendered with Poppler at 110 dpi and inspected individually. The build reported no missing references or overfull/underfull boxes, and the rendered equations, tables, citations and page boundaries were readable without clipping.

## Confirmed-input mempool fee policy

The GCC 13.3 Release build passed all eight CTest suites in 21.28 seconds. The Clang 18.1 Debug build with AddressSanitizer and UndefinedBehaviorSanitizer passed all eight in 36.10 seconds. Both used the existing pinned OpenSSL 3.5.10 and SQLite 3.54.1 libraries under WSL. The node suite reported 164 checks in each build. New cases exercise count and byte limits, equal-rate rejection, invalid signatures, conflicting spends, atomic rejection when only some needed evictions are permissible, multiple evictions, persisted restart, fee ordering and exact miner fee collection. These checks use small local policy limits and disposable regtest funds; they do not measure public-network relay capacity or bound the cost of a deep reorganization.

Tectonic 0.17.0 rebuilt the 11-page whitepaper without box or citation warnings. Poppler renders of pages 1 through 5 were unchanged; the six changed pages were inspected for clipping, readability and page breaks.

## Authoritative recovery, indexed synchronization and ML-DSA interoperability, December 1, 2026

The combined source in [774eb2a95f0afb04f0b293944f30ec5da902f968](https://github.com/cupidthecat/cupidcoin/commit/774eb2a95f0afb04f0b293944f30ec5da902f968) passed all ten CTest suites under WSL on x86-64. Both builds enabled `CUPID_CRYPTO_INTEROP`, used the pinned OpenSSL 3.5.10 and SQLite 3.54.1 installations, and compiled the pinned mldsa-native v2.1.0 test implementation. OpenSSL and SQLite were not sanitizer-instrumented. The final builds emitted no C/C++ compiler diagnostics; Make reported sub-second timestamp skew on the Windows-mounted source tree.

| Configuration | Result | Elapsed time |
| --- | ---: | ---: |
| GCC 13.3.0 Release | 10/10 suites passed | 40.31 s |
| Clang 18.1.3 Debug, ASan/UBSan | 10/10 suites passed; no sanitizer report | 63.75 s |

| Suite | Reported checks |
| --- | ---: |
| Cryptography | 141 |
| Codec | 5,705 |
| Consensus | 1,786 |
| Node | 164 |
| Network | 246 |
| Storage | 180 |
| ML-DSA known answers | 1,313 |
| ML-DSA independent implementation | 973 |
| CLI integration | 41 |
| Dependency builders | 23 |

These are assertion counts. They do not count independent attack classes or establish exhaustive coverage. The CLI suite uses temporary wallets and disposable regtest blocks; it does not perform the owner's launch mining or first transfer.

The storage regressions reproduce a loss of accepted progress in the former implementation: a nonempty, schema-free SQLite file could replace the authoritative database and cause startup to import the obsolete journal. The corrected startup rejects unsupported or incomplete authoritative schemas before changing the journal mode or creating tables. A second negative control reproduced a subtler effect: rejecting invalid metadata could still checkpoint and remove its uncheckpointed WAL during connection close. The corrected close policy preserves the exact database and WAL bytes after rejection. Legitimate interruption before import, committed import before marker publication, full verification and reindex repair continue to pass. These are selected crash boundaries, not every possible filesystem or power-loss ordering.

The active-height index regressions cover a 56-block fork in both directions, an equal-work tie, a shorter branch with greater cumulative work, invalid-block rejection, a persistence callback failure across vector growth, and restoration failure that leaves the existing index intact. Network tests use unknown and losing-branch locator entries and restart the node before checking active membership. The index removes full-path construction from greetings, locators and header-page assembly. It remains proportional to chain height, and a complete synchronization still needs a global work budget.

The cryptographic fixture contains 25 NIST ML-DSA-65 key-generation cases, 30 signing cases, 15 verification cases, and all 210 cases in the pinned Wycheproof verification file. The generator reproduced the committed fixture exactly. Both implementations pass the official data and exchange signatures at eleven message lengths, including the empty message. Tests also exercise incorrect context, tampering, selected noncanonical encodings, and a complete independently signed consensus transaction. The data includes only the selected external pure ML-DSA-65 modes; it does not cover every ACVP mode or parameter set.

Separate negative controls confirmed rejection of changed extracted source, an oversized archive, malformed fixture bytes and missing fixture contents. An incremental-build check modified a disposable source copy and observed failure before the independent oracle's object file changed. CMake verifies the source during configuration and before each oracle build. The test dependency is not linked into the node. These checks establish finite interoperability evidence, not FIPS certification, side-channel resistance or independent professional review.

To reproduce from a checkout with the pinned OpenSSL and SQLite installations built as above:

```sh
python3 contrib/prepare-mldsa-test.py
cmake -S . -B build-gcc -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
  -DCUPID_CRYPTO_INTEROP=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-gcc -j4
ctest --test-dir build-gcc --output-on-failure

cmake -S . -B build-clang -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCUPID_CRYPTO_INTEROP=ON -DCUPID_SANITIZERS=ON -DCUPID_FUZZING=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-clang -j4
ctest --test-dir build-clang --output-on-failure
```

The CI matrix enables the independent implementation for both compilers and retains the seeded parser fuzz jobs. The local results above do not include a new fuzz campaign. The [fixture provenance](../tests/data/mldsa65_vectors.md), [threat model](threat-model.md) and [protocol change process](protocol-changes.md) define the evidence, assumptions and review requirements that remain.

Tectonic 0.17.0 rebuilt the 12-page whitepaper without box or citation warnings. Every page was rendered with Poppler at 100 dpi and visually inspected. The final bibliography-spacing adjustment changed only the last two pages; those pages were rendered and checked again.

## Sparse block validation, December 1, 2026

The combined implementation and benchmark in [a0eccc2a8a0b717482639167f56315062212f427](https://github.com/cupidthecat/cupidcoin/commit/a0eccc2a8a0b717482639167f56315062212f427) passed all ten CTest suites. The configurations match the preceding integration, with `CUPID_BENCHMARKS=ON` added. GCC 13.3.0 Release completed in 41.16 seconds; Clang 18.1.3 ASan/UBSan completed in 65.65 seconds. Both builds reported 3,454 consensus checks; all other suite counts remained as listed above. No C/C++ compiler diagnostics or sanitizer findings were reported. Clang's Make run reported sub-second timestamp skew on the Windows-mounted source directory.

Regression expectations specify the exact net spent coins, surviving outputs, transaction history and resulting ledger from fixture values. Cases include two chained signed spends, forward references, repeated use of parent and staged outputs, attempted use of the current coinbase under a zero-maturity profile, late invalid signatures, excessive rewards, callback failure and a reorganization that restores the original coin without resurrecting the intermediate output. Existing cached restore, reindex, full verification, network and wallet integration checks continue to pass.

The allocation harness sweeps failures through block acceptance and checks the complete ledger, selected tip, work, arrival order and active identifiers after rejection. Additional callbacks forbid C++ allocations after successful persistence on both an active extension and a winning fork. A valid chain with 8,192 untouched UTXOs accepts a small next block within a loose 2,048-allocation budget. The tests count ordinary C++ allocations; they do not simulate OpenSSL/SQLite C-allocation failures or every allocator/platform combination.

Internal review found one test-fixture defect: a coinbase exceeded `MAX_OUTPUTS`. The fixture was corrected to 64 blocks with 128 outputs each before the recorded tests ran. No unresolved source-review finding remained. This review is internal engineering evidence, separate from the required independent professional assessment.

The [benchmark report](benchmarks/block-validation-2026-12-01.md) records the method, all 360 timing samples, 360 separate allocation samples and their limits. A separate Clang sanitizer run passed six small benchmark cases. CI builds the benchmark and runs those small correctness cases in both configurations. The measurements compare two current APIs sharing a validator over synthetic state; they do not establish whole-node throughput or bounded total memory.

Reproduce the full suites with the preceding section's commands and add `-DCUPID_BENCHMARKS=ON`. The [first hardening PR's hosted run](https://github.com/cupidthecat/cupidcoin/actions/runs/46810586634) passed GCC, Clang sanitizers and both 20,000-execution seeded fuzz runs before PR #17 merged. That run predates this sparse-validation change; this revision's hosted checks are attached to its own pull request.

Tectonic 0.17.0 compiled the 14-page whitepaper without box or citation warnings. Every page was rendered with Poppler at 90 dpi and inspected. A final clarification of the historical benchmark scope changed only page 9; the remaining rendered pages were byte-identical, and page 9 was inspected again.

## Synchronization operation budgets, December 2, 2026

The source integration in [27c31321cbe49be211e58879b4bba8bf60119b11](https://github.com/cupidthecat/cupidcoin/commit/27c31321cbe49be211e58879b4bba8bf60119b11) passed all ten CTest suites with the same pinned dependencies and options as the sparse-validation integration. GCC 13.3.0 Release completed in 47.76 seconds; Clang 18.1.3 ASan/UBSan completed in 73.44 seconds. The network suite reported 294 checks and CLI integration 53. Other suite counts remained unchanged. Both configurations also passed the six-case block-validation benchmark smoke run. No compiler diagnostics or sanitizer findings were reported; both Make builds reported sub-second timestamp skew on the Windows-mounted source directory.

The new regressions exercise a block cap inside a page, restart and losing-fork resumption, exact byte accounting across multiple connections, completion including the final `DONE` frame, known-header traffic, and refusal of an advertised payload before reception or allocation. Timing cases use a stalled or partially sending peer and a short shared deadline. They also cover zero, negative and extreme durations, connection retries, malformed types and lengths, duplicate CLI options and incomplete exchanges. A received invalid frame remains an error when its invalidity is already known; budget exhaustion cannot certify a payload that was never received.

A negative control compiled a separate source copy with the operation byte counter reset at every page. The network regression rejected it at the intended cross-page accounting assertion. The tracked implementation was unchanged during that check. Internal review read all five changed source/test files and found no unresolved correctness defect. It did not replace the required independent security review.

The operation limits are cooperative. They constrain unknown body requests, admitted frame data and socket waits; an already running acceptance unit can finish after its deadline. Tests do not establish preemption of cryptography or durable storage, aggregate limits over repeated calls, bounded retained history, multi-peer scheduling or public-network readiness.

The accompanying [FIPS 204 correction map](research/fips204-openssl-2026-12-01.md) is source/document inspection with artifact-provenance checks. It ran no new runtime provider tests and is separate from the recorded NIST/Wycheproof and interoperability suites. The [sparse-validation hosted run](https://github.com/cupidthecat/cupidcoin/actions/runs/46812331073) passed both compiler jobs, benchmark checks and seeded fuzz runs before PR #19 merged; the current synchronization revision has its own pull-request checks.

Tectonic 0.17.0 compiled the updated 14-page whitepaper without box or citation warnings. All pages were rendered with Poppler at 90 dpi and visually inspected for readable equations, tables, references and page boundaries.

## Streaming block-body storage, December 2, 2026

The integrated source [bd4327d0530b7484c6251b829176254a4b4020a6](https://github.com/cupidthecat/cupidcoin/commit/bd4327d0530b7484c6251b829176254a4b4020a6) passed all ten CTest suites. GCC 13.3.0 Release completed in 52.15 seconds; Clang 18.1.3 Debug with ASan/UBSan completed in 73.88 seconds. Both enabled the independent ML-DSA tests and benchmarks and used the same pinned OpenSSL 3.5.10 and SQLite 3.54.1 dependencies. The changed suites reported 3,930 consensus, 168 node, 298 network and 209 storage checks; CLI remained at 53, and the cryptographic, codec and dependency counts were unchanged. No compiler or sanitizer findings were reported. Make reported sub-second timestamp skew on the Windows-mounted source directory.

New cases cover owning signed and side-branch bodies after later reads, additions and node destruction; explicit genesis and unavailable-store handling; missing bodies; invalid lengths, encoding, identity or checksums; and coherent body/checksum replacement that disagrees with the loaded index. A failed reorganization body read preserves the tip, ledger, arrival order, pending transactions, mempool file and database row count. Restoring the damaged body permits a successful retry. Cached restoration rejects a late corrupt record or source exception without publishing the partial chain. Existing reindex repair and WAL/crash-recovery tests continue to pass.

Internal source review added a guard requiring prepared persistence bytes to match their index digest, with a rollback regression. The first focused build also exposed a stale test-helper call after the body API change; its fixture now retains and independently replays its own blocks. Both issues were corrected before the successful integration above. Reorganization policy tests keep pending priority and ancestor-to-tip fee ties, then reject a recovered payment when the winning branch spends its input.

Both full builds passed the six-case block-validation benchmark check and `contrib/check-block-body-bench.py`. The latter runs ten fresh processes per compiler configuration: separate 16-block/two-spend fixtures for the ordinary and observed-allocation executables, followed by open, verify, reindex and deliberate body-retention modes. It requires unchanged fixture/state identity, successful streaming and positive-control checks, and correctly reported observation availability. CI runs the same checks without timing or RSS thresholds.

The [synchronization PR's hosted run](https://github.com/cupidthecat/cupidcoin/actions/runs/46815422678) passed both compiler jobs and the seeded parser fuzz runs before PR #21 merged. Those results precede this storage revision; the storage pull request carries its own checks. This milestone removes permanent decoded-body retention and all-body startup vectors. It does not bound headers, undo, transaction history, the active ledger, deep-reorganization candidates, or total process memory.

The [block-body report](benchmarks/block-bodies-2026-12-02.md) records 42 successful fresh-process invocations at that source revision, including three samples per operation/executable/profile and deliberate retention controls. Raw captures, logical fixture identities and source/binary/dependency hashes were checked separately from the timing collection. All 18 primary observed operations returned the selected allocation classes to zero and held at most one canonical-body-sized buffer; the controls detected full-history retention and release. Total C++ live requested memory and ordinary RSS still increased with retained metadata. The report records the exact scope, clock-accounting differences, cache conditions and remaining limits. These measurements precede the coin-view change below.

## Owning coin views, December 2, 2026

The combined source [423354d0a6d8bf0561e7ba260c3b15c0ec467545](https://github.com/cupidthecat/cupidcoin/commit/423354d0a6d8bf0561e7ba260c3b15c0ec467545) passed all ten CTest suites with the same configurations and pinned dependencies. GCC 13.3.0 Release completed in 48.59 seconds; Clang 18.1.3 Debug with ASan/UBSan completed in 75.46 seconds. Both enabled independent ML-DSA tests and benchmarks. Consensus reported 3,991 checks; node, network, storage and CLI remained at 168, 298, 209 and 53. Crypto, codec, NIST-vector, independent-implementation and dependency-builder suites reported 141, 5,705, 1,313, 973 and 23 checks. Both six-case block-validation checks and both ten-process body-benchmark checks passed. No C/C++ compiler diagnostics or sanitizer findings were reported. Make reported sub-second timestamp skew for generated build files on the Windows-mounted source directory; the changed sources compiled and linked.

The new tests use a separate vector-backed view whose scratch value is invalidated on every lookup. Exact fixture values specify the expected fee, spent coins, surviving outputs and history for a two-input transaction followed by an in-block spend. Every successful lookup position is replaced in turn by a typed read failure, requiring the original error to propagate and accepted state to remain unchanged. Additional cases distinguish authoritative missing inputs from unavailable reads, reject a late invalid signature, and retain both coin-only and history-only genesis rejection. Interface query counts stay the same with zero, 1,024 or 16,384 unrelated entries; this is not a latency or backend-memory measurement. Compile-time checks reject constructing the resident adapter from a temporary ledger.

Internal review checked the validator, its wrappers and node callers. Resolved spent coins remain owned through undo staging; no borrowed database/scratch pointers are retained. Mempool filtering rethrows `CoinViewError` before its invalid-transaction catch. Existing allocation-failure sweeps, no-allocation publication checks, side-branch replay, persistence failure and crash-recovery tests continue to pass. The interface adds no persistent adapter and preserves all consensus, encoding and transaction-history rules. The [history analysis](research/transaction-id-history-2026-12-02.md) records why removing the historical-ID set would require separate review.

Tectonic 0.17.0 compiled the updated 16-page whitepaper without box or citation warnings. All pages were rendered with Poppler at 90 dpi and inspected for readable text, equations, tables and references. The recorded memory/timing experiment remains tied to its earlier source revision; rebuilding the combined source for these checks does not replace those historical measurements.

## Scoped SQLite views, December 2, 2026

Source [e2596e55e96b75a927f798361e60e889f129a663](https://github.com/cupidthecat/cupidcoin/commit/e2596e55e96b75a927f798361e60e889f129a663) passed all ten CTest suites: GCC 13.3.0 Release in 50.77 seconds and Clang 18.1.3 Debug with ASan/UBSan in 74.93 seconds. Both used the pinned OpenSSL 3.5.10 and SQLite 3.54.1 libraries, enabled the verified independent ML-DSA source and benchmarks, and passed the six-case validation and ten-process body-benchmark checks. Storage increased to 330 checks; the other nine suites retained the counts recorded in the previous section. Both Clang fuzz targets built. No C/C++ compiler diagnostics or sanitizer findings were reported. Make emitted sub-second timestamp/clock-skew warnings on the Windows-mounted build directories; source compilation and linking completed.

The SQL-backed fixture checks exact fees and net block deltas from real signed spends, including an in-block dependency, invalid ordering and a late bad signature. Owned coin values survive the view and database connection. A valid block with an empty coinbase output list establishes the history-only, nonempty-ledger case. A second WAL connection changes coins, history and tip before the callback's first coin lookup: every read in the callback sees the earlier snapshot, while the next scope sees the new state.

Tests require wrong-tip rejection before a callback, strict coin storage types/lengths/checksums/fields, normal and exceptional reader release, preserved caller and allocation exceptions, and rejected nested loads/commits without poisoning a healthy store. The test VFS injects actual SQLite pager read errors into coin, history and emptiness queries. A test-only connection capture simulates a lost snapshot and an authorizer refuses transaction cleanup; operational errors remain typed, unresolved cleanup poisons the store, and an existing caller exception retains its identity. No raw connection handle or fault control was added to the production API.

Submission regressions compare the selected ledger, tip, pending transactions and exact mempool-file bytes after failed reads. A recoverable lookup error permits a successful retry and restart. A refused read-transaction cleanup must occur before any pending-state publication and requires reopening. The initial checkpoint test failed because a newly opened probe connection had not initialized its pager and reported `SQLITE_OK` with `-1/-1` counters. The probe now performs and finalizes a schema read first; the strict active-reader `BUSY` check and completed-truncation `0/0` assertions remain intact. The corrected focused gates passed all three consensus/node/storage suites before the full runs.

This milestone changes transaction submission only. Block acceptance, pending-state refresh and startup still use the resident ledger. It neither authenticates hostile local storage nor bounds all node memory, callback duration or WAL growth. The [decision record](research/sqlite-coin-views-2026-12-02.md) specifies the later branch-validation and startup work needed to remove the resident state. Existing benchmark measurements keep their original source revisions and were not rerun as performance claims for this change.

Tectonic 0.17.0 compiled the 17-page whitepaper without box or citation warnings. Poppler rendered all pages at 90 dpi: the first six match the previously inspected images, and every changed page was inspected for text, equations, tables and references. A final layout-only source edit produced identical page images.

## Wallet recovery and publication, December 2, 2026

Combined source [cf6841d5e6bf53319ddc66dfc741a391fae3d6dd](https://github.com/cupidthecat/cupidcoin/commit/cf6841d5e6bf53319ddc66dfc741a391fae3d6dd) includes the wallet source `5ad45797bbf317b7aac970d18c6bd479f93344ca` and scoped database views `e2596e55e96b75a927f798361e60e889f129a663`. All twelve CTest suites passed: GCC 13.3.0 Release in 65.03 seconds and Clang 18.1.3 Debug with ASan/UBSan and leak detection in 100.83 seconds. Both builds used pinned OpenSSL 3.5.10 and SQLite 3.54.1 and enabled the verified independent ML-DSA source and benchmarks. Both six-case validation and ten-process body smokes passed; Clang built both parser fuzz targets. No compiler or sanitizer diagnostics were reported. A manifest confirmed that all 61 source/data files remained unchanged during the gates; the later merge of the database documentation changed no code or test files.

The existing ten suites retained their preceding counts, including 330 storage checks. The new `wallet_file` suite passed 124 checks, and `wallet_cli` passed 79. Symbol inspection of both production executables found neither the wallet testing namespace nor its hook-state symbol. The filesystem callbacks are compiled only into a separate object linked to the dedicated test executable; production code exposes no activation mechanism.

File tests use the independently encrypted v1 fixture. They inject short/interrupted writes, disk-full writes, file synchronization errors, close errors including `EINTR`, failed publication, directory synchronization errors, failed readback and corrupted writes. The close-error fixture immediately reuses the released descriptor and proves that cleanup does not close it again. The ordinary injected-error cases before publication left the destination absent and removed the current temporary; this is not a guarantee that cleanup cannot itself fail. After publication, directory/readback failure preserves the final file and source bytes; damaged content must fail authentication rather than report success. Six child exits stop after temporary creation, partial write, file synchronization, close, publication and directory synchronization. The final name is absent before publication and contains the complete fixture afterward; interrupted temporary files retain private permissions.

CLI tests compare node-file and source-backup bytes while creating, inspecting, backing up, restoring and migrating wallets with damaged node data. They cover a running node, incorrect passwords, a truncated backup, an occupied corrupt destination, lost-device restoration, stable lock identity, concurrent initialization of the two wallet formats and concurrent migration. A restored wallet mines disposable mature regtest outputs, signs a payment and submits it successfully. This demonstrates usable recovered signing material; the independent fixture also verifies the exact public key and direct signing behavior.

Focused GCC and Clang gates passed before integration. Source review by the implementer and two other internal reviewers found no remaining defect. These are Linux/WSL results with a live kernel; process exit and readback do not establish power-loss durability. Native Windows and other POSIX publication remain tracked in [#26](https://github.com/cupidthecat/cupidcoin/issues/26). Deterministic recovery, address rotation, transaction history, the GUI and independent professional review remain open production-wallet requirements. The v1 encoding and cryptographic parameters were not changed.

Tectonic 0.17.0 compiled the updated 17-page whitepaper without box or citation warnings. All pages were rendered with Poppler at 90 dpi. The first eight match the previously inspected paper; all nine changed pages were inspected, including wallet behavior, validation claims, tables and the added Linux references.

## Pending-state publication, December 2, 2026

Source `4f7405f80f1e271cc24872e3938f454e3bff9da2` prepares pending state before committing a selected block. Integration revision `e34d85ba28da644461206e51f236ccedf4251b17` adds the merged database/wallet documentation without changing those source or test files. The final focused gates passed all four consensus, node, storage and mempool suites: GCC 13.3.0 Release in 5.70 seconds and Clang 18.1.3 Debug with ASan/UBSan in 10.85 seconds. Their respective counts were 4,040, 168, 330 and 2,388. Both mempool runs reached 385 precommit allocation failures before the commit boundary.

The full integration at [e34d85ba28da644461206e51f236ccedf4251b17](https://github.com/cupidthecat/cupidcoin/commit/e34d85ba28da644461206e51f236ccedf4251b17) passed all thirteen CTest suites: GCC Release in 65.59 seconds and Clang Debug with ASan/UBSan in 98.99 seconds. Both used pinned OpenSSL 3.5.10 and SQLite 3.54.1, enabled the source-verified independent ML-DSA tests and benchmarks, and retained the preceding suites' counts apart from the additional consensus and mempool checks above. The full CTest logs reported no sanitizer findings. The pinned dependencies themselves were not sanitizer-instrumented.

Each full build passed all six block-validation smoke cases and the body smoke's ten fresh processes. Clang built `codec_fuzz` and `chainstate_fuzz`; those targets were not executed in this local gate. Before/after manifests confirmed that all 62 source and fixture files remained unchanged. No C/C++ compiler diagnostics were reported; Make emitted future-timestamp/clock-skew warnings up to 0.41 seconds on the Windows-mounted files. The evidence is retained in `build/test-full-{gcc,clang}.log`, the matching compile/smoke logs, and `build/publication-source-manifest.json`.

The actual negative control compiles the final `tests/mempool_tests.cpp` against the previous GCC Release core library and headers from source equivalent to `cf6841d5e6bf53319ddc66dfc741a391fae3d6dd`. It uses the same pinned OpenSSL/SQLite libraries and Linux `--wrap=fsync` link option as the repaired test. Test-source SHA-256: `bd828e3abbaf12b9d7e8634508d8e6894dcfd8e10fca8bc798cd605cf3ce423e`. Previous core-library SHA-256: `52aad268cea94eb436daac207bac7ff4caa908b8bb6f2c96f41de944522b41af`. The old program exits 1 with `test failed: committed confirmation leaves coherent pending state despite allocation failure`; the control wrapper exits 0 only after checking that exact result. The repaired implementation passes the same assertion. This uses the old implementation, not a simulated substitute for the bug.

The dedicated test executable replaces ordinary scalar/array C++ allocations and installs a SQLite commit hook on its captured test connection. Returning zero allows the database commit to proceed while the next C++ allocation fails; a separate case vetoes commit. No SQL runs inside the hook. Read-only probes check the durable selected tip after the operation returns. These controls are absent from the production API and do not inject failures into SQLite or OpenSSL's C allocators.

Before commit, the sweep compares the complete ledger, arrival order, selected/durable tip, pending IDs and existing file bytes. After a successful commit, tests require coherent pending membership through confirmation, a conflicting spend and a winning reorganization. They retain existing-pending priority and recovered ancestor order, check losing branches, recognize known-block retry, and mine valid surviving payments in the same process or after reopening. File tests fail publication before rename and directory synchronization after rename. They explicitly preserve the separate-file limitation: an unsaved disconnected payment is absent after restart until it is rebroadcast.

Prospective-view cases check independently specified coins and history, consumed intermediate outputs, owning results after callback completion, a losing branch at a different height and a history-only state. The 8,192-coin allocation test now reads through the prospective view while retaining its 2,048-allocation budget. The largest-height policy guard is source-reviewed; no runtime fixture claims to build a valid chain at that height.

The first Clang run caught an allocator mismatch in the new test harness: `stable_sort` obtained its temporary buffer through an unwrapped nothrow allocation, while the test's replacement delete used `free`. The harness now pairs scalar/array nothrow allocation and deallocation replacements. ASan mismatch detection remained enabled, and the final focused runs and exact-source negative control were repeated. No production source changed for this correction. Initial failure logs are retained alongside the final logs. Make reported subsecond timestamp/clock-skew warnings on the Windows-mounted build files, with a maximum observed offset of 0.46 seconds; both final focused compiles and tests completed successfully.

The [publication decision](research/mempool-publication-2026-12-02.md) states the synchronous lifetime and allocator assumptions. The repair neither makes the pending file part of SQLite's transaction nor bounds deep-reorganization candidates, startup state or total memory. Existing performance measurements retain their original source revisions. Internal source reviews remain distinct from an independent security audit.

Tectonic 0.17.0 compiled the updated 18-page whitepaper without box or citation warnings. Poppler rendered every page at 90 dpi. The first six images match the previously inspected paper; all twelve changed pages were inspected, including the prospective-view description, publication limits, validation counts, tables and added references.

## Mining from persistent coins, December 2, 2026

Source [dc3c508c6a38cb52f4280fd6804a6a1584c46bd7](https://github.com/cupidthecat/cupidcoin/commit/dc3c508c6a38cb52f4280fd6804a6a1584c46bd7) replaces mining's full-ledger copy with a scoped persistent coin view. The tested integration revision [f7769e00711993ac5672e8568369e62a381e667b](https://github.com/cupidthecat/cupidcoin/commit/f7769e00711993ac5672e8568369e62a381e667b) adds the preceding publication documentation without changing this source or its tests. Focused consensus, node, storage, mining and mempool gates passed all five suites: GCC 13.3.0 Release in 9.56 seconds and Clang 18.1.3 Debug with ASan/UBSan in 22.82 seconds.

The full integration passed all fourteen suites with independent ML-DSA interoperability and benchmarks enabled. Both configurations linked the pinned static OpenSSL 3.5.10 and SQLite 3.54.1 dependencies, which were not themselves sanitizer-instrumented.

| Configuration | Full CTest result | Elapsed time |
| --- | ---: | ---: |
| GCC 13.3.0, Release | 14/14 passed | 71.05 s |
| Clang 18.1.3, Debug, ASan/UBSan and leak detection | 14/14 passed | 109.90 s |

| Suite | Reported checks |
| --- | ---: |
| Cryptography | 141 |
| Codec | 5,705 |
| Consensus | 4,040 |
| Node | 168 |
| Network | 298 |
| Storage | 368 |
| ML-DSA vectors | 1,313 |
| ML-DSA interoperability | 973 |
| CLI | 53 |
| Mining | 549 |
| Mempool | 2,388 |
| Wallet file operations | 124 |
| Wallet CLI | 79 |
| Dependency builders | 23 |

Both builds passed the six-case block-validation smoke (`--sizes 16,32 --samples 1 --warmup 1`) and the body smoke's ten fresh processes covering preparation, opening, verification, reindex and retained-body controls across both executables. Clang built both fuzz targets; this local gate did not run a new fuzz campaign. All 63 frozen source and fixture hashes remained unchanged. Build and test logs contain no compiler or sanitizer diagnostics. Symbol inspection found none of the named wallet-file, allocation or directory test controls in the production executable. Evidence is retained under `build/integration-f7769e0/`, including verbose CTest logs, build/configuration logs, smoke outputs, the manifest and final checks. Earlier focused evidence is preserved in the same directory.

The allocation fixture constructs a valid 8,192-UTXO parent and submits one signed payment before enabling a loose 2,048 ordinary-C++-allocation guard around the complete `Node::mine` operation. An independently prepared nonce-zero candidate removes nonce-search variability. Both compilers observed 469 allocations. The test compares exact block bytes, selected and durable state, pending membership and restart behavior. Setup and its independently assembled reference ledger are outside the guard. The count excludes SQLite/OpenSSL C allocations, allocator overhead and RSS; it does not establish constant total node memory.

The actual prior-code control compiles the final mining test against the preserved GCC Release library from `e34d85ba28da644461206e51f236ccedf4251b17`, with the corresponding headers and pinned dependencies. Test-source SHA-256: `48691371db053520229efed0f22a83b79c8ca8f46d97f1e17e690ca07ab59eef`. Previous core-library SHA-256: `12020b4415fb4c4b37e8576fccc558bdc721beb3164691405a03747e08854d02`. Running `--allocation-only` exits 1 with `test failed: mining does not allocate a copy of the untouched ledger`; the wrapper exits 0 only after checking that exact result. The old library is not rebuilt or altered by the control.

Real ML-DSA payments test fee rate rather than absolute fee, stable ties, checked reward accounting and fresh scores after a controlled replacement of pending bodies leaves admission metadata stale. Selected-ID and input-conflict fixtures must fail without changing state. One capacity fixture selects 511 signatures, skips a two-input payment and then fits a one-input payment, reaching 512. A separate fixture produces a 4,191,156-byte block with 463 signatures, skips the next large transaction and fits a smaller one. Tests verify selected identities, exact rewards and remaining pending transactions. These are correctness boundaries, not throughput claims.

Storage cases alter a persisted coin after admission, corrupt or replace the selected-tip metadata, inject an actual SQLite coin-page read error and deny read-transaction cleanup. An allocation fault armed at a coin-read boundary must preserve its type and release the snapshot. Failed assembly preserves the selected ledger/tip, pending transactions, file bytes and stored block count. Recoverable cases permit repair and retry; unresolved cleanup poisons the store until reopen, including if a test manually rolls back afterward. The full suite retains 385 precommit allocation checks for pending-state publication.

The [mining decision](research/mining-coin-view-2026-12-02.md) records the confirmed-input assumption and the deliberate revalidation of every bounded-pool candidate, including entries later omitted by capacity. The snapshot closes before reward construction and nonce search. The change neither alters consensus nor removes the resident ledger, historical metadata, startup work or side-branch reconstruction. Internal reviews and these local checks remain distinct from independent security review and public-network testing.

Tectonic 0.17.0 compiled the updated 18-page whitepaper without box or citation warnings. Poppler rendered all pages at 90 dpi. The first six match the previously inspected paper; every changed page was inspected, including mining policy, snapshot lifetime, historical measurement qualifications, validation claims and references. The final PDF is 137,824 bytes.

The mining change merged in [PR #33](https://github.com/cupidthecat/cupidcoin/pull/33) at `f73d0fc876ffabf94927791cf025ce4252cea8da`. All four hosted checks passed at reviewed head `1dd3f3b86309dd6b4a4a21b4102ff2100dcc4700`: [push run 46831343844](https://github.com/cupidthecat/cupidcoin/actions/runs/46831343844) and [pull-request run 46831426029](https://github.com/cupidthecat/cupidcoin/actions/runs/46831426029). Both hosted configurations passed their test and benchmark-smoke steps, and Clang passed the parser fuzz smoke. Pinned dependency caches were reused; these jobs did not rebuild those libraries from fresh archives.

## Bounded inbound scheduling, December 2, 2026

Source [9d5e08853e68a307abbeada266f12d08140c1e9f](https://github.com/cupidthecat/cupidcoin/commit/9d5e08853e68a307abbeada266f12d08140c1e9f) replaces the synchronous inbound loop with a bounded poll scheduler. Its focused GCC 13.3.0 Release gate passed all five selected suites in 46.23 seconds; Clang 18.1.3 Debug with ASan/UBSan and leak detection passed them in 64.04 seconds. Both used pinned OpenSSL 3.5.10 and SQLite 3.54.1. The suites reported node 168, network 298, storage 368, CLI 53 and new `network_server` 369 checks. The new suite took 4.84 seconds under GCC and 5.66 seconds under Clang. These are test durations, not service-latency benchmarks.

The focused builds and verbose test logs contain no compiler or sanitizer diagnostics; there were no earlier failing focused runs. All 56 frozen code/test hashes remained unchanged from base `f73d0fc876ffabf94927791cf025ce4252cea8da` plus the reviewed scheduler edits. Evidence is retained in `build/{configure,compile,test}-focused-{gcc,clang}.log` and `build/focused-source-manifest.json`.

The prior-code control builds the same final test source against the preserved GCC Release core library and headers from `f7769e00711993ac5672e8568369e62a381e667b`. The library SHA-256 is `8629a389c1d7bd4432040aebc0f6eaeb1f9f3047e2fd66633b4b927dde767729`; the test-source SHA-256 is `9bd9fc06ce829789c9240f4ddf54311631a3a7ab1524f684469284235d0278be`. `CUPID_TEST_OLD_SERVER` excludes only the later `ServeLimits`-specific cases, allowing the identical isolation case to compile against the earlier public header. The old library is not rebuilt or modified.

Peer A first receives a complete HELLO response, proving server admission, then sends only ten bytes of its next frame. Peer B receives a 2.5-second synchronization allowance, below the former server's five-second idle timeout. The old program exits 1 with `test failed: healthy peer completes while an admitted peer holds an incomplete request`. The wrapper checks that exact failure and exits 0. The repaired server completes peer B's synchronization while A remains admitted; finite service then drains A after it closes.

The dedicated test executable wraps `send`, `recv`, `accept4`, `close` and `poll`. Only its child server activates the counters and injected transfer behavior; production has no activation hook. A shared-memory trace records actual accepted descriptors, received/sent bytes, call counts, closure and reuse. Forced short reads/writes and `EAGAIN` preserve exact response bytes across a coalesced greeting, locator, body request and DONE exchange. A separate fixture uses small real socket buffers and a signed block larger than 512 KiB; a healthy payment relay completes while the first response still has unsent bytes, and the slow transfer later resumes exactly.

Credit cases cover fixed header storage, incomplete maximum-sized input, invalid-length rejection before payload admission, conservative maximum-block response reservations and released credit becoming usable again. An ACK boundary permits exactly enough input-plus-response storage, then rejects the one-byte-short case before pending memory or file contents change. Poll traces check accept and byte quanta, the 16-attempt limit, omission of a full listener and descriptor reuse. Repeated readiness with forced output `EAGAIN` cannot renew idle time; actual input trickling renews idle time but still reaches absolute lifetime. Invalid configuration is rejected before listening.

Each server child constructs and destroys its own Node; no open database connection is carried into the child for use. The child exits with `_exit` after its action returns, so these fixtures do not run a separate child leak-at-exit report. Parent leak checking and instrumented child memory/undefined-behavior checks remain enabled. These finite local tests do not establish freedom from all leaks, sustained load capacity, public peer diversity, or cross-platform socket behavior.

The [scheduler decision](research/peer-scheduler-2026-12-02.md) defines retained-frame accounting separately from transient dispatch allocations, peer metadata, kernel buffers and total node memory. Synchronous validation and storage remain cooperative with deadlines. Endpoints are still manually selected IPv4 loopback addresses; the public-network milestone remains open.

The complete integration gate tested the same source commit with interoperability and benchmark targets enabled. GCC 13.3.0 Release passed all 15 CTest suites in 74.95 seconds. Clang 18.1.3 Debug with ASan/UBSan and leak detection passed all 15 in 116.65 seconds. Both reported the fourteen preceding suites' counts listed above plus 369 `network_server` checks; the scheduler suite took 4.85 and 5.83 seconds respectively. The Clang application, tests and independent ML-DSA oracle were instrumented; the reused OpenSSL and SQLite static libraries were not.

Both configurations passed all six validation-smoke cases and the body smoke's ten fresh processes across both executables. Clang built both fuzz targets; this local gate did not run a new fuzz campaign. The pinned `mldsa-native` v2.1.0 oracle at `c9999d77599a9f0f0281ad745ad59a83f177b22c` was source-verified before building. All 68 frozen source, fixture and workflow hashes, 130 oracle input hashes and four reused dependency hashes remained unchanged. Production symbol checks found none of the named test controls, including `test_io` and the wrapped socket, polling, close and file-sync calls. Build and test logs contain no compiler or sanitizer diagnostics. Full command logs, verbose CTest output, smoke records, manifests and binary hashes are retained under `build/integration-9d5e088/`, with summaries in `result-gcc.json` and `result-clang.json`.

Tectonic 0.17.0 compiled the updated 19-page whitepaper without box or citation warnings. Poppler rendered every page at 90 dpi. Pages 1–10 are byte-identical to the previously inspected rendering; every changed page, 11–19, was inspected for layout, technical claims and references. The final PDF is 142,819 bytes.

The scheduler merged in [PR #35](https://github.com/cupidthecat/cupidcoin/pull/35) at `88a0eed41889f57a5188533a985c437420495fd2`. All four hosted checks passed at reviewed head `42b729a76f2989b33d010f647ca99db924d67736`: [push run 46836161581](https://github.com/cupidthecat/cupidcoin/actions/runs/46836161581) and [pull-request run 46836172829](https://github.com/cupidthecat/cupidcoin/actions/runs/46836172829). Both hosted configurations passed test and benchmark-smoke steps; Clang also passed the parser fuzz smoke. Pinned dependency caches were reused, so these jobs did not rebuild those libraries from fresh archives.

## Persistent active-tip validation, December 2, 2026

Source [0a3181aaabf978c276fbf12c5eeda791351e3be8](https://github.com/cupidthecat/cupidcoin/commit/0a3181aaabf978c276fbf12c5eeda791351e3be8) places direct-extension validation, SQL application and pending preparation inside one owned write transaction. The first focused GCC 13.3.0 Release gate passed six suites in 11.36 seconds; Clang 18.1.3 Debug with ASan/UBSan and leak detection passed the same suites in 25.42 seconds. Both used pinned OpenSSL 3.5.10 and SQLite 3.54.1. The counts were consensus 4,040, node 168, storage 371, new `persistent_tip` 516, mining 549 and mempool 2,688. The new suite took 1.86 seconds under GCC and 2.39 under Clang. All 65 frozen source/data hashes remained unchanged, and the build/test logs contain no compiler or sanitizer diagnostics.

Focused evidence is retained in `build/persistent-tip-focused-gcc-20261202T075935Z/` and `build/persistent-tip-focused-clang-20261202T075936Z/`, including commands, configuration, compilation, verbose test output, manifests and final checks. Source review corrected the fault fixture's SQL value length and extended-result-code comparison before those first runs. Review also tightened the production guard: observed loss of an open owner's WRITE state now latches unavailability, while ordinary propagated exceptions can still reach clean rollback and retry.

The new suite specifies a two-payment chain independently: the first spends a parent reward into a payment and change, and the second spends the first payment's output. Expected net undo removes only the parent coin, excludes the consumed intermediate output from both coin maps, and retains all introduced transaction identifiers. Tests compare exact owned coins, history, body/undo bytes, callback state, separate-reader state and reopened state. An authorizer trace confirms coin and history reads before the first mutation under one exact WRITE transaction. All query statements have finished before policy runs, and a second writer receives `SQLITE_BUSY` while that owner remains active.

Invalid fixtures cover forward references, current coinbase spending even at zero maturity, repeated inputs, duplicate transactions and historical identifiers. Six parameter mismatches share both genesis and tip hashes but are rejected before transaction acquisition. Known bodies remain no-ops without callbacks or writes; altered bodies and unknown parents are rejected. Losing, tied and winning side branches preserve their existing behavior.

Eight parent-state variants exercise missing coins, validly checksummed changed values, history disagreement, wrong tip, checksum damage, wrong SQL storage type and invalid coin encoding. Five temporary-trigger variants alter the selected SQL state before Node prepares pending transactions. A demonstrated mirror disagreement requires reopening even after test-side repair. Each attempted acceptance preserves live chain, pending transactions, file bytes and the appropriate preexisting durable state. The trigger changes roll back with their candidate.

Targeted ordinary C++ allocation failures occur at parent lookup, block insertion and selected lookup. A forwarding SQLite VFS reaches an actual coin-page read error and an actual WAL write failure during precommit spill; assertions require zero COMMIT authorizations and hook calls at those failures. Verified rollback permits retry and later reopen. A refused ROLLBACK preserves the primary exception and latches unavailability. Tests also reject nested operations without damaging a healthy outer owner, refuse adoption of an unexpected transaction, and force an actual SQLite constraint rollback before trying to continue. That last case deliberately uses the captured test handle outside the public callback contract; it proves a guard while the selected view is still alive, not support for arbitrary callback mutation or use of expired references.

A commit-hook veto and a WAL-hook error exercise distinct durable outcomes behind a failed acknowledgement. An independent reader sees the old state after the veto and the new state after the WAL error. Both leave the live node unavailable; reopening recovers the actual outcome and filters pending transactions accordingly. The hooks do not reenter SQL, and the WAL fixture restores the default 1,000-page automatic-checkpoint policy afterward.

A WAL notification also arms denial of subsequent ordinary C++ allocation. Chain publication completes. In the Node case, the prepared pending state is published before later file serialization fails; the old file remains complete, known-body retry does not rewrite it, and reopening can mine the surviving payment. These guards exclude aligned allocation forms, C allocators and process resident memory. The existing 8,192-UTXO mining guard now observes 510 allocations within its unchanged 2,048 allowance; the existing mempool sweep now reaches 435 precommit failures and reports 2,688 checks because the new path performs additional work before commit. No allocation limit or expected-state assertion was relaxed.

The private parent-phase escape, defensive no-callback return and prepared-body span/checksum guard are source-reviewed. The new public API cannot supply an arbitrary prepared update or retain a parent view, so the suite does not introduce a private-access hook to force those paths. The former public raw-update test is replaced with invalid-body and altered-known-body acceptance checks. Full startup consistency, the resident ledger, side-branch reconstruction and schema remain unchanged; the [decision record](research/persistent-tip-2026-12-02.md) lists the remaining storage work.

The complete integration gate tested [781b3230c382f70aa1414d11ca8802c937424a82](https://github.com/cupidthecat/cupidcoin/commit/781b3230c382f70aa1414d11ca8802c937424a82), combining this source with the merged peer scheduler. The adjacent CMake target additions were reconciled by preserving both complete test targets. GCC 13.3.0 Release passed all 16 suites in 76.20 seconds; Clang 18.1.3 Debug with ASan/UBSan and leak detection passed all 16 in 123.26 seconds. `persistent_tip` reported 516 checks in 1.90 and 2.87 seconds respectively. Every preceding suite retained its reported count except storage (371) and the allocation-sensitive mempool sweep (2,688); the scheduler retained 369 checks. Both builds again observed 510 ordinary mining allocations within the unchanged 2,048 allowance and 435 precommit mempool allocation failures.

Both full builds passed the six-case block-validation smoke and the body smoke's ten fresh processes across both executables. Clang built both parser fuzz targets; this local gate did not run a new fuzz campaign. The pinned independent ML-DSA oracle was source-verified before and after the gates. All 70 frozen source, fixture and workflow hashes, 130 oracle input hashes and four reused dependency hashes remained unchanged. Named production controls, including `persistent_test`, allocation, wallet-file and wrapped socket/file operations, were absent. No compiler or sanitizer diagnostics appeared. Clang instrumented CupidCoin, tests and the independent oracle; reused OpenSSL and SQLite static libraries remained uninstrumented. The complete records, result JSON, binary hashes and preserved focused evidence are under `build/integration-781b323/`.

Tectonic 0.17.0 compiled the updated 20-page whitepaper without box or citation warnings. Poppler rendered every page at 90 dpi. Pages 1–7 are byte-identical to the previously inspected rendering; every changed page, 8–20, was inspected for layout, technical claims and references. The final PDF is 147,615 bytes.

Persistent acceptance merged in [PR #37](https://github.com/cupidthecat/cupidcoin/pull/37) at `20093571aadfc00bc4a21caa9475910c0afca92a`. All four hosted checks passed at reviewed head `9250bf5dd616a5618bf041e2e42152524e2691ed`: [push run 46840996772](https://github.com/cupidthecat/cupidcoin/actions/runs/46840996772) and [pull-request run 46841009408](https://github.com/cupidthecat/cupidcoin/actions/runs/46841009408). Both configurations passed the test and benchmark-smoke steps, and Clang passed the parser fuzz smoke. Source verification ran for the independent ML-DSA oracle. Pinned dependency caches were reused, so these jobs did not rebuild those libraries from fresh archives.

## Numeric IPv4 and IPv6 endpoints, December 2, 2026

Source [5aa9eab31ee377305b205b62cfd1bcabe98bdd03](https://github.com/cupidthecat/cupidcoin/commit/5aa9eab31ee377305b205b62cfd1bcabe98bdd03) adds explicit numeric endpoints to the existing regtest transport. The first focused GCC 13.3.0 Release gate passed all eight selected suites in 85.73 seconds; Clang 18.1.3 Debug with ASan/UBSan and leak detection passed the same suites in 131.85 seconds. Both used pinned OpenSSL 3.5.10 and SQLite 3.54.1. The counts were node 168, network 298, storage 368, legacy CLI 53, scheduler 369, endpoint 271, endpoint CLI 137 and namespace 44. Endpoint C++ tests took 5.07 and 5.48 seconds, endpoint CLI 30.89 and 58.26 seconds, and namespace 2.40 and 2.79 seconds under GCC and Clang respectively. All 74 frozen source/data hashes remained unchanged; the configuration, build and test logs contain no compiler or sanitizer diagnostics.

The focused commands, manifests and complete outputs are retained in `build/endpoint-focused-gcc-20261202T083500Z/` and `build/endpoint-focused-clang-20261202T083458Z/`. These first focused runs had no failures or retries. Their selected suites did not include `wallet_cli`, which later exposed a stale startup-banner assertion in the complete gate.

The endpoint tests independently specify parser normalization, family/address bytes, formatted output and invalid-input rejection. IPv6 synchronization transfers three coinbase-only blocks, stops after one, reopens and resumes, compares exact source coins/history, then recognizes all blocks on a later call. A separate real ML-DSA-signed payment is relayed and recovered from the server's pending file. Independently assembled greeting/header/body frames are delivered in fragments and coalesced chunks. An admitted stalled IPv6 peer remains connected while another peer completes its work. Four greeting mismatches and a truncated reply preserve node state. Seventeen native fault modes exercise actual accepted descriptors, exact address lengths, unknown families, nonzero scopes, mapped-family disagreement, zero ports, unsupported address classes and exact closure/counting. Other cases force unavailable IPv6, failed `IPV6_V6ONLY`, bind conflict, a retryable pending accept error and a fatal listener error. A real `127.0.0.2` peer remains a valid loopback peer.

CLI checks cover normalized explicit-IPv6 startup output, partial/resumed synchronization, existing histories, invalid arguments on new and existing directories, and rejection before opening missing or damaged relay files. A real 101-block source creates the signed relay fixture. The namespace wrapper first verifies a distinct user/network namespace, then configures isolated `192.0.2.1/32` and `2001:db8::1/128` addresses and loopback. Real nodes exercise both non-loopback families, wildcard listeners, family isolation, loopback binding and exactly one refused remote connection attempt. `CUPID_REQUIRE_NETNS=1` made unavailable coverage a failure in the recorded gates; both emitted actual `ENDPOINT_NAMESPACE_READY` and `ENDPOINT_NAMESPACE_PASSED` markers. Failure after setup is never treated as a skip. These cases do not change the host network namespace or firewall.

The same CLI fixture was run against the preserved executable from `42b729a76f2989b33d010f647ca99db924d67736`, SHA-256 `cb90b5d981562de619d89c3ec9d845e3f411a6808c49b032dd201715b5e681e4`. It exited 1 at the explicit-IPv6 startup assertion; the recorded executable error was `expected an unsigned decimal integer`. The fixture SHA-256 was `88036b4888100594a9ca4641060067cb9dbd3067a952708ec0f1c6e3b680d266`. The old executable was copied and hashed, not rebuilt or replaced. Its actual output and identity record are in `build/endpoint-control/negative-control.log` and `negative-control.json`.

Combining the endpoint source with persistent acceptance produced [0cc13c231d7a98e56f7858078c5fed2a02ebe59a](https://github.com/cupidthecat/cupidcoin/commit/0cc13c231d7a98e56f7858078c5fed2a02ebe59a). Both complete runs passed 18 of 19 suites and failed only the old `wallet_cli` listener-prefix assertion: GCC took 116.74 seconds and Clang 199.03 seconds. Both required namespace cases passed all 44 checks. These failed runs did not reach benchmark smokes or final symbol/hash checks. All 77 source hashes were unchanged when their complete logs and Testing trees were archived in `build/integration-0cc13c2/`, alongside separate `initial-failure-gcc.json` and `initial-failure-clang.json` records.

Source [93162b626437da188da2df6c06c814a51c7139e0](https://github.com/cupidthecat/cupidcoin/commit/93162b626437da188da2df6c06c814a51c7139e0) corrects only that fixture: it compares the exact `Starting regtest peer listener at 127.0.0.1:PORT` line for the selected port. Production behavior, all other wallet assertions, timeouts, test counts and allocation allowances are unchanged. The retry helper preserves and hashes the entire initial failure archive and uses a new `build/integration-93162b6/` evidence directory.

The corrected complete gate passed all 19 suites under GCC Release in 112.64 seconds and Clang Debug with ASan/UBSan and leak detection in 202.59 seconds. Both reported all 79 wallet CLI assertions, the unchanged 271 endpoint and 137 endpoint CLI assertions, and 44 actual required namespace assertions without a skip. The endpoint C++/CLI/namespace suites took 5.18/31.29/2.40 seconds under GCC and 5.84/68.70/2.91 seconds under Clang. Storage reported 371 checks and persistent acceptance 516. All other suite counts match the combined sources, including 549 mining checks with 510 ordinary allocations within the unchanged 2,048 allowance, and 2,688 mempool checks with 435 precommit allocation failures.

Both configurations passed the six-case validation smoke and the body smoke's ten fresh processes across both executables. The independent ML-DSA oracle was source-verified before and after; Clang built both fuzz targets, but this local gate did not execute a new fuzz campaign. All 77 frozen source/fixture/workflow hashes, 130 oracle hashes, four reused dependency hashes, 19 preserved focused/control/pre-integration files and 40 initial-failure evidence files stayed unchanged. Named production test controls, including `endpoint_test`, allocation/wallet controls and all requested native-operation wrappers, were absent. The initial compilation and final test logs contain no compiler or sanitizer diagnostics; the fixture-only retry required no production recompilation. Clang instrumented CupidCoin, tests and the independent oracle; reused OpenSSL and SQLite static libraries were uninstrumented. Complete command logs, manifests, verbose test output, smokes and binary hashes are in `build/integration-93162b6/`, summarized in `result-gcc.json` and `result-clang.json`.

Child action-local nodes and sockets are destroyed before `_exit`; this omits a separate child LeakSanitizer exit sweep while parent leak checking remains enabled. Namespace coverage is one Linux host, without an external routing, NAT/firewall, sustained-load, independent-operator or native Windows/macOS result. The [endpoint decision](research/numeric-endpoints-2026-12-02.md) records address policy, pinned reference-source hashes and the remaining decentralized-network work.

Tectonic 0.17.0 compiled the updated 21-page whitepaper without box or citation warnings. Poppler rendered every page at 90 dpi. Pages 2–10 are byte-identical to the previously inspected rendering; every changed page, 1 and 11–21, was inspected for layout, technical claims and references. The final PDF is 153,047 bytes.

Numeric endpoints merged in [PR #39](https://github.com/cupidthecat/cupidcoin/pull/39) at `b0badfcbd0b01ea45ceab34a2ba14f2b956beb54`. All four hosted checks passed at reviewed head `cd03576bb2c608d7a97e476aa1174e73e143aa71`: [push run 46847931536](https://github.com/cupidthecat/cupidcoin/actions/runs/46847931536) and [pull-request run 46847942639](https://github.com/cupidthecat/cupidcoin/actions/runs/46847942639). Both configurations passed the test and both benchmark-smoke steps; Clang also passed the parser fuzz smoke. Independent ML-DSA source verification ran. Pinned dependency caches were reused. The job-step records alone do not establish required namespace execution on those hosted runners; the explicit required local result above does.

## Sparse branch reconstruction, December 2, 2026

Source [b0b0dbdec736a875610ef863219b57e6daa0c593](https://github.com/cupidthecat/cupidcoin/commit/b0b0dbdec736a875610ef863219b57e6daa0c593) replaces full resident-ledger copies during competing-branch validation with checked original/final values for touched coins and transaction identifiers. The first focused GCC 13.3.0 Release gate passed all nine selected suites in 44.75 seconds; Clang 18.1.3 Debug with ASan/UBSan and leak detection passed the same suites in 79.90 seconds. Both used pinned OpenSSL 3.5.10 and SQLite 3.54.1. Counts were consensus 4,040, node 168, network 298, storage 371, scheduler 369, persistent acceptance 516, branch 53,097, mining 549 and mempool 2,688. The new branch suite took 4.61 seconds under GCC and 21.02 seconds under Clang. All 73 frozen source/data hashes remained unchanged, and the 35-step builds and complete test logs contain no compiler or sanitizer diagnostics.

The focused commands, manifests and complete outputs are retained in `build/branch-focused-gcc-20261202T091259Z/` and `build/branch-focused-clang-20261202T091246Z/`. Both first focused runs passed without retries. Before those runs, the initial old-library control failed to compile because a braced pointer list mixed mutable and const block pointers. The fixture now names `std::array<const Block*, 3>` explicitly. That compile-only failure, original fixture hash and correction are preserved separately in `build/branch-control/initial-compile-failure.log` and `.json`; no control execution or production failure is attributed to that failed compilation.

The signed-fork fixture independently specifies coins, creation heights, coinbase flags, introduced transaction identifiers and each retained block delta. It confirms the same two chained payments at different heights on competing histories. A consumed intermediate output stays absent, a surviving same-key output changes height in both reorganization directions, and identifier cancellation does not discard coin-metadata replacement. Separate payments test disconnected-payment recovery and exact mining fees. Losing and tied branches expose unchanged selected state; winning branches expose the exact prospective state. Tests compare live state, selected SQL rows, encoded undo and body digests, separate-reader state, restart, complete verification and reindex results. A complete materialized comparison using the existing validator supplements these independently specified expectations.

Additional cases exercise genesis forks, history-only selected state, owned lookup values, known-body no-ops, changed known bodies, late signature failures, duplicate/forward/current-reward spending and header rejection before ledger reads. Public cached-restore fixtures carry inconsistent inactive undo and must fail its exact transition checks. Stored body damage and policy exceptions fail before SQL publication, preserve old state and permit the documented repair/retry. A coherent but incorrect cached undo can load, but branch application and full verification detect the inconsistency; reindex repairs derived undo from valid bodies.

A commit-hook veto and an error from the actual postcommit WAL notification retain their distinct old/new durable outcomes. Both withhold live publication and require reopening after uncertain acknowledgement. A separate WAL notification arms denial of subsequent ordinary C++ allocation: complete Chain publication succeeds, and Node publishes its prepared pending state before later file serialization fails. The old pending file remains complete; a recovered disconnected payment missing from it can require rebroadcast. The suite also observes 175 Chain preparation allocation failures and 740 Node precommit failures, comparing complete old state or the independently observed durable outcome at each boundary. A directory occupying the pending-file destination exercises the separate postcommit file boundary.

With the touched suffix fixed, the guarded candidate-acceptance call and its observing callback made these ordinary C++ allocation requests in both focused configurations:

| Untouched coins | Untouched history IDs | Losing candidate | Tied candidate | Winning candidate |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 64 | 106 | 108 | 116 |
| 8,192 | 64 | 106 | 108 | 116 |
| 64 | 8,192 | 106 | 108 | 116 |

The untouched counts describe the common ancestor; the selected two-block suffix introduces its own identifiers. Setup and complete reference copies occur outside the counter. This particular suffix uses empty coinbases to isolate the unconditional full-state copy; the signed fixtures separately exercise coin removals and metadata replacement. The allowance remains 2,048. These observations exclude aligned allocation forms, C allocators, allocator overhead and process resident memory, and are not throughput measurements or a total-memory bound.

The final fixture was also linked to the preserved core library from `781b3230c382f70aa1414d11ca8802c937424a82`, archive SHA-256 `f2865f5bad4e9488c4242c13e43814623de66d3db410272f7292940a06bf6aa2`. That actual control exited 1. It used 234/236/239 allocations for the small losing/tied/winning cases, then exhausted the 2,048 allowance on the 8,192-coin losing candidate and failed `side-branch validation does not copy unrelated resident coin/history nodes`. It stopped before the separate 8,192-history profile. The same final test source had SHA-256 `f95972ab5646e8883790867d6923aa18e20199dda32ddb6666bccfc0d67b07d5`; its new support header had `646eea696dbcfb6e4745fce6471c4b5ebea45a54e7c96fa5b736752523aaed44`. The preserved archive was not rebuilt. Actual output, executable identity, source hashes and compile records remain under `build/branch-control/` and the frozen `build/branch-evidence-b0b0dbd/` archive.

The intermediate empty parent during genesis reconstruction is private and source-reviewed; the suite does not expose a private test hook. Production still uses the resident ledger for branch reads. Extra state scales with distinct touched coins/identifiers and path length, including touched records whose final changes cancel. A deep fork can therefore touch most of the ledger. Resident history, headers and undo, startup comparison, SQL branch coordination and the disconnected-payment list remain separate storage work. The [decision record](research/sparse-branches-2026-12-02.md) gives the transition argument, reference-source comparison, rejected shortcuts and precise limits.

The complete integration gate tested [5cbaa2f1f7074b15157a9fad0bbeae75723cf1aa](https://github.com/cupidthecat/cupidcoin/commit/5cbaa2f1f7074b15157a9fad0bbeae75723cf1aa), combining this source with the merged numeric-endpoint implementation. The CMake source-list conflict was reconciled by retaining both `branch_state.cpp` and `endpoint.cpp`; both test-target additions remain. GCC 13.3.0 Release passed all 20 suites in 130.78 seconds; Clang 18.1.3 Debug with ASan/UBSan and leak detection passed all 20 in 245.57 seconds. No suite was skipped. The required namespace case again emitted both actual READY/PASSED markers and reported 44 checks. The branch suite reported 53,097 checks in 4.56 and 23.22 seconds respectively, with the same 175/740 failure boundaries and 106/108/116 allocation profiles. Every existing suite retained the combined source's count, including 1,313 vector checks, 973 independent interoperability checks, 516 persistent-acceptance checks, 549 mining checks and 2,688 mempool checks.

Both configurations passed the six-case validation smoke and the body smoke's ten fresh processes across both executables. Clang built both fuzz targets, but this local gate did not run a new fuzz campaign. All 81 frozen source/fixture/workflow hashes, 130 pinned oracle input hashes, four reused dependency hashes, the full-gate helper and 26 archived evidence files remained unchanged. Named production controls, including `branch_test`, persistent-acceptance, endpoint, allocation and wallet controls and the native-operation wrappers, were absent. Both complete builds and test logs contain no compiler or sanitizer diagnostics, and neither full gate required a retry. Clang instrumented CupidCoin, tests and the independent oracle; reused OpenSSL and SQLite static libraries were uninstrumented. Complete command logs, manifests, verbose test output, preserved focused/control evidence, smokes and binary hashes are under `build/integration-5cbaa2f/`, summarized in `result-gcc.json` and `result-clang.json`. These benchmark runs are correctness smokes, not new performance measurements.

Tectonic 0.17.0 compiled the updated 22-page whitepaper. A reference-wrapping problem found during rendering was corrected; the final build has no box or citation warnings. Poppler rendered every page at 90 dpi. Pages 1–8 are byte-identical to the previously inspected endpoint paper; every changed page, 9–22, was inspected for equations, layout, technical claims and references. The final PDF is 159,034 bytes.

[PR #40](https://github.com/cupidthecat/cupidcoin/pull/40) submitted documentation head `86c4911c7a26ee18a458b97d5b47657751d2b86d`. The [push workflow](https://github.com/cupidthecat/cupidcoin/actions/runs/46853435260) and [pull-request workflow](https://github.com/cupidthecat/cupidcoin/actions/runs/46853452477) each completed their GCC and Clang jobs successfully. Their recorded steps include the core/interoperability tests, oracle verification, both benchmark smokes and the configured Clang parser-fuzz smoke. These hosted checks reused dependency caches; they are not new dependency builds or a sustained fuzz campaign. The exact submitted head and base were rechecked before merging. Merge `5cf7394c775f60c5982c3dc18dbcac4f5e5a259a` entered main at 09:48:54 UTC on December 2, 2026, and issue #38 closed. The storage parent remains open for bounded caches, persistent branch reads, startup and pruning work.

## Coordinated manual peer runtime, December 2, 2026

Feature `a896585efc5bf6f1330737927f18eb02e4ad5ecf` introduces one Node owner for listeners, repeated outbound passes, per-peer progress/retry and stop notification. Combined source `ca93c0e6b89b0bf5c6c8356b6625b5675dfd2166` includes the merged sparse-branch implementation. Three earlier production/CLI compilations passed without claiming runtime validation. The first focused gate froze 94 source, fixture and workflow inputs and ran eleven affected suites under GCC 13.3.0 Release and Clang 18.1.3 Debug with ASan/UBSan and leak detection, using pinned OpenSSL 3.5.10 and SQLite 3.54.1.

| Initial configuration | Observed result | Elapsed CTest time |
| --- | --- | ---: |
| GCC Release | 9/11 passed; `network_runtime` and `runtime_cli` failed | 185.51 s |
| Clang ASan/UBSan | 9/11 passed; the same two suites failed | 282.89 s |

Both required namespace suites actually ran and passed; the runtime namespace reported 101 checks. The new runtime suite reached an unidentified fixture I/O deadline, and the CLI reporting suite timed out on its undrained-output progress predicate. GCC also emitted 39 `-Wmismatched-new-delete` diagnostics after inlining the fixture's matching malloc/free replacement boundaries. Production compilation had no diagnostic; neither failed CTest log reported a sanitizer diagnostic. These are failed gates, not partial evidence of complete runtime qualification.

Before any correction, `build/runtime-focused-ca93c0e-attempt1/` preserved both complete test logs, Testing trees, original production and runtime-test executables, configuration/build output, source hashes and prior controls. All frozen inputs were checked unchanged before copying. The first derived metadata parser failed to recognize CTest's dot leaders immediately preceding `***Failed`, leaving its failed-suite list empty despite correctly counting two failures. The corrected metadata names both suites and retains the original JSON alongside it; raw logs, binary hashes and Testing trees did not change.

Failure-only labels then localized the runtime timeout to a peer thread waiting for remote `accept` after the owner cancelled immediately following native nonblocking `connect`. That remote admission is not guaranteed. The corrected fixture observes an actual successful or `EINPROGRESS` connection attempt to a bound listener, one closed outbound socket, zero sent bytes, zero completed outcomes and unchanged Node history. Its wrapper preserves the native errno across stop notification. Partial-frame, idle, callback and executing-Node shutdown cases retain their assertions.

The reporting failure was `reporting-stdout-pty-full`: the PTY held 4,095 unread bytes, 289 real peer passes had completed, the runtime remained alive and the parent's inherited flags were unchanged. The fixture nevertheless required 600 passes inside its 15-second setup deadline. It now first observes actual runtime output, then uses a separate nonblocking descriptor for the same verified PTY slave to reach `EAGAIN` with at most 128 writes and 65,536 bytes. It stops probing, requires 30 further completed peer passes and retains the original five-second SIGTERM wait before any reader drains output. Other stream thresholds were not changed. Matching replacement allocation/deallocation functions have explicit noinline boundaries; warning and sanitizer checks remain enabled.

The corrected targeted GCC run passed both previously failed suites in 78.61 seconds: `network_runtime` reported 1,478 checks in 10.86 seconds, and `runtime_cli` reported 224 in 67.71 seconds. Its build was clean and all 94 frozen inputs stayed unchanged. The complete record is `build/runtime-diagnostic-20261202T105135Z/`; the verbose test log has SHA-256 `c18d14363270704584ceb7a52589dc2166b24185835723e98a5695bfb7b54036`. Earlier labelled diagnostic failures remain in separate directories. Source `af85eba6deb21bb8a49585c16a484c4f77a8d259` commits only these three fixture corrections; production source still matches the first combined gate. This targeted result does not replace the corrected full GCC and Clang gates.

The original controls have distinct purposes and retain their original fixture identity. The pre-runtime CLI from `93162b626437da188da2df6c06c814a51c7139e0`, SHA-256 `2584ccb5d60dfa2d54884e96aa369b1258b04721143e92358a5410266f7d667b`, rejected `run` as an unknown command. That is a capability check only. The initial runtime fixture's `--serialized-control` mode bound a real ingress listener, required a successful TCP connection, then blocked behind a partial outbound response. It exited 1 at `admitted stalled outbound must not block useful inbound and second outbound work`, without timing out. Its executable SHA-256 is `39d605e17127fa6bf3e942359d28710b8c358a2b4eb6cd4f091461e5342e9523`; raw control log SHA-256 is `27145d1262db9528265c150266daf541b40017ee211b7470dc7d728d194f8995`. The seven initial fixture hashes remained unchanged during that execution. Subsequent diagnostic edits are not retroactively attributed to either control.

The fixtures exercise independent useful work while an admitted outbound page remains partial, both address-family directions, full inbound slots, overlapping accepted headers and different bodies, offered pages across a reorganization, and bounded reconnect progress. SQLite cases distinguish authorizer rejection with checked rollback, refused cleanup, commit veto, a postcommit WAL-hook error and the separate pending-file boundary. These are actual API boundaries, but authorizer rejection is not a disk-device fault. Allocation observations cover explicitly armed ordinary C++ owner-thread allocations, excluding C allocators, aligned forms and RSS. Maximum-payload credit tests use invalid padded bodies followed by a valid retry, not valid maximum-size consensus blocks. Required namespace tests use isolated addresses on one host. Timed assertions are finite regressions, and timer-driven check totals can differ between configurations. Internal review and these tests do not constitute an independent security audit or sustained public operation.

A separate Clang 18.1.3 static-analyzer run examined all 19 production translation units at `af85eba6deb21bb8a49585c16a484c4f77a8d259`, using a fresh CMake compilation database, the recorded include paths and the compiler's default analyzer checkers. Every unit completed, with no reported analyzer finding. Source, helper, workflow and dependency hashes remained unchanged. This was one-translation-unit-at-a-time analysis: no cross-translation-unit mode, dependency implementation analysis or independent audit was performed. Clang's analyzer driver suppresses ordinary compiler warnings internally, so its empty diagnostics are not a substitute for the separate normal builds. The method follows Clang's [direct command-line analyzer documentation](https://clang.llvm.org/docs/analyzer/user-docs/CommandLineUsage.html).

The static-analysis record is `build/static-runtime-20261202T110803Z/`; its `result.json` has SHA-256 `27882c0ab055467cfce0bd394ac29f1d824bb0ecd02ad71c188fe3f6b8de2c57`. The helper hash is `8e05b904fbb1d26c1c310067f2fd035fa3bd486ff1ee85f75a428b86dc34ef47`. An earlier metadata-only preflight failed because Linux Git could not resolve this Windows linked worktree. Its separate `build/static-runtime-20261202T110406Z/` record remains intact; no analysis ran in that attempt. The completed run used the reviewed read-only native-Git adapter with the configured workflow and did not change repository metadata.

Both subsequent runtime-only CTest runs completed 23 of 23 suites, in 214.03 seconds under GCC and 382.34 seconds under Clang. The preserved namespace logs report 44 endpoint checks and 101 runtime checks with both isolated address families. The wrapper exited nonzero during evidence collection, after CTest and both benchmark smokes. It looked for `runtime_namespace: 101 checks passed`, while the child identifies itself as `network_runtime`. The original logs and exit records remain in `build/runtime-integration-af85eba-attempt1/` in the runtime worktree.

## ML-DSA seed recovery, December 2, 2026

The original recovery worktree passed six focused crypto and wallet suites under GCC 13.3 Release and Clang 18.1.3 Debug with ASan and UBSan. Each run executed 420 seed checks, 1,073 independent interoperability checks, 243 wallet-file checks and 79 wallet CLI checks. The later committed seed test differs only by a trailing blank line. The [recovery record](research/mldsa-seed-recovery-2026-12-02.md) describes the fixture cases and scope.

## Integrated peer runtime and seed recovery

Revision `a5dae1006e599336c9becaa4ca09125dada916a6` combines the runtime and seed recovery. Both WSL x86-64 builds used OpenSSL 3.5.10 and SQLite 3.54.1 from the pinned static archives. The Clang build instrumented CupidCoin, its tests and the independent ML-DSA implementation with ASan and UBSan and enabled leak detection. The two reused dependency archives were uninstrumented.

| Compiler | CTest | Elapsed |
| --- | ---: | ---: |
| GCC 13.3 Release | 24 of 24 passed | 121.68 s |
| Clang 18.1.3 Debug | 24 of 24 passed | 176.52 s |

Neither run skipped a suite. Both executed the required isolated network namespace tests with IPv4 and IPv6, including 44 endpoint checks and 101 coordinated-runtime checks. Each ran 420 seed checks, 1,073 independent cryptographic checks and 243 wallet publication checks. Both compiler logs were free of warnings, and neither CTest run reported a sanitizer finding. The block-validation and block-residency smokes also passed. These are bounded local tests using disposable regtest data. Public operation, native non-Linux builds and independent reviews remain outstanding.

## Witness inclusion, fork recovery and mining studies

The implementation and experiments at `28bbe6fa0526e1e6bcfeeeac640fdfe6c19f3936` ran under Ubuntu on WSL x86-64 with static OpenSSL 3.5.10, SQLite 3.54.1, the pinned independent ML-DSA oracle and benchmarks enabled.

| Build | CTest | Elapsed |
| --- | ---: | ---: |
| GCC 13.3 Release | 26 / 26 passed | 59.48 s |
| Clang 18.1.3 Debug, ASan and UBSan | 26 / 26 passed | 112.82 s |

Both namespace suites ran. The witness suite checked 269 recursive reference vectors and malformed proof cases. The node suite verified a signed payment against its original block after a reorganization. The mempool suite passed 424 precommit allocation-failure cases. The 16-block signed-payment fixture retained the expected highest-fee pair with three live signature-sized allocations at peak on both builds. Running the new fixture against the earlier recovery code reached 18 and failed its bound. The [research record](research.md#streaming-disconnected-payments) defines what the counter includes.

The two Clang parser fuzzers completed 20,000 executions each. The GCC block-validation and block-residency benchmark smoke checks passed. The verified ASERT inputs, native interval comparisons and seeded partition-model results are recorded in the [difficulty study](research/difficulty-response-2026-12-02.md). The [issuance study](research/miner-budget-2026-12-02.md) checks the C++ subsidy and codec against independent integer expectations. These experiments used synthetic inputs. Production economic parameters, public-testnet operation and independent security reviews remain open.

Two builds of the 26-page paper using Tectonic 0.17.0, the same cached bundle and `SOURCE_DATE_EPOCH=1796169600` produced identical PDF bytes (SHA-256 `d0f43db77b5b410e625f21e514bc2c1828f9899e766be6ad210439d6357809b3`).

## Owner balances and schema version 2

GCC 13.3 Release passed 27 of 27 CTest suites in 65.63 seconds. Clang 18.1.3 Debug with AddressSanitizer and UndefinedBehaviorSanitizer passed the same 27 in 100.55 seconds. Both runs used SQLite 3.54.1 and OpenSSL 3.5.10, enabled the independent ML-DSA test implementation and executed the IPv4/IPv6 namespace tests in WSL.

The owner suite exercised both directions of a reorganization, mixed coinbase maturity, an absent owner, the schema upgrade and explicit index repair. A separate writer committed during owner enumeration. The open snapshot returned the original coins and the next read detected the checksum failure. Nested queries, callback exceptions and a stale tip released the read transaction. A checksummed row that disagreed with the selected ledger made the store require reopening.

The migration fixture ran against a 4,097-output version 1 database. Denying the schema version write rolled back the new index. A child process also exited in SQLite's commit hook and, in a separate run, in the post-commit WAL hook. The parent checked the persisted schema and selected tip before reopening the node. The first exit left version 1 recoverable. The second left version 2 recoverable. These tests cover process termination with the OS and storage still running. The [research record](research.md#indexing-owner-balances) gives the scan control and disk-page measurements.

Two cached Tectonic builds of the updated 26-page paper used the same epoch as the previous revision and produced SHA-256 `1a393e136c8c1921114ae09f146208c8f7ce16bd50bf53211d3eeabefe8d5078`.

## Integrated core and 10,000-block storage run

Revision `b1c20e2856aa28fdbc2f856d1a68102d3df15e48` combines the ledger changes, owner index, source inventory and native Linux build checks. GCC 13.3 Release ran all 28 local CTest suites in 65.60 seconds. Clang 18.1.3 Debug with ASan and UBSan ran all 28 in 100.16 seconds. Both required and passed the two network namespace suites. Both seeded parser fuzzers completed 20,000 local runs. The hosted GCC jobs on native x86-64 and ARM64 also built byte-identical Release binaries within each architecture at two different paths, holding the compiler and compiled dependencies fixed. [Hosted results](https://github.com/cupidthecat/cupidcoin/actions/runs/46906866258).

Run `cmake --build build --target chainstate_bench` in a Release build configured with `-DCUPID_BENCHMARKS=ON`, then run `./build/chainstate_bench 10000`. The recorded run used GCC 13.3.0, OpenSSL 3.5.10 and SQLite 3.54.1 on an i7-13700H under x86-64 WSL2, with the temporary database on guest ext4. The benchmark generates a fresh key and makes signed self-payments in disposable regtest state. Host load and OS page caches were uncontrolled. The three cached opens and the full reindex each reproduced the expected tip, work and ledger. All 2,475 payments confirmed. This workload concentrates outputs under one owner and exercises a single branch. It does not measure public synchronization or an upper bound on startup time. [Raw samples](benchmarks/chainstate-10000-2026-12-02.json).

The resulting 27-page paper reproduced byte for byte across two cached Tectonic runs at `SOURCE_DATE_EPOCH=1796169600`. Its SHA-256 is `d84274827c21ae2bf607945c4c4d9e81b78374c4ea3419770418042dd82f0320`.

## Persistent validation of competing branches

Revision `6b81582dd20b6e4eb61687d1cde6caef00aae742` ran on Ubuntu under WSL x86-64. GCC 13.3 Release passed all 28 CTest suites in 86.09 seconds. Clang 18.1.3 Debug with ASan and UBSan passed all 28 in 138.27 seconds. Both builds required and exercised IPv4 and IPv6 network namespaces. The two Clang parser fuzzers each completed 20,000 executions.

The branch suite checked rollback before commit, recovery after commit, and visibility from a second SQLite connection while a winning fork was still provisional. It exercised 175 prepublication allocation failures in the standalone chain and 819 precommit allocation failures in the node. As a control, the new test object was linked against the older core at `4de22b1`. That build failed both the persistent-read check and the check requiring a fork to reject a disagreement on a stored coin.

The `branch_tests --fork-reads` fixture counts indexed lookups at two fork depths and two sizes of unrelated UTXO sets. Its results expose the cost of rebuilding successive competing parents from the same selected tip. [Fixture, counts and limits](research/persistent-forks.md).

Two cached Tectonic runs using `SOURCE_DATE_EPOCH=1796169600` produced identical 27-page PDFs with SHA-256 `47267f9b9181851040de93f2ff9bcb63e87763c80893cb882c1c0f7748d136d9`.

## Streaming comparison on cached open

The core and tests at `6bc0bbf99e5617d5b957d602098aa5fdf361d1c0` passed all 28 CTest suites in both local WSL builds. GCC 13.3 Release took 77.58 seconds. Clang 18.1.3 Debug with ASan, UBSan and leak detection took 123.53 seconds. Both runs exercised the required IPv4 and IPv6 namespace suites. The codec and chainstate fuzzers each completed 20,000 executions.

The storage suite passed 386 checks. Its new fixture committed a change from a separate SQLite connection between verification of stored coins and historical IDs. The open reader saw the original state, and a subsequent open detected the missing history. The test also checked a substituted history entry, a coin with a valid checksum and incorrect amount, an extra coin, rejection of a mismatched maturity rule, recovery after index repair and publication only after all comparisons succeeded. Linking the new test object against the old core at `d9e9cac` made the concurrent-commit case fail with inconsistent transaction history. Earlier intermediate CTest runs overlapped a relink and reported executable-launch failures. The results above were obtained after both builds finished.

The [same-database comparison](research/cached-ledger.md) records allocation peaks for six fresh-process opens. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` produced identical 27-page PDFs with SHA-256 `059c6dcd3cc2cc4912c2422ba13262b1e522e2f07d3c4d1825ccd79e6cad5302`.

## Indexed wallet input selection

Revision `36afbf002d2543f2979c3e015d5040fc1a04e184` passed all 28 local CTest suites on Ubuntu under WSL x86-64. GCC 13.3 Release took 76.54 seconds. Clang 18.1.3 Debug with ASan, UBSan and leak detection took 131.84 seconds. Both runs exercised the two required network namespaces and passed 189 owner-balance and payment checks. Both parser fuzzers completed 20,000 executions.

The same profile object linked with the previous selector at `d9e9cac` produced a 100-input payment and rejected a larger affordable payment. With the revised core it produced valid one- and two-input payments on the corresponding output distribution. The independent subset counter matched all 80 tested targets. The owner lookup used 16 VM steps before adding 4,096 unrelated outputs, then 17 on GCC and 16 on Clang with freshly generated keys. The coin queries recorded zero full-scan steps. [Amounts, sizes, procedure and limitations](research/wallet-input-selection.md).

The 27-page paper compiled twice from the cached Tectonic bundle at `SOURCE_DATE_EPOCH=1796169600` with SHA-256 `3461417204d2a4ba248f8eb1338e38b0561085c1d4d766bda51b7bd167053f05`. The first 12 page renders matched the previous paper and the remaining 15 were inspected.

The same Release core then completed 1,000- and 10,000-block single-owner runs. At 10,000 blocks, 2,475 submitted payments confirmed with 2,475 input signatures. Three cached opens, full verification and reindex reproduced the expected ledger. The [samples](benchmarks/indexed-wallet-2026-12-02.json) record the larger retained UTXO set and elapsed times. [Issue #59](https://github.com/cupidthecat/cupidcoin/issues/59) tracks the cost of large owner ranges. The 27-page paper with these results reproduced across two cached builds at the same epoch with SHA-256 `3295ab47087e500a16330e07cd9798b4b833f413f8769663499eb296f77f7ced`. The first 17 page renders matched the previous revision and the ten changed pages were inspected.

## Exact wallet payments and amount ordering, December 2, 2026

On a 128-output regtest reward paying 256 units per output, a payment of 255 plus a one-unit fee selected output zero in 15 owner-query VM instructions. After submission reserved that input, the next payment selected output one in 23 instructions. Reading the complete owner range took 1,033 instructions. Neither selection needed a temporary sort. Linking the same test object to the earlier core at `e4fba90` failed the early-exit cost check. The [separate SQL study](research/wallet-input-selection.md) records the read and write costs for six payment cases and three wallet sizes.

The GCC Release build passed 28 of 28 suites in 77.87 s. The Clang ASan/UBSan build with leak detection passed 28 of 28 in 125.10 s. Both included the required network namespace suites. The codec and chainstate fuzzers completed 20,000 executions apiece. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` produced the same 28-page PDF, SHA-256 `a09829cacd294359b419de8cd8a44dc8d4bfc75d4facd8fb1f16e6eaec029115`.

## Multi-input signing transcripts, December 2, 2026

The new codec checks compared the single-input and shared encoders against an independently assembled v1 envelope at every valid input position. The codec suite passed 6,092 checks. Existing consensus and wallet suites exercised signed payments through both entry points. GCC Release passed all 28 suites in 73.83 s, and Clang with ASan, UBSan and leak detection passed all 28 in 116.38 s. Both builds required the IPv4 and IPv6 network namespace tests. Both parser fuzzers completed 20,000 executions each.

The [paired study](research/signing-transcript.md) separates encoding from provider verification and records all 264 timing pairs. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` reproduced the 28-page PDF, SHA-256 `50f06c07a1903672bda3abd25e47383ddd867b31bdc00e86debc29d35a4d50cc`.

## Regtest receiving addresses, December 2, 2026

The [address comparison](research/regtest-payment-addresses.md) covers BIP 350 vectors, all 384 commitment bits, upper- and lowercase presentation, invalid spending types, padding and network mismatches. The CLI suite passed 60 checks, including a confirmed regtest payment. The original and typed address forms produced the same base transaction ID. An independent build of `a00991d` created an encrypted wallet. Both binaries displayed its original address and reported the same balance. The older binary rejected the typed spelling, and the encrypted wallet bytes matched before and after the experiment. ZXing recovered the original text from all nine synthetic QR rasters.

The GCC Release build passed 29 of 29 suites in 76.42 s. Clang with ASan, UBSan and leak detection passed 29 of 29 in 123.64 s. Both builds required the IPv4 and IPv6 namespace tests. The codec and chainstate parsers each ran 20,000 fuzz executions. The updated dependency inventory passed CycloneDX 1.6 schema validation. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` produced the same 28-page PDF, SHA-256 `6a9617af4fcdab01fdf2b46d5602310086c8304622579cef4dea95920f55a486`.

## Pending-file recovery, December 2, 2026

GCC Release passed 30 of 30 suites in 77.38 s. Clang with ASan, UBSan and leak detection passed 30 of 30 in 118.05 s. Both runs required the IPv4 and IPv6 namespace tests. Each parser fuzzer completed 20,000 executions. The recovery probe passed 21 checks on each build. Relinking the GCC test objects against the earlier `6a7ac47` library exposed both previous behaviors. Its restart retained 18 live signature-sized allocations with two available slots, and the old reader accepted an input removed between startup verification and pending recovery. The revised reader peaked at three and detected the disagreement. [Fixtures and measurement limits](research/mempool-publication-2026-12-02.md#recovering-the-pending-file).

Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` produced the same 28-page PDF, SHA-256 `7d4213cd96593800662b373707461ca548e28d52e806e6a0f8a4146eb09227fa`. The first nine page renders matched the previous paper, and the 19 changed pages were inspected.

## Cryptographic failures during payment recovery, December 2, 2026

The provider fixture passed 27 checks in each static OpenSSL build. The pinned verifier returned zero and queued a fatal allocation diagnostic when its system allocation was refused. A paired run against `d96fa66` and the revised library recorded how many payments survived each failure. [Comparison and limitations](research/mempool-publication-2026-12-02.md#when-the-signature-provider-fails).

GCC Release passed 31 of 31 suites in 76.95 s. Clang with ASan, UBSan and leak checking passed 31 of 31 in 125.58 s. Both runs required IPv4 and IPv6 namespace coverage. Both parser fuzzers completed 20,000 executions. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` reproduced the 28-page PDF with SHA-256 `b50db044419906d3a855ea97579fba484fd58a6ae8b8933b9439123dc268b410`. The first 11 page renders matched the preceding paper, and the 17 changed pages were inspected.

## Compact target decoding, December 2, 2026

The same GCC test object linked with the earlier and revised cores matched Python on 10,037 numeric targets and work values and 41,835 rejections. Refusing a large-integer allocation made the earlier core reject a valid control header. The revised proof check passed. The [timing study](research/difficulty-response-2026-12-02.md#compact-targets-and-credited-work) records the input schedule and all 56 samples.

GCC Release passed 32 of 32 suites in 75.33 s. Clang with ASan, UBSan and leak checks passed 32 of 32 in 120.29 s. Both required the IPv4 and IPv6 namespace suites. The parser fuzzers each completed 20,000 executions. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` produced the same 28-page PDF, SHA-256 `97c803c5e26d8f0b573ead8458e04b938b3a6964eccb9fa2d844eee32602a730`. Only pages six and seven changed in the rendered comparison.

## Fee variability and terminal subsidies, December 2, 2026

The [fee study](research/miner-budget-2026-12-02.md#how-uneven-fees-change-the-reward) ran offline on Windows and Linux. Two acquisitions agreed on the archived header, height, fee total, reward and transaction count for all 432 blocks. The verifier checked 11 sampled coinbase payouts and Merkle paths, reproduced the report and rejected seven damaged-archive cases. The block CSV has SHA-256 `7bdfadd35443c1753e331e9db5d3522375643a568f5cb876b4ff0fde9397d096`. The coinbase proof JSON has SHA-256 `8668f71cdf93c5272438ebbc6924618a018f2be6f180ea4b0500a3810492fd2b`.

GCC Release passed all 33 CTest suites in 75.61 s. Clang with ASan, UBSan and leak checks passed all 33 in 119.07 s. Both runs required the IPv4 and IPv6 namespace suites. Two cached Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` reproduced the 29-page paper with SHA-256 `94ae9a4ee53ede3bb1853f92bf61efa4f33932c32f327f9e7f5384230be6a750`. The first seven rendered pages matched the previous paper and the remaining 22 were inspected.

## Regtest wallet passphrase rotation, December 3, 2026

GCC 13.3 Debug passed all five selected CTest suites in 53.68 s. Clang 18.1.3 Debug with ASan and UBSan passed the same suites in 80.28 s. Both linked OpenSSL 3.5.10 and freshly built pinned SQLite 3.54.1; the dependency libraries were not sanitizer-instrumented. The suites reported 143 crypto, 420 seed recovery, 70 CLI, 380 wallet file and 108 wallet CLI checks each. The initial GCC run started before the seed recovery executable finished linking; the complete sequential rebuild and rerun passed.

Rotation tests preserve the public key and retained seed, sign independently after reopening, reject the old passphrase, and require a fresh salt and nonce. They inject short writes, failed writes, file/directory flush failures, failed close, failed rename, damaged ciphertext and staged read failure. Six process-exit boundaries leave the original or the replacement under the corresponding password. Stale expected bytes, missing targets and unsafe links cannot replace the wallet. CLI cases verify rejected confirmations, previous backup recovery, lock exclusion, and rotation with damaged node files or a live node. All payments and mining in these suites use disposable regtest data.

The [rotation record](research/wallet-passphrase-rotation.md) describes the implementation and its limits. The full hosted CI matrix, native platform publication, power-loss testing and independent review are separate from these local targeted results. Two Tectonic builds at `SOURCE_DATE_EPOCH=1796169600` produced the same 30-page PDF, SHA-256 `495d762b68fdb2d43dfe23cbbe026cf695fa4da0b4cb314381e25d5a693fd993`. The changed wallet section on page 14 was rendered and inspected.

## Multi-owner offline signing, December 3, 2026

GCC 13.3 Debug passed all seven selected suites in 48.99 s; Clang 18.1.3 with ASan and UBSan passed them in 73.31 s. The multi-owner integration fixture passed 70 checks, the deterministic wallet CLI passed 101, and the existing offline payment fixture passed 121. The new fixture checks exact parent-authenticated fees, two distinct input owners, foreign inputs, foreign and wrong locally owned change, an unissued change index, wrong passwords and vaults, changed parent amounts with unchanged totals, altered format numbers, malformed requests, and independent transaction ID approval. It also verifies that signing leaves the vault and node state untouched, that a confirmed payment credits the designated change address, and that an authenticated but stale request fails on submission. The codec fuzzer completed 20,000 executions with an additional version-three request seed. All chain activity used disposable regtest data. Two Tectonic builds at `SOURCE_DATE_EPOCH=1796256000` produced the same 31-page PDF, SHA-256 `bf1601812da68d96eb35b2a42d3100143efbf6043898c1f98c82c078377004fa`.

## Private integration profile and local RPC, December 3, 2026

After integrating the exact #85 main revision, GCC 13.3 Release and Clang 18.1.3 with ASan and UBSan each passed ten of eleven selected suites. The independent Python genesis check initially failed because its empty Merkle encoding included a nonexistent 48-byte top hash. Correcting only that test to encode the four-byte zero count made the private-test CLI suite pass all 96 checks on both unchanged binaries (24.38 s GCC and 25.92 s Clang). The remaining successful suites were consensus, network, storage, address, CLI, network runtime, runtime CLI, local RPC, local RPC CLI and local RPC runtime. These targeted results are not a full hosted matrix.

The [private-network record](research/private-test-network.md) documents the independently reproduced test genesis identifiers, cross-profile rejection and three-node loopback integration fixture, including reorganizations and restart. No public or mainnet activity occurred. Tectonic 0.17.0 compiled the revised whitepaper twice using the cached bundle and `SOURCE_DATE_EPOCH=1796256000`. The resulting 32-page PDFs matched byte for byte, SHA-256 `0c384ae7e60cb22422d0d2814d06f258fb82c31ad5139f7c2ad008776c0a609e`. Pages 1, 4, 6, 7, 14, 16 and 17 were rendered and inspected.

## Wallet history and inbound source limits, December 3, 2026

The combined Git tree `ace434df0fa26c75da6cb49b92db5bd398999add`
joined the wallet-history head `03308f0` with the inbound-limit head
`f297f5f`. A clean WSL Ubuntu 24.04 build used GCC 13.3 in Debug mode,
OpenSSL 3.5.10, SQLite 3.54.1, Qt Widgets and the pinned independent ML-DSA
test implementation. All 51 ordinary CTest suites passed as an unprivileged
user in a disposable network namespace. The separate required endpoint and
runtime namespace suites both passed. The runtime suite reported 169 checks
across its non-loopback fixtures.

The inbound-only Clang 18.1 ASan/UBSan build also passed five focused CTest
suites and the two required namespace suites. One earlier parallel GCC run
hit an IPv6 bind collision in the endpoint fixture. The endpoint retry and
the clean combined run passed.

These checks exercised the two local test profiles, wallet history and
reorganization behavior, ML-DSA interoperation, and admission from distinct
IPv4 and IPv6 prefixes. Public reachability, sustained load across independent
hosts and independent security review require separate evidence.

## Two-host private-test run, December 3, 2026

A WSL node and a separate Linux server tested bounded synchronization,
payment relay, a competing branch, payment recovery and reconfirmation over
loopback-only SSH forwards. Both nodes completed full verification at the
same height-103 tip. The [cross-host record](research/private-test-cross-host-2026-12-03.md)
contains the source revision, binary digests, reproduction steps and limits.

## Native ASERT candidate, December 3, 2026

GCC 13.3 Release and Clang 18.1.3 with address, undefined-behavior and leak
checks each passed 51 CTest suites and the two required network namespace
suites. Both native ASERT builds agreed with 135,208 generated targets and
14,000 published targets from the pinned ASERT files. The TCP fixture
resumed a competing branch across restart and selected a 35-block chain over
a 40-block chain by accumulated work. Both named profiles reopened and
verified height-100 databases created with the previous private-test build,
revision `7dda0afc6755e78ca27cceeb3ee7216d89aee518`. The [difficulty study](research/difficulty-response-2026-12-02.md)
describes the anchor, rounding and reproduction commands.

Two cached Tectonic 0.17.0 builds of the 33-page paper at
`SOURCE_DATE_EPOCH=1796169600` produced SHA-256
`575bdc3430959f4a4d6a2f8faea176b3856b84eab56383d90dae4f80a6efd6ae`.
Poppler renders of pages 1 through 6 matched the previous paper. Pages 7
through 33 were checked for the new paragraph, equations and page breaks.

## Testnet-v1 profile, December 3, 2026

GCC 13.3 Release and Clang 18.1.3 with ASan, UBSan and leak detection each
passed 52 CTest suites and the two required network namespace suites. Both
also passed the final 111-check testnet-v1 CLI fixture. Its independent
genesis encoder matched the exported bytes. The fixture exercised separate
wallet and node processes, cross-profile rejection, offline signing,
confirmation, suspended backup recovery and a second spend. The derivation
test matched 756 independently computed seeds across all three profiles.

In a separate network namespace, an unprivileged testnet-v1 node served
both IPv4 and IPv6. A client imported two blocks over IPv4, reopened in a
fresh process, finished over IPv6 and verified the shared height-4 tip.
These runs used one Linux host. Sustained public operation remains open.
[Testnet-v1 rules and storage](research/testnet-v1.md)

Two Tectonic 0.17.0 builds at `SOURCE_DATE_EPOCH=1796169600` reproduced
the 33-page paper with SHA-256
`f5b21d527a5f4d2748109b435a74d4814dd912f23f630327a9dbd3e36a099ded`.
Poppler rendered every page. The changed pages were inspected against the
ASERT paper, then pages 7, 15 and 17 were checked after the final corrections.

## Mining worker, December 3, 2026

GCC 13.3 Release and Clang 18.1.3 with ASan, UBSan and leak detection each
passed 53 CTest suites and both required network namespace suites. The
89-check testnet-v1 fixture also passed in both builds after adding the final
continuous-worker shutdown checks. It verified payment relay and
confirmation, stale and invalid proof rejection, reorganization, and
worker and node restart.

The long-search fixture found nonce 45,364,299 across 693 batches in 46.545
seconds. A separate process completed 132 TCP synchronization and full
verification calls during the search. The two processes verified the
height-2 tip afterward. A separate, two-host testnet-v1 run confirmed a
payment on the remote server, restarted the node, and verified the same
height-15 tip and confirmed balance from both hosts. The [mining record](research/mining-worker.md)
contains both scopes, digests and the long-search reproduction command.

The 33-page whitepaper reproduced in two cached Tectonic 0.17.0 builds with
`SOURCE_DATE_EPOCH=1796169600` and SHA-256
`ae9825a02dad92b7aae0fd545968c82cd4871172f5da9e6727ca702e3fa5e178`.
Poppler renders of pages 1–13 matched the previous paper. Changed pages
14–33 were visually checked for text flow, equations, tables and references.

## Public testnet payment and recovery, December 3, 2026

Linux preview 2 published 14 paced blocks over public TCP to the testnet-v1
seed. An offline-signed payment sent 1.25000000 test coins and confirmed in
block 14. A recovered wallet found the receipt from its pre-issuance
encrypted backup. A separate process replayed the chain in four bounded
sync passes and independently checked all 14 header IDs and ASERT targets.
The [public testnet record](research/public-testnet-wallet-2026-12-03.md)
includes the source revision, transaction ID and machine-readable results.

The [peer probe](research/testnet-peer-probe.md) subsequently downloaded and
verified the attested Linux x86-64 preview 5 and used it to replay the same
public seed in four bounded passes. A fresh process fully verified height
14. The result was `single_peer`; the regression test separately covers
agreement and divergence with real local peers, including IPv6.

## December 3 merged-baseline paper update

The paper update describes the implementation at `254baad05d261da56440c00a718136f0093525a5`, including the exact rate quote, startup scan counters, statement reuse and qualified testnet observation. Tectonic 0.17.0 rebuilt the 34-page PDF twice with cached resources and `SOURCE_DATE_EPOCH=1796256000`; the files matched byte for byte (SHA-256 `f9ba3f36d91164afbd25ee743fcd2fe9fc6087e85bedf119968ba7a1f94ee199`). Poppler rendered all pages at 90 dpi. Pages 1–8 and 12–13 match the earlier rendering; the remaining pages were inspected in contact sheets for layout and clipping. The separate [independent review preparation](production-review.md) describes the outstanding review scope, not external review results. Pending implementation PRs are not represented as merged in this revision of the paper.

## Full mining template disclosure, December 3, 2026

GCC 13.3 Release on WSL x86-64 with OpenSSL 3.5.10 and SQLite 3.54.1 passed six focused CTest suites: mining, mining work and worker CLI, local RPC, local RPC CLI and the live RPC runtime. The final mining work fixture passed 231 checks and the live worker fixture passed 216. Tests include an independently computed witness commitment and payout, a real relayed signed payment with its exact fee, profile and genesis mismatch, altered bodies, forged and oversized RPC replies, stale proofs, and unchanged header-only work and proof files. This checks disclosure and review, not independent chain validation by an offline miner.

Tectonic 0.17.0 rebuilt the updated 34-page whitepaper twice with `SOURCE_DATE_EPOCH=1796256000`. The PDFs matched (SHA-256 `8a792994f0376181beecbb7ab414e5e59638075f18528ff6d7dcc03af91696c9`). Poppler renders of pages 1 through 13 and 32 through 34 match the preceding paper; changed pages 14 through 31 were inspected in contact sheets, and page 14 was also inspected individually.

## Combined indexed storage, December 3, 2026

Source `54c1806a825b1dfee720cfc791dc0f9e469525a8` passed 40 selected CTest
suites in fresh GCC 13.3.0 Release and Clang 18.1.3 Debug builds. Wall times
were 82.77 and 131.05 seconds respectively. Clang enabled ASan, UBSan and
leak detection with errors configured to halt execution. Both runs checked
all 234 captured source hashes again afterward. The local scope excluded Qt,
independent cryptographic interoperability and fuzz targets. The
[qualification record](research/indexed-storage-qualification.md) retains
the exact scope, JUnit results, source and binary hashes, and commands.

Both builds passed 38,548 indexed-metadata checks, 209 owner-index checks,
759 disk-selected checks and 181 indexed CLI checks. Combined-mode fixtures
cover clean retry, commit refusal, lost acknowledgement, immutable snapshots,
corruption and publication with allocation and metadata reads disabled after
acknowledgement. These assertion counts do not establish exhaustive coverage
or an independent security audit.

The uninstrumented Release benchmark completed 42 fresh-process opens of two
signed growing-state fixtures. Every mode reproduced the fixture identity and
selected state. At 1,024 regular blocks and 8,193 live coins, ordinary startup
had a median constructor time of 3,591.597 ms and constructor-end RSS of
21.211 MiB. Combined indexed startup took 4,453.568 ms at 20.477 MiB. The
smaller fixture used more RSS with the combined mode. The indexed options
add temporary-file work; these samples are not a general speedup, cold-cache
comparison or total-memory bound. Raw counters, ranges and accounting limits
are retained with the qualification record.

Tectonic 0.17.0 rebuilt the corresponding 42-page whitepaper twice with cached
resources and `SOURCE_DATE_EPOCH=1796256000`. Both PDFs have SHA-256
`7a26d82711ff433629fc28f9163c74b499d5d0df63ac09626bb00f83aaf5cdbc`.
The initial cached attempt needed the new footnote's 9-point fonts; after
those resources were cached, both final builds completed without warnings.
Poppler rendered every page at 90 dpi. Pages 1-5 match the preceding PDF;
changed pages 6-42 were visually checked for text flow, equations, tables,
footnotes and references.

## Bounded winning-reorganization preparation, December 3, 2026

Production source and the memory fixture at
`36f7fc96a16eecdc703b688fa34b10f2a93bf866` passed 44 selected CTest suites
in a fresh GCC 13.3.0 Release build in 88.07 seconds. The build and tests
used two parallel jobs on WSL x86-64 with OpenSSL 3.5.10 and SQLite 3.54.1.
All 243 captured source hashes matched again after qualification. Qt,
optional independent cryptographic interoperability and fuzz targets were
disabled; this is a selected-suite result, not a full-project qualification.

The new suites reported 1,220 tree, 139 workspace, 726 integration and
28,483 memory-fixture checks in the GCC run. They cover inverse coin and history changes,
complete replacement values, authenticated absence, malformed scratch data,
phase guards at empty roots, allocation retry and cleanup failure, original
and final checks of transient candidate outputs, pending recovery order,
commit veto, lost acknowledgement and publication with allocation and SQL
disabled after acknowledgement. The assertion counts describe finite
internal fixtures, not independent security review.

The subsequent test-only commit
`6df18e4d1b5f4dfefddb4f7130ea7b4fc3646076` adds a shorter higher-work
winner to `tests/reorg_preparation_tests.cpp`. An incremental GCC check of
that exact test source passed 1/1 selected suite in 0.53 seconds. Its actual
development-source manifest is retained separately: `src/reorg_state.hpp`,
`src/reorg_workspace.cpp`, `src/reorg_workspace.hpp`,
`tests/reorg_tree_tests.cpp` and `tests/reorg_workspace_tests.cpp` each had
one extra trailing blank line. That check is not represented as a fresh
build of byte-identical committed source.

A fresh Clang 18.1.3 Debug build at `6df18e4` passed the same 44 selected
suites in 181.14 seconds. ASan used
`detect_leaks=1:halt_on_error=1`; UBSan used
`halt_on_error=1:print_stacktrace=1`. All 243 captured source hashes
matched afterward. The new suites reported 1,220 tree, 139 workspace,
798 integration and 28,483 memory-fixture checks. Full raw test logs retain
the complete output omitted from JUnit's truncated entries. Between the
fresh GCC and Clang source manifests, only the integration test differs;
the production implementation and memory fixture are unchanged. Both fresh
builds used the same dependency versions, parallelism and target exclusions.

The identical-input negative control compiled the unchanged memory fixture
against baseline `54c1806a825b1dfee720cfc791dc0f9e469525a8`, using its
original headers and core library. Both binaries replayed the same recorded
canonical signed blocks. Fixture commitments, selected tips, work and
coin/history counts matched across the new recording, new replay and
baseline replay. The fixture checked complete selected state and active
heights with resident reference Chains and checked the final reopened state.

| Fork depth | Outputs per payment | Baseline forward bytes | Baseline reverse bytes | New forward bytes | New reverse bytes |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 64 | 1 | 129,254 | 136,806 | 32,262 | 32,094 |
| 512 | 1 | 803,046 | 853,606 | 32,262 | 32,094 |
| 64 | 8 | 370,894 | 382,142 | 35,510 | 35,342 |
| 512 | 8 | 2,700,494 | 2,754,750 | 35,510 | 35,342 |

These are peak simultaneously live requested C++ bytes allocated during
`Node::accept_block`. Both baseline depth-512 cases reached the unchanged
524,288-byte allowance assertion and exited 1 after their state checks;
baseline depth-64 and every new recording/replay passed. New recording and
replay peaks and allocation-call counts matched exactly. Allocation calls
still grow with fork depth, and the new implementation used more calls than
the baseline in every compared operation. No speed improvement is claimed.

The counter excludes earlier retained allocations, allocator metadata and
padding, SQLite and OpenSSL C allocations, stack space and process RSS. It
assumes synchronous allocation and release on one thread. Only the two
depths and output counts above were measured; unrelated shared history was
not varied independently. These results do not bound total process memory,
long-running scratch disk use or deep-fork execution time.

The [research note](research/bounded-reorganization-preparation.md) explains
the implementation and measurement limits. The retained
[comparison](research/data/bounded-reorg-2026-12-03/comparison.json),
[qualification summary](research/data/bounded-reorg-2026-12-03/validation-summary.json),
[environment](research/data/bounded-reorg-2026-12-03/environment.json) and
[fixture manifest](research/data/bounded-reorg-2026-12-03/fixture-manifest.json)
bind the results to source and exact signed input bytes. The same directory
contains raw logs, JUnit records, separate source manifests, binary and
dependency hashes, deterministic compressed fixtures and replay commands.

The updated 45-page whitepaper was compiled twice with cached Tectonic 0.17.0
resources and `SOURCE_DATE_EPOCH=1796256000`. Both builds completed without
warnings and produced byte-identical PDFs with SHA-256
`f3c89015096acfd732766d3235f1a95e3bf904be79d746bcca537b9432556005`.
The LaTeX source SHA-256 is
`a194c10a7143b5e52faa1a3c185929b30c0f6eacbd324a2bffb484869713f17d`.
Poppler rendered all pages at 90 dpi. Pages 1-10 match the preceding PDF;
changed pages 11-45 were visually checked, including the reconstructed-root
equations, allocation table, qualification record and references.

## Private owner and metadata index collection, December 3, 2026

Implementation `1faee1546e511a0e518fd0f0726521a15dfeac64` passed 49 selected
CTest suites in fresh builds from an immutable Git archive. Both builds
used two build and test jobs on WSL x86-64 with OpenSSL 3.5.10 and SQLite
3.54.1. Their 251-file source manifests match and were checked again after
qualification.

| Configuration | Selected suites | Result | CTest elapsed time |
| --- | ---: | --- | ---: |
| GCC 13.3.0, Release | 49 | All passed | 99.70 s |
| Clang 18.1.3, Debug, ASan/UBSan | 49 | All passed | 204.99 s |

The Clang run used `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`. Qt, optional independent
cryptographic interoperability and fuzz targets were disabled in these
local builds. These results cover the selected suites, not the whole
project or a production release.

The five new suites exercise owner collection, metadata ownership and
collection, store integration, local RPC and CLI framing. They check
complete state against independent ledgers and resident Chains; preserve
copied versions across publication and Node closure; and release leases
in controlled order. One parent-active lease holds nodes absent from
every other retained tree, so its survival and eventual reclamation are
tested directly.

Fault cases include missing or corrupt nodes, incomplete or excessive
marks, overbroad deletion, page exhaustion, SQL denial, commit veto and
rollback failure. The integration fixtures cover collection after abandoned
preparation, clean allocation retry, primary veto and lost acknowledgment.
Guards deny SQL and ordinary or aligned C++ allocation after WAL
acknowledgment through core publication. The separate pending-file write
occurs later and is outside that guard. RPC tests delay actual collection
beyond five seconds, exercise a shorter client timeout without canceling
maintenance, and prove that a clean allocation failure closes only that
connection while a healthy owner continues serving requests.

Benchmark revision `40916c19b984c8654da11f1278bba14a51fc35f1` adds a
forwarding SQLite VFS observer and process-global SQLite allocation
counters. Fresh GCC Release and Clang ASan/UBSan builds each passed the
observer CTest, standalone self-check, a signed 16-block recording and
both replay modes. Observer CTest elapsed times were 0.03 and 0.05
seconds. Both 252-file manifests match; relative to the core qualification,
only `CMakeLists.txt`, the benchmark source and its new VFS header differ.
Files under `src`, `include` and `tests` are unchanged.

The retained 256- and 1,024-block experiments each replay the same signed
fixture with collection disabled and with collection every 64 blocks.
The two workload sizes were recorded separately; their blocks are not
identical prefixes of one recording. All 22 shared checkpoint identities
match across modes, including ledger, history, metadata and selected-chain
commitments. Both reopens match the recorded final state. Every immediate
repeat collection removes zero additional nodes.

| Blocks | Mode | Final owner nodes | Final metadata nodes | Owner logical page bytes | Metadata logical page bytes |
| ---: | --- | ---: | ---: | ---: | ---: |
| 256 | Off | 766 | 4,568 | 217,088 | 1,130,496 |
| 256 | Collect | 3 | 1,535 | 61,440 | 716,800 |
| 1,024 | Off | 3,070 | 22,407 | 872,448 | 5,378,048 |
| 1,024 | Collect | 3 | 6,143 | 61,440 | 2,240,512 |

Both final selected states contain two coins. The three retained owner
nodes and `6*N-1` metadata nodes are the compact trees for this workload's
sole current snapshot. Copied historical snapshots or forks change the
live-root union. Accepted metadata still grows with history.

Collection made pages reusable but did not shrink the logical page range
during any measured call. Scratch marking can extend that range: the final
metadata collections grew from 152 to 175 pages and from 512 to 547 pages.
Later acceptance consumed freelist space in three and fifteen intervals
per index. These observations establish reuse, not physical compaction or
a total storage bound.

All 44 collection calls recorded a peak of 40,392 simultaneously live
requested C++ bytes, with zero owned bytes left at return. This scoped
counter excludes existing allocations, allocator overhead, C allocators
and stack space. The maximum absolute SQLite heap high-water values were
6,294,768 and 10,716,232 bytes across all connections. The simultaneous
temporary-file and journal peaks were 562,760 and 4,005,744 bytes.
Every checkpoint journal endpoint was zero, demonstrating why endpoint
samples alone cannot measure the journal cost.

Maximum first/repeat pauses were 7.672537/6.708128 ms and
36.794599/34.349027 ms. These are single observations from instrumented
calls with warmed caches on an uncontrolled host. They establish no
latency bound or speed improvement. SQL page accounting and observed VFS
file lengths differ; RAM journals, shared memory, physical allocated
blocks and device traffic are outside the VFS measurements. Process RSS
also includes the reference Chain, input, observer and allocator retention.

The [research note](research/private-index-collection.md) explains the
authority and failure boundaries, the live-node command and the complete
measurement method. The [archive](research/data/private-index-collection-2026-12-03/README.md)
retains signed fixtures, raw logs, process sidecars, JUnit records,
configurations and source, binary and dependency catalogs. Its strict
verifier passed both workloads, all collection calls and all supplied
catalog mappings; all 52 negative controls passed. This verifier checks
retained evidence and accounting. It does not independently execute
consensus or signature verification.

Two earlier failed attempts are retained with their corrections. The first
core qualification stopped before configuration because the launcher used
`lib64/libcrypto.a` instead of the installed `lib/libcrypto.a`. The first
observer development fixture failed to open a raw journal because it had
not created the parent database required by the Unix VFS permission check.
Neither failure is omitted or represented as a passing qualification.

The updated 47-page whitepaper was compiled twice with cached Tectonic
0.17.0 resources and `SOURCE_DATE_EPOCH=1796256000`. Both builds completed
without warnings and produced byte-identical PDFs with SHA-256
`46cd0f3f672ddab3423891a454daa065976d8cf67a572657a9e09983706e82de`.
The LaTeX source SHA-256 is
`b9f9761a77785d6008a7d1aa7f187a482965b1aecbbfde85ddf71964a768e3fb`.
Poppler rendered all 47 pages at 90 dpi. The 37 changed pages were visually
reviewed, including the live-root equation, collection method, measurement
table, qualifications, footnote and references. No layout correction was
needed.

These are internal regression, measurement and review results. Independent
security review, sustained public testing and production release approval
remain outstanding.

## Private index collection phases

The follow-up at source
`79ae68aba52f55627a6b0408ea1fb8f3ff667e2b` measures setup, marking,
sweeping, independent rewalking and finalization in a separate benchmark
build. The ordinary core and benchmark omit its probes. Build inspection
checks both source lists and compilation definitions, actual archive
member bytes, executable inputs and recorder symbols.

An immutable Git archive supplied both local qualifications:

| Configuration | Result | CTest elapsed |
| --- | --- | ---: |
| GCC 13.3.0, Release | 53/53 selected suites passed | 101.21 s |
| Clang 18.1.3, Debug, ASan/UBSan with leak checks | 53/53 selected suites passed | 213.85 s |

Both configurations also passed the signed 16-block recording and all four
control/profiling, collection-off/on replay smokes. Their 255 cataloged source
files match, with source, binary and dependency bytes checked again after
qualification. Complete logs contain no compiler or sanitizer diagnostics.
The local gates exclude Qt, optional independent cryptographic
interoperability and fuzz targets. The reused OpenSSL 3.5.10 and SQLite
3.54.1 static libraries are not sanitizer-instrumented.

The recorder tests reject incomplete, backward, overlapping, nested,
misordered and overflowing observations. Real collector fixtures cover
empty and genesis-only states, signed forks, copied and released leases,
repeat collection and reopening. Reached failures include allocation
denial after owner marking, metadata allocation failure after owner commit,
denied sweep and cleanup, commit veto, failed rollback and a post-commit
metric failure. These tests preserve the existing retry/reopen distinction
and cannot report a partial collection as a successful combined observation.

The measurement launcher reused the original 256- and 1,024-block signed
fixtures without recording replacements. Its two VFS checks and eight
fresh-process replays all exited zero with empty stderr. The 44 profiled
collection calls match control collection reports and C++ allocation
counters; 88 corresponding index snapshots match. Every replay reconciles
the public state and verifies durable reopening.

At final height 1,024, the first whole collection took 37.685237 ms:
0.292038 ms in owner collection, 37.340412 ms in metadata collection and
0.052787 ms outside those collectors. Metadata marking, sweeping and
rewalking took 14.660719, 5.766059 and 16.051038 ms. The immediate repeat
removed no nodes but still took 32.218100 ms, including 12.508715 ms of
metadata marking and 17.070803 ms of metadata rewalking.

Every call in both variants recorded a 40,392-byte peak of newly requested
live C++ allocations and zero at return. The four profiling processes each
ran 32 warmups and 1,024 empty samples; observed complete intervals ranged
from 186 to 4,372 ns, with zero allocation requests. Probe observations
are retained without subtraction. This experiment establishes neither
a speedup nor a bound on latency, instrumentation cost or total node memory.

The [method](research/private-index-phases.md) defines each boundary and
failure rule. The [archive](research/data/private-index-phases-2026-12-03/README.md)
retains raw commands, outputs, fixtures, build identities and derived results.
The strict derivation checked mapped source and binary catalogs and dependency
hashes before producing either summary. Verifier review passed the original
52 negative controls and 127 supplemental controls; a separate adversarial
review passed nine more negative controls and the touching-envelope positive
case. These checks validate the evidence format and arithmetic; the Python
verifier does not itself execute ML-DSA or consensus.

Earlier development records remain visible: the first passing GCC fixture
reported a vector-comparison warning, its narrow key-type correction passed
the focused suite, and build-inspector review strengthened archive-byte and
forwarded-link checks before final qualification. An evidence-summary
processing attempt failed on CTest's padded elapsed-time field before writing
outputs; the corrected parser preserved both the precise command time and
JUnit's coarser value. No test or measurement was rerun to repair that report.

The updated 49-page whitepaper was compiled twice with cached Tectonic
0.17.0 resources and `SOURCE_DATE_EPOCH=1796256000`. Both final builds
completed without warnings and produced identical PDFs with SHA-256
`44c52c8d0fff5d600923b3b7f84a00042c31fa218f56e5e4cd8c4fabb8ccc08c`;
the LaTeX source hash is
`1b39c6e9f298be5201b054e319995e497086eff0cdeb37315da89afe96f49b50`.
All 49 pages were rendered at 90 dpi, and the 13 changed pages were visually
reviewed. A page break before the new timing equation was corrected after the
first double build. Only pages 38–39 changed in that correction; their final
renders were reviewed again. The archive retains both sets of compile logs
and source identities.

## Restoring the selected ledger from its verified root

Source `595a52580b2cf8ba5e5c076fd0971fe1eafa530b` makes the existing v3
selected-root loader available to ordinary unanchored resident startup. The
complete ordered validation pass, inactive-branch signature checks, root-map
cardinality, selected-table comparisons and transaction cleanup remain required
before the restored chain is published. The v2 reference path retains its undo
reconstruction. No consensus rule or database format changes.

Both local qualifications built an immutable Git archive:

| Configuration | Result | CTest elapsed |
| --- | --- | ---: |
| GCC 13.3.0, Release | 53/53 selected suites passed | 98.93 s |
| Clang 18.1.3, Debug, ASan/UBSan with leak checks | 53/53 selected suites passed | 195.89 s |

The qualifications use the same 256 cataloged source files and pinned OpenSSL
3.5.10 and SQLite 3.54.1 static libraries. Each passes its 58-command startup
smoke: three fixture preparations, 48 fresh opens across ordinary, anchored,
disk-selected and indexed-metadata modes, and seven expected command rejections.
Each also records a signed 16-block collection fixture and passes all four
control/profiling and collection-off/on replays. Source, binary and dependency
rechecks and copied smoke-file catalogs are retained. The local build excludes
Qt, optional independent cryptographic interoperability and fuzz targets. The
reused dependency archives are not sanitizer-instrumented.

Regression fixtures check the complete selected-root walk and the absence of a
second selected undo pass. They preserve v2 and empty-genesis controls, exercise
indexed metadata with a resident selected ledger through reorganization and
reopen, and confirm that the read snapshot stays pinned. Reached failures include
selected-root allocation denial and SQL interruption after the ordered scan,
failed read-transaction cleanup, missing and surplus SQL rows, root/node/index
corruption, and a signed inactive branch with a deliberately invalid signature
inside recomputed canonical framing. Logical primary state and caller state stay
unpublished on failure. Clean rollback permits retry; failed cleanup requires
reopen. The old core fails the new selected-undo query-count regression.

The measurement baseline uses the already qualified ordinary core archive from
`79ae68aba52f55627a6b0408ea1fb8f3ff667e2b`, linked to unchanged benchmark
objects from the candidate qualification. Their common source was committed at
`8770428955f0e096f97e09bf1e7788ca93639c33`. Before substituting the old core,
the helper relinked each object to the candidate core and reproduced the
qualified executable byte for byte. Retained source catalogs show the one
production behavior change and two interface-comment corrections; normalized
ordinary-core compile commands match. This is a recorded composition of
qualified components, not another full baseline build.

Five signed fixtures produced 95 successful commands: five preparations and
90 fresh-process opens, with three alternating baseline/candidate pairs in each
of the plain, SQL-observed and allocation-observed series. Every open starts from
a byte-identical closed clone. Driver checks reconcile selected state and SQL
catalogs and recheck the original fixtures and inputs after all measurements.
An earlier 106-command paired development smoke retains its distinct source and
binary identity.

Cumulative C++ allocation calls and requested bytes fell in all five workloads.
Plain constructor medians fell in two workloads and rose in three; all observed
ranges overlap. The candidate exchanges one undo query per selected block for
one selected-root query and one query per authenticated-tree node. These timings
do not establish a general speedup. All 90 constructor samples record zero
kernel-attributed read bytes, leaving physical-read latency and large working
sets unresolved. The [method and results](research/selected-root-restart.md)
retain exact values and distinguish cumulative allocation traffic, live C++
storage, SQLite allocation peaks and process memory observations.

The independent Python verifier reconciles all five fixtures, 95 command
bundles, 90 opens and 45 paired comparisons, including 47 external artifact
receipts. Eight positive controls and 37 rejection controls pass. Review found
that the initial verifier checked the declared benchmark object's hash without
requiring the recorded link command to use it. The corrected verifier requires
the exact retained link form and rejects substituted or additional objects,
response files and linker scripts. It passed the unchanged archive. Both
versions and their results are retained. This verifies evidence identity and
accounting; the Node binaries perform consensus and signature validation.

The [archive](research/data/selected-root-restart-2026-12-04/README.md)
retains complete measurement, qualification, development and paper trees, with
identical content represented by ordinary tar hardlinks. It also carries the
exact artifacts needed for mapped verification of external receipts. Stored
benchmark executables are provenance evidence, not release binaries. Archive
verification does not execute them. SHA-256 manifests cover every logical file;
hardlinked fixture clones must be copied to fresh directories before any new
Node run can modify them.

Development failures are visible. A smoke run under WSL's Windows-mounted
filesystem was rejected by the chainstate directory-ownership/permissions check;
the next run used a fresh ext4 directory and passed. The first paper helper
stopped before compilation because PyMuPDF was unavailable. It was changed to
the installed Poppler renderer, preserving the failed attempt. Qualification
summary processing initially counted Bash xtrace lines as checksum results;
the corrected derivation handles those recorded command lines without rerunning
qualification.

The updated 50-page paper was compiled twice with cached Tectonic 0.17.0 and
`SOURCE_DATE_EPOCH=1796342400`. Both builds completed without warnings and
produced the same 307,826-byte PDF, SHA-256
`db84bf9978e83e95f01124eb2c5e882654756d2870e9be2d1e5e5313e5e197b5`.
The LaTeX source hash is
`6d4fb67b93272f56e1a8448f56a9f69f70f6aac81b6f12173ba3e12044b00538`.
Poppler rendered all pages at 90 dpi. The 36 changed pages were reviewed on
contact sheets, with full-page review of the changed restoration description
and new experiment text and table. No layout correction was needed.

These internal checks do not replace independent cryptographic or consensus
review, sustained public-network validation, or production release approval.

## Isolated metadata shadow files

Source `ec5117a4d357bffe94ae7b7906f75f7c60425722` adds an internal export and
comparison experiment after ordinary unanchored v3 indexed startup succeeds.
The constructor still validates retained blocks and their input signatures,
including losing branches. A shadow file never authorizes startup, publishes a
live generation or replaces the primary ledger. The
[format and lifetime contract](research/restart-metadata-shadow.md) describe the
520-byte header, canonical node frames, complete generation binding, isolated
SQLite spool and owning session.

The frozen Git source archive has SHA-256
`4efec4a70f7d36ff9d26e6f921bafb3b27782b8e3e69eb0ce088998d2081a1c1`.
It contains the explicit implementation, tests, benchmarks, contribution tools
and build inputs used for qualification; documentation is captured separately.
The builds use the same 266 catalogued source files and pinned OpenSSL 3.5.10
and SQLite 3.54.1 static libraries.

| Configuration | Result | CTest elapsed |
| --- | --- | ---: |
| GCC 13.3.0, Release | 56/56 selected suites passed | 102.25 s |
| Clang 18.1.3, Debug, ASan/UBSan with leak checks | 56/56 selected suites passed | 212.73 s |

Both builds also pass the 58-command startup smoke: three preparations, 48
ordinary or anchored opens across selected-state and metadata modes, and seven
expected command rejections. Each records a signed 16-block collection fixture
and passes four control/profiling and collection-off/on replays. The metadata
observer completes 39 commands per compiler: 27 successes, 12 expected artifact
rejections and a normal reopen after every rejection. Source, dependency and
binary identities match after qualification. The separate record checker
reconciles 4,330 input files, including 51 binary artifacts per build, and scans
328 captured diagnostic streams per compiler.

The component tests construct the literal header and genesis file independently
of the writer. They reach framing and resource-limit rejection, missing and
extra dependencies, malformed prefixes, incorrect domains and ordinals, stale
leases, reentry, allocation failure, partial scratch commits, checked file close
and scratch cleanup. The wrapped `fread` fault returns zero with `errno=EIO`
without setting the stream's error indicator. It proves short-read rejection;
it does not exercise `ferror` or establish physical-device error handling.

The owning-Node tests exercise both selected-state modes, forward and reverse
reorganizations, shorter higher-work branches, same-tip generations with newer
losing arrivals, equal-count conflicting histories, foreign and copied Chains,
and supplied zero-record anchors. They distinguish clean primary-read rollback
and retry from live metadata failure or unresolved cleanup that requires
reopening. Separate SQLite connections observe a pinned WAL read snapshot and
accepted commits outside the checkpointed main file. These are local fault
fixtures, not power-loss or sustained-network tests.

Earlier failures remain visible. The first GCC qualification passed 52 of 56
suites; the second passed 55 of 56. Unix-domain socket pathname limits stopped
CLI fixtures. The final run uses a shorter owned temporary directory and an
explicit byte budget, without changing production code or assertions. An
earlier development observer expected the wrong content-hash error substring;
the corrected assertion passed against the same compiled binaries. Two record
checker attempts failed after qualification: one formatted an integer
checkpoint key as text incorrectly, and one treated binary ledger files as
diagnostic streams. Both failed records and helper versions are retained. The
corrected checker reads the existing records without rerunning tests.

The first publication-check command stopped before opening the archive because
two Python list expressions lacked their closing brackets. The original helper
and command failure are retained. After the syntax correction, the checker
reconciled the complete initial archive and all 52 measurement commands. This
correction changed no implementation, test result or measurement.

A focused verifier review passed five positive controls and 40 expected
rejections. Rehashed artifact mutations reach tree closure, prefix, domain,
ordinal and generation checks. Other controls cover command/receipt tampering,
native timing arithmetic and gzip boundaries. These in-memory controls do not
test consensus, signatures, filesystem extraction or crash durability; the
complete package check separately validates actual extraction and manifests.

The measurement capture uses two signed fixed-UTXO fixtures with 66 and 322
accepted arrivals at selected heights 66 and 258. Each command starts a fresh
process from a complete, byte-identical closed clone. Two preparations, two
seed exports, 36 ordinary observations and 12 separate allocation observations
make 52 successful commands. All 34 artifact operations succeed. Exported
artifacts are byte-identical for each fixture across both selected-state modes,
both executables and all repetitions; comparisons consume existing files.
The files contain 395 nodes in 80,487 bytes and 1,803 nodes in 372,071 bytes,
respectively.

Every export or comparison follows its own ordinary constructor. Three native
clock intervals cover capture, the complete callback, and final checks plus
snapshot/session release; they sum exactly within each call. Aggregates from
different invocations need not add. Fixture copying, hashing and checks outside
the timers warm caches. The published
[results](research/restart-metadata-shadow.md#measured-costs) distinguish ordinary
timing, cumulative allocation traffic, live C++ bytes, global SQLite peaks and
process-attributed I/O. They measure added work; they do not demonstrate avoided
reconstruction, a restart speedup, cold-cache latency or a complete memory bound.

The [evidence package](research/data/metadata-shadow-2026-12-04/README.md)
retains complete measurement, qualification, observer, development and paper
records, with source identities and notices. Its separately implemented checker
reconciles the command schedule, SQL contents, restart transcripts, metadata
trees, generation bindings and timing arithmetic without executing archived
programs. Hash agreement is evidence consistency, not a compilation attestation
or independent consensus verification. Identical archive content may use tar
hardlinks; copy a fixture into a fresh directory before any new Node operation.

The final 51-page paper was compiled twice with cached Tectonic 0.17.0 and
`SOURCE_DATE_EPOCH=1796342400`. Both builds completed without warnings and
produced the same 313,365-byte PDF, SHA-256
`304f5f7eeb8bac8302945b2672ed8e24d1af2f515526e24a82768f1d9245e1e9`.
The LaTeX source hash is
`4c51fd269e806cca34c91bf488dac7f59f169b3021c19e224f9fde52f05ebcd4`.
Poppler rendered all 51 pages at 90 dpi. The 34 changed pages were reviewed on
contact sheets; full-page review covered the added storage contract,
measurement text and table, and qualification paragraph. No layout correction
was needed. The installed PDF matches the reviewed build.

These local configurations exclude Qt, optional independent cryptographic
interoperability and fuzzing. Reused OpenSSL and SQLite libraries are not
sanitizer-instrumented. Internal review, deterministic tests and finite
measurements leave independent security review, authoritative-cache design,
large-history performance, sustained public-network validation and production
release approval outstanding.
