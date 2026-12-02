# CupidCoin

CupidCoin is an experimental C++20 cryptocurrency core with ML-DSA-65 transaction signatures and SHA3-384 commitments. It uses a UTXO ledger, proof of work and cumulative-work chain selection, drawing on Bitcoin's whitepaper, the original v0.1 source and modern Bitcoin Core validation rules.

The executable runs a local regression-test network. It can create and recover an encrypted single-key wallet, mine rewards, sign payments, validate competing branches, replay its block log, and exchange blocks and transactions over localhost TCP. A public network and a production wallet are not implemented. Regtest coins are test data.

The whitepaper is available as [PDF](docs/whitepaper.pdf) and [LaTeX source](docs/whitepaper.tex). It specifies the protocol and its assumptions. The [research notes](docs/research.md) record sources and decisions. [Development work](docs/roadmap.md) lists the remaining work for a public launch.

## Build

The initial node targets Linux and WSL. It needs a C++20 compiler, CMake 3.20 or newer, and OpenSSL 3.5 or newer with its default provider. OpenSSL supplies ML-DSA; CupidCoin does not contain a handwritten replacement or a classical fallback.

On a system with a suitable OpenSSL installation:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

To build the pinned OpenSSL 3.5.10 release into this checkout:

```sh
sh contrib/build-openssl.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

The dependency script verifies the release archive's SHA-256 before extraction. Its `no-tests` option disables OpenSSL's own test executables; it does not disable CupidCoin's cryptography or consensus tests. Review OpenSSL advisories before deploying any later build.

For WSL, run these commands from your checkout. Keep runtime wallets on a Linux filesystem, such as `$HOME/.local/share/cupidcoin`, so POSIX file permissions can be enforced. The default data directory is `$XDG_DATA_HOME/cupidcoin/regtest`, falling back to `$HOME/.local/share/cupidcoin/regtest`.

## Run a payment

Amounts below are decimal coins, with up to eight decimal places. Every calculation in the ledger uses integer units.

```sh
NODE="$PWD/build/cupidcoin"
ALICE="$HOME/.local/share/cupidcoin/alice"
BOB="$HOME/.local/share/cupidcoin/bob"

