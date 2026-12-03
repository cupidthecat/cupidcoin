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
2. Select an existing private local regtest data directory. Choose RPC to connect to a same-UID local service (start the node with `run --local-rpc` or use the standalone `rpc-serve` command). The directory must have mode 0700. The wallet never opens or locks the node in RPC mode; the service can continue synchronizing with peers. Choose Direct only when the other node is stopped. Direct mode owns the exclusive data-directory lock until disconnection. There is no automatic fallback between modes.
3. Issue a new receiving address from the Overview tab; the backend persists its index before the client displays it. The Activity and UTXOs tabs show confirmed and pending activity and inspect selected outputs in bounded pages. Refresh after local operations or reconnect after external chain changes.
4. Enter a recipient, exact decimal amount and explicit fee. Optional recent fee observations are historical samples, not confirmation forecasts or automatic fee selection. Confirm the intent and enter the passphrase to prepare a signed review. This consumes a change index even if the review is discarded or preparation fails. The wallet authenticates parent contents and checks the intended recipient, amount, fee and independently derived change before signing locally. RPC receives only public owners, payment intent and, upon submission, the signed transaction. Review the recipient, amount, fee, change, input count, transaction ID and observed tip.
5. Export the reviewed transaction to a new file or explicitly confirm submitting that exact transaction. Export does not reserve inputs. Submission asks the node to validate and queue it; acceptance is not confirmation or automatic peer broadcast. If an acknowledgement is missing, the wallet retains the signed draft, blocks new payments and does not automatically retry. Check submission looks for its exact ID in the local mempool and last 16 confirmed blocks. Absence is inconclusive. Export a signed copy and retain the ID before closing or explicitly abandoning an unresolved review; the draft is held in memory, not a durable journal.

Watch-only mode accepts 1–256 explicit public regtest addresses without a vault. It provides public balances, history, pending activity and UTXOs; signing and issuance are disabled.

Backup and restore use the encrypted vault backend and require both source and new destination passphrases. Existing files are never overwritten. Maintain one issuing copy of a vault; older backups cannot establish safe issuance counts on their own. Preview recovery derives a bounded page of candidate addresses without issuing them, and can display the candidate set's current confirmed balance when connected. A zero balance is not evidence that an address was unused. Advance recovery counts requires independently established next indices, explicit confirmation and vault authentication. The total must fit the client owner cap. Preserve files when the backend reports uncertain publication or synchronization. Legacy single-key migration remains a CLI workflow.

## Offline signing

Disconnect the node, open the vault and reserve a fresh offline change address. Record its index and address. Export the required public owner commitments using the CLI's HD owner export, then prepare a multi-owner request on the connected machine using the documented `hd-prepare-payment` or `rpc-hd-prepare-payment` command. Transfer the unsigned request to the offline machine. In Pay, enter the independently established recipient, amount and fee, select Sign offline request, provide the independently reviewed transaction ID and the recorded change index, and unlock locally. The backend authenticates parent transaction contents and checks exact intent, all input owners and designated change. A parent hash does not prove that the input is still unspent or on the selected chain. The offline review can only be exported; validate and submit the signed file on a connected node. Do not reuse an old change index or trust a request's claimed payment instructions.

## Limits and security

The client supports at most 256 issued receive/change owners combined; connected spending needs room for one fresh change owner. The public owner snapshot is loaded through the authenticated vault APIs and retained without private keys. Do not use other tools to modify the same vault while the client has it open. Reopen the vault after external changes. Recent history pages scan up to four selected blocks; UTXO pages contain up to 64 rows. The underlying UTXO and balance queries check indexed results against the resident ledger, so a small page can still require substantial work on a large ledger. Queries and vault operations run synchronously on the UI thread; responsiveness on large wallets has not been established. RPC refresh rejects mixed selected tips, while mempool state can change at an unchanged tip. The observed tip is not proof of chain membership or unspent status.

Passphrases are entered in masked Qt fields, not command arguments, environment variables or logs. The dialog clears its fields and explicitly cleanses its owned UTF-8 buffers. Qt strings, platform input methods, allocators and other UI internals may retain copies; GUI memory is not hardened against process inspection or forensic recovery. Signing keys are scoped to preparation. A signed draft is retained until exported, queued or discarded; it is public transaction data that may authorize spending if copied. The same node independently validates the transaction on queueing. UTXO inspection does not implement coin-control signing.

There is no public network, automatic broadcasting, hardware wallet support, platform packaging, accessibility audit or independent security review in this client. The local controller in `src/qt_wallet_controller.hpp` separates direct and same-UID RPC access. RPC authenticates local OS credentials and filesystem paths, not a remote identity or hostile process running as the same user. Stop the node before using Direct mode. The CMake option remains off by default; the x86-64 GCC CI job enables it and runs offscreen wallet tests.

## Toolkit license

The client uses the system Qt 6 Widgets shared libraries. The tested Ubuntu Qt 6.4.2 base package identifies its core source as LGPL-3 or GPL-2, with other file-specific terms; consult the applicable [Qt licensing documentation](https://www.qt.io/licensing/open-source-lgpl-obligations) and the installed package notices. The CupidCoin source remains MIT licensed. A distribution including Qt must meet the applicable Qt license terms, including notices and the relevant source and relinking requirements for LGPL components. No Qt binaries are bundled or distributed by this change.
