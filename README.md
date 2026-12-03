# CupidCoin

CupidCoin is a C++20 proof-of-work cryptocurrency under development. It uses a UTXO ledger, ML-DSA-65 transaction signatures, SHA3-384 commitments and cumulative-work chain selection.

The supported profiles are regtest and a private integration network. Both support deterministic test wallets, mining, persistent chainstate, and synchronization and payment relay over configured IPv4 and IPv6 connections. Regtest also supports local RPC and an optional Qt wallet. Use disposable test funds and keep private-test nodes on isolated infrastructure.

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
- The whitepaper is available as [PDF](docs/whitepaper.pdf) and [LaTeX source](docs/whitepaper.tex).
- The [research archive](docs/research.md), [validation record](docs/validation.md) and [threat model](docs/threat-model.md) describe evidence and limitations.
- [Development work](docs/roadmap.md) tracks the path to a public network. See the [protocol change process](docs/protocol-changes.md) and the [security policy](SECURITY.md).

CupidCoin is distributed under the [MIT license](LICENSE). See [NOTICE.md](NOTICE.md) for attribution.