"$NODE" --datadir "$ALICE" init
BOB_ADDRESS=$("$NODE" --datadir "$BOB" init)
"$NODE" --datadir "$ALICE" mine 101
"$NODE" --datadir "$ALICE" send "$BOB_ADDRESS" 1.25 0.00001
"$NODE" --datadir "$ALICE" mine 1
"$NODE" --datadir "$ALICE" balance "$BOB_ADDRESS"
"$NODE" --datadir "$ALICE" verify
```

`init` creates `wallet.cpw`, an encrypted single-key test wallet, or unlocks an existing one. New passphrases require at least 12 bytes and confirmation; use a strong, unique passphrase. Passphrases are read without terminal echo. Automated callers can supply a private input pipe through `--passphrase-fd FD`, with one newline-terminated passphrase for unlocking or two for creation. Do not put passphrases in command arguments or shell history.

Create a separate encrypted backup with `wallet-backup FILE` and test it with `wallet-restore FILE` in an empty wallet directory. Both commands refuse to overwrite existing files. Keep wallet directories owned by your account and not writable by group or other users. `wallet-migrate` creates an encrypted copy of an existing `wallet.pem`; it leaves the original plaintext file intact. Protect that file until the encrypted wallet and backup have been verified, then retire it separately. The `--plaintext-regtest` option exists for legacy test fixtures only. The wallet still uses one key for receiving and change; deterministic recovery, multiple addresses, and independent security review remain outstanding.

`balance` reports confirmed funds and funds mature for the next block. The latter can include inputs already reserved by pending payments; coin selection excludes those reservations. Coinbase outputs mature after 100 blocks. Regtest halves its 50-coin initial subsidy every 150 heights, and uses an easy fixed target. These values support tests and do not define a public launch.

## Synchronize two local nodes

Keep Alice's server running in one terminal:

```sh
"$NODE" --datadir "$ALICE" serve 39444
```

In another terminal:

```sh
"$NODE" --datadir "$BOB" sync 39444
"$NODE" --datadir "$BOB" balance
"$NODE" --datadir "$BOB" verify
```

The server binds only to `127.0.0.1`. Every received block passes the same consensus checks used for local blocks. This transport has a version/genesis handshake, bounded messages, checksums and socket deadlines. It exchanges the accepted block history in arrival order, including valid side branches. It has no public peer discovery, gossip, headers-first synchronization or encrypted transport. Stop the server before opening the same data directory with another command.

Use `create-payment ADDRESS AMOUNT FEE FILE` to save a signed transaction and `relay PORT FILE` to submit it to a running local server. A recipient node must first synchronize the blocks containing its funds. The mempool accepts spends of confirmed outputs; unconfirmed transaction chains are rejected by policy.

## Protocol choices

| Component | Implemented rule |
| --- | --- |
| Signature | Pure ML-DSA-65, fixed `CupidCoin/transaction/v1` context |
| Public key / signature | 1,952 / 3,309 raw bytes |
| Commitments | SHA3-384 with explicit domain tags |
| Transaction identity | Unsigned fields; the block separately commits all witnesses |
| Merkle tree | Separate leaf/node/root tags, explicit transaction count, carry unpaired node |
| Amount | Unsigned 64-bit integer, 100,000,000 units per coin, checked money range |
| Block limit | 4 MiB including witnesses; at most 512 input signatures |
| Transaction limit | 1 MiB; at most 128 inputs and 128 outputs |
| Chain choice | Greatest exact cumulative work; keep current tip on ties |
| Storage | Checksummed append log, exclusive lock, full validation during replay |
| Addresses | Regtest `cpr1` prefix, 48-byte owner commitment, six-byte checksum |

The signed transcript commits to the complete unsigned transaction, the current input index and every spent output's amount and ownership rule. Unknown signature schemes and protocol versions are rejected. Ordinary inputs must use the supported final sequence value; no relative-locktime or replacement semantics are implied.

ML-DSA addresses the signature attacks associated with quantum computers. It does not remove mining concentration, eclipse attacks, implementation bugs or a possible quantum advantage in proof-of-work search. The whitepaper distinguishes these assumptions and avoids assigning one security-bit count to the whole system.

## Validation and development

Tests cover a pinned NIST ACVP ML-DSA verification vector, independently calculated hash/serialization vectors, malformed encodings, real signatures, monetary rules, maturity, proof of work, reorganizations, durable replay and localhost node exchange. The tests exercise rejection paths and state restoration, including incomplete writes and corrupt records.

For a Clang sanitizer build:

```sh
cmake -S . -B build-sanitize -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Debug -DCUPID_SANITIZERS=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE
cmake --build build-sanitize -j4
ctest --test-dir build-sanitize --output-on-failure
```

`CUPID_FUZZING=ON` adds the Clang libFuzzer parser target `codec_fuzz`. The [validation record](docs/validation.md) states which checks were actually run for this revision.

The node retains accepted blocks, transaction IDs, and reversible per-block ledger changes in memory. It reconstructs a competing branch by disconnecting and connecting changes around the common ancestor. Transaction admission checks the existing ledger without copying it. Block validation still copies a ledger, and startup still replays the block journal. A disk-backed UTXO store, bounded caches, and pruning remain necessary for a long-running public network.

## Whitepaper

Compile the LaTeX source with Tectonic or a conventional LaTeX installation:

```sh
tectonic docs/whitepaper.tex
# or run pdflatex twice from docs/
```

## License and references

CupidCoin is distributed under the [MIT license](LICENSE). [NOTICE.md](NOTICE.md) records Bitcoin and cryptographic dependency attribution. The supplied Bitcoin repositories remain research references; CupidCoin uses a distinct transaction format and is not compatible with the Bitcoin network.
