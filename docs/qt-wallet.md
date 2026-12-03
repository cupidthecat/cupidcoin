# Native regtest wallet

The optional Qt 6 Widgets client is a C++20 application for Linux and WSL with graphical display support. It calls the same deterministic vault, address, money, watch query, fee observation, signing and node interfaces as the command line. It is an experimental regtest client, not a production wallet.

## Build and test

Install Qt 6.4 or newer development files (Ubuntu: `qt6-base-dev`), along with the core build dependencies in the README. Qt is not required for the default build.

```sh
cmake -S . -B build-qt -DCMAKE_BUILD_TYPE=Release -DCUPID_QT_WALLET=ON
cmake --build build-qt --target cupidcoin-qt qt_wallet_tests
ctest --test-dir build-qt -R '^qt_wallet$' --output-on-failure
./build-qt/cupidcoin-qt
```

If using the pinned OpenSSL and SQLite prefixes, supply the same CMake arguments shown in the README. The test runs with Qt's offscreen platform, without a display server. Runtime wallet files and node data should reside on a private Linux filesystem.

## Using the client

1. Choose an explicit deterministic vault file, then create or open it with the passphrase dialog. Creation requires confirmation. The vault may be used for receiving and backups without a node.
2. To inspect chain data, stop any other node or CLI using that directory, select an existing local regtest data directory and connect. The client holds the existing exclusive node lock until disconnection. It does not run a network service or communicate over RPC.
3. Issue a new receiving address from the Overview tab; the backend persists its index before the client displays it. The Activity and UTXOs tabs show confirmed and pending activity and inspect selected outputs in bounded pages. Refresh after local operations or reconnect after external chain changes.
4. Enter a recipient, exact decimal amount and explicit fee. Optional recent fee observations are historical samples, not confirmation forecasts or automatic fee selection. Confirm the intent and enter the passphrase to prepare a signed review. This consumes a change index even if the review is discarded or preparation fails. Review the recipient, amount, fee, change, input count, transaction ID and tip.
5. Export the reviewed transaction to a new file or explicitly confirm queueing that exact transaction in the local mempool. Export does not reserve inputs. Queueing does not broadcast while the GUI holds the data-directory lock. Disconnect before running a peer service, or submit an exported file through the existing CLI.

Backup and restore use the encrypted vault backend and require both source and new destination passphrases. Existing files are never overwritten. Maintain one issuing copy of a vault; older backups cannot establish safe issuance counts on their own. For older snapshots, use the recovery scanning and counter advancement procedures in the README before issuing addresses or spending. Preserve files when the backend reports uncertain publication or synchronization.

## Limits and security

The client supports at most 256 issued receive/change owners combined; spending needs room for one fresh change owner. The public owner snapshot is loaded through the authenticated vault APIs and retained without private keys. Do not use other tools to modify the same vault while the client has it open. Reopen the vault after external changes. Recent history pages scan up to four selected blocks; UTXO pages contain up to 64 rows. The underlying UTXO and balance queries check indexed results against the resident ledger, so a small page can still require substantial work on a large ledger. Queries and vault operations run synchronously on the UI thread; responsiveness on large wallets has not been established.

Passphrases are entered in masked Qt fields, not command arguments, environment variables or logs. The dialog clears its fields and explicitly cleanses its owned UTF-8 buffers. Qt strings, platform input methods, allocators and other UI internals may retain copies; GUI memory is not hardened against process inspection or forensic recovery. Signing keys are scoped to preparation. A signed draft is retained until exported, queued or discarded; it is public transaction data that may authorize spending if copied. The same node independently validates the transaction on queueing. UTXO inspection does not implement coin-control signing.

There is no public network, automatic broadcasting, authenticated RPC integration, hardware wallet support, platform packaging, accessibility audit or independent security review in this client. The local controller in `src/qt_wallet_controller.hpp` is the boundary for future RPC-backed queries, unsigned request preparation and submission. Direct access must remain exclusive until that transport is implemented and verified.

## Toolkit license

The client uses the system Qt 6 Widgets shared libraries. The tested Ubuntu Qt 6.4.2 base package identifies its core source as LGPL-3 or GPL-2, with other file-specific terms; consult the applicable [Qt licensing documentation](https://www.qt.io/licensing/open-source-lgpl-obligations) and the installed package notices. The CupidCoin source remains MIT licensed. A distribution including Qt must meet the applicable Qt license terms, including notices and the relevant source and relinking requirements for LGPL components. No Qt binaries are bundled or distributed by this change.
