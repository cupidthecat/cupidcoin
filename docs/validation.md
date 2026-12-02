# Validation record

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

Native Windows is not a supported node build. No public peer network, production wallet, long-chain performance claim, independent consensus implementation or second cryptographic implementation was tested. NIST errata were read, but a full correction-by-correction provider review remains open. [Development work](roadmap.md) lists the engineering and review needed before a public testnet or release.

## Reversible chainstate development, December 1, 2026

The chainstate change based on `47d5136` passed all six CTest suites using the same GCC Release and Clang address/undefined-behavior sanitizer configurations described above. The observed consensus and node counts were 162 and 147 checks respectively. Both compiler builds completed without reported diagnostics or sanitizer errors.

New regressions compare the selected ledger against a complete branch replay after competing branches confirm the same signed transaction at different heights, including an output created and spent in one block. Switching in both directions checks the recovered coin metadata and transaction history. Restart reconstructs the same tip and ledger from the block journal. A 36-block retarget test compares the bounded validation header window with the complete ancestry at every height. Existing invalid transaction and injected persistence-failure cases continue to pass; read-only admission is tested against the same invalid transactions.

This removes repeated historical signature checks during side-branch reconstruction and full-ledger copies during individual transaction admission. It does not establish a sustained throughput or memory-use benchmark. Accepted blocks and their deltas still reside in memory; block-level copies and startup replay remain.

## Encrypted wallet integration, December 1, 2026

The combined chainstate and wallet implementation (`e3013d1`) passed all six CTest suites under GCC Release (24.18 seconds) and Clang with address/undefined-behavior sanitizers (37.38 seconds). No sanitizer error was reported. The crypto suite reported 123 checks, consensus 162, and node 147. The seeded parser fuzz target completed another 20,000 executions. These are local WSL results.

Wallet tests exercise encryption, wrong passphrases, modified authentication data and ciphertext, malformed lengths, file permissions, overwrite prevention, migration, backup, restore and signed payments. The wallet implementation still holds a single signing key. Passphrase rotation, deterministic recovery, memory locking and independent security review remain outstanding. The migration command does not delete the original plaintext wallet. The Linux file-publication path was tested; the non-Linux POSIX fallback was not.
