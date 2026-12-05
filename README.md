# CupidCoin

CupidCoin is a C++20 proof-of-work cryptocurrency under development. It uses a UTXO ledger, ML-DSA-65 transaction signatures, SHA3-384 commitments and cumulative-work chain selection.

Regtest, private-test, and [testnet-v1](docs/research/testnet-v1.md) support deterministic test wallets, mining, persistent chainstate, synchronization and payment relay over configured IPv4 and IPv6 connections. On Linux, all three profiles support local RPC and an optional Qt wallet. Testnet-v1 uses ASERT and valueless test coins. Public testnet operation is still being qualified.

## Build

On Linux or WSL, install a C++20 compiler, CMake 3.20 or newer, Python 3, OpenSSL 3.5 or newer with the default provider, and SQLite 3.51.3 or newer. The guide also covers installing the pinned dependencies.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

## Documentation

- [Test node and wallet guide](docs/test-node-guide.md) covers payments, backup and recovery, mining, synchronization and development builds.
- [Qt wallet guide](docs/qt-wallet.md) covers the desktop wallet and local node access.
- Read the [whitepaper](docs/whitepaper.pdf) ([LaTeX](docs/whitepaper.tex)) for the protocol overview and the [companion](docs/protocol-companion.tex) for detailed rules and experiments.
- The [research archive](docs/research.md), [validation record](docs/validation.md) and [threat model](docs/threat-model.md) describe evidence and limitations.
- [Development work](docs/roadmap.md) tracks the path to a public network. See the [protocol change process](docs/protocol-changes.md) and the [security policy](SECURITY.md).

CupidCoin is distributed under the [MIT license](LICENSE). See [NOTICE.md](NOTICE.md) for attribution.
