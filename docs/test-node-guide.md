# Test node and wallet guide

Run the examples from the repository root on Linux or WSL. Use disposable wallets and separate data directories for each test network.

## Build

The initial node targets Linux and WSL. It needs a C++20 compiler, CMake 3.20 or newer, OpenSSL 3.5 or newer with its default provider, and SQLite 3.51.3 or newer. OpenSSL supplies ML-DSA; SQLite supplies transactional storage. The pinned dependency builders also use a C compiler, Python 3, Perl, Make, curl and tar.

On a system with suitable OpenSSL and SQLite installations:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

To build the pinned OpenSSL 3.5.10 and SQLite 3.54.1 releases into this checkout:

```sh
sh contrib/build-openssl.sh
sh contrib/build-sqlite.sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

The builders verify the published archive digests and compile fresh extractions. OpenSSL's `no-tests` option disables its own test executables; it does not disable CupidCoin's tests. SQLite extension loading is disabled. Review upstream advisories when updating either dependency. A build lock prevents concurrent installation into the same prefix; after a hard-killed build, check that no build remains active before removing its lock directory.

For WSL, run these commands from your checkout. Keep runtime wallets on a Linux filesystem, such as `$HOME/.local/share/cupidcoin`, so POSIX file permissions can be enforced. The default data directory is `$XDG_DATA_HOME/cupidcoin/regtest`, falling back to `$HOME/.local/share/cupidcoin/regtest`.

The optional Qt 6 Widgets wallet is enabled with `-DCUPID_QT_WALLET=ON` and built as `cupidcoin-qt`. The `--network` option selects regtest, private-test or testnet-v1. [Qt wallet guide](qt-wallet.md)

## Private integration network

Choose `--network private-test` before the command. This profile has a separate genesis, transaction network identifier, address prefix (`cpvt1`) and default directory (`$XDG_DATA_HOME/cupidcoin/private-test`, or the corresponding HOME fallback). It keeps the deliberately easy fixed regtest mining rules so that partition and reorganization fixtures remain practical.

```sh
NODE="$PWD/build/cupidcoin"
OWNER=$("$NODE" --network private-test owner-address "$(printf 'a5%.0s' $(seq 1 48))")
"$NODE" --network private-test --datadir "$HOME/private-a" mine 3 "$OWNER"
"$NODE" --network private-test --datadir "$HOME/private-a" run --listen 127.0.0.1:18451
# In another terminal:
"$NODE" --network private-test --datadir "$HOME/private-b" sync 127.0.0.1:18451
"$NODE" --network private-test --datadir "$HOME/private-b" verify
```

The example owner is an arbitrary public commitment with no known private key. Use it only for disposable mining and synchronization. Private-test supports deterministic wallets, offline signing, recovery scans and watch queries. Select the same explicit network for every command and use a fresh vault for that network. Backups and restored copies suspend issuance and payment signing. After establishing safe receive and change bounds independently and retiring competing issuing copies, use `hd-resume-issuance FILE RECEIVE CHANGE`. Local RPC and legacy single-key commands apply to regtest. Keep private-test inside the lab. [Network separation](research/private-test-network.md) · [Private wallet recovery](research/private-wallet-profile.md)

## Testnet-v1

Use `--network testnet-v1` for the versioned ASERT chain. Its addresses start
with `cpt1` and its default directory ends in `cupidcoin/testnet-v1`. In a
local test, create a fresh encrypted vault, issue a receive address and pass
the address to `mine`.

```sh
NODE="$PWD/build/cupidcoin"
"$NODE" --network testnet-v1 hd-init "$HOME/testnet-v1.vault"
"$NODE" --network testnet-v1 hd-address "$HOME/testnet-v1.vault" receive
"$NODE" --network testnet-v1 mine 1 ADDRESS_FROM_PREVIOUS_COMMAND
"$NODE" --network testnet-v1 run --listen 127.0.0.1:18452
# From another terminal, use a separate node directory.
"$NODE" --network testnet-v1 --datadir "$HOME/testnet-v1-peer" sync 127.0.0.1:18452
"$NODE" --network testnet-v1 --datadir "$HOME/testnet-v1-peer" verify
```

Coinbase outputs mature after 12 blocks. The backup and issuance procedures
above apply, and the funds are valueless. Public bootstrap remains under
qualification.
[Testnet-v1 parameters and evidence](research/testnet-v1.md)

### Connect a wallet to the running node

Start the node in a directory owned by your Linux user with mode `0700`.
Run the RPC commands under the same account with the same network and
data-directory options. Use the published seed for public testnet:

```sh
install -d -m 700 "$HOME/cupidcoin-testnet"
"$NODE" --network testnet-v1 --datadir "$HOME/cupidcoin-testnet" \
  run --connect 45.56.117.237:39454 --local-rpc
# From another terminal:
"$NODE" --network testnet-v1 --datadir "$HOME/cupidcoin-testnet" rpc-info
```

Use the tip from `rpc-info` and public wallet addresses to prepare a
payment with `rpc-hd-prepare-batches TIP CHANGE RECIPIENT AMOUNT FEE REQUEST
--owners-file FILE`. The file contains one testnet address per line and
includes the designated change address. Review and sign the request
with the encrypted vault in a separate wallet process. Then run
`rpc-submit TXFILE TXID` and use `rpc-watch-pending` and
`rpc-watch-balance` to follow the payment. Private-test supports the
same commands with its own addresses and a private-test peer endpoint.
[Local RPC protocol and limits](research/local-rpc.md)

### Mine while the node serves peers

Use a private node directory owned by your Linux user with mode `0700`.
Start the peer service with a testnet reward address. Run a worker under the
same user in another terminal. Replace `ADDRESS` with a `cpt1` address from
the wallet you want to receive rewards.

```sh
"$NODE" --network testnet-v1 run --listen 127.0.0.1:18452 --mine-to ADDRESS
# From another terminal:
"$NODE" --network testnet-v1 mine-worker 0
```

Give `mine-worker` a positive count to stop after that many acknowledgments.
Stop either command with Ctrl+C. The worker refreshes its header after each
nonce batch and resumes with the same job when the tip and template agree.
Use one worker per node. The mining socket requires the same account and
network. Add `--local-rpc` to the same `run` command to enable wallet
queries and submissions alongside mining.
[Job format and validation](research/mining-worker.md)

To divide one job among separate machines, use the
[`mining-work` file exchange](research/external-mining-work.md). Each worker
can inspect the full template and confirm the agreed payout before creating a
reviewed header and searching a disjoint nonce range. Return the solved proof to
the node operator for explicit submission. The continuous `mine-worker`
command does not coordinate ranges between workers.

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

Create a separate encrypted backup with `wallet-backup FILE` and test it with `wallet-restore FILE` in an empty wallet directory. Both commands refuse to overwrite existing files. Keep wallet directories owned by your account and not writable by group or other users. `wallet-migrate` creates an encrypted copy of an existing `wallet.pem`; it leaves the original plaintext file intact. Protect that file until the encrypted wallet and backup have been verified, then retire it separately. The `--plaintext-regtest` option exists for legacy test fixtures only. This legacy wallet uses one key for receiving and change; the deterministic wallet below uses a separate file format and has not had independent security review.

`init`, `address`, `wallet-backup`, `wallet-restore`, `wallet-migrate` and `wallet-passphrase-change` work without opening blockchain or mempool data. An intact wallet can therefore be backed up or restored even when those files are damaged or a node is running. Concurrent wallet operations return a busy error; retry after the other operation finishes. New wallet directories are private to your account, and existing directory permissions are preserved.

Every encrypted save reopens the published file and verifies its public key before reporting success. If publication succeeded but directory synchronization or readback failed, the command reports that uncertainty and preserves the file. Keep it and the source backup for inspection; an occupied destination is never replaced automatically. The [wallet recovery record](research/wallet-recovery-2026-12-02.md) describes the tested Linux failure boundaries and remaining portability work.

Run `cupidcoin --datadir DIRECTORY wallet-passphrase-change` to change an existing encrypted regtest wallet's passphrase on Linux. Enter the current passphrase and then the new passphrase twice. With `--passphrase-fd`, supply those three newline-terminated values through a private pipe. The new passphrase must contain at least 12 bytes. The command preserves the key, encrypts it with fresh salt and nonce, checks the staged file, and atomically replaces only the authenticated wallet. A failed directory flush after replacement means the new passphrase may already be in use; preserve the file and try both passphrases before attempting another change. Create and verify a new encrypted backup. Older backups retain their original passphrases, and rotation neither revokes copied keys nor securely erases the old ciphertext. [Rotation design](research/wallet-passphrase-rotation.md).

The C++ key API can restore an ML-DSA-65 key from its original 32-byte seed and a trusted expected owner. It exports a retained seed only after reproducing the complete public key. Expanded-only keys still need their full encrypted backup. The CLI recovery workflow uses encrypted backups, not a recovery phrase. [Seed recovery design and tests](research/mldsa-seed-recovery-2026-12-02.md).

Run `cupidcoin address bech32m` to display the wallet's 89-character regtest address beginning with `cprt1`. Use `address legacy` or plain `address` for the 112-character `cpr1` form understood by older nodes. Both forms identify the same receiving key. Current regtest commands accept either for payment, balance lookup and mining. A Bech32m address may be entirely lowercase or entirely uppercase. [Address format and compatibility](research/regtest-payment-addresses.md).

`balance` reports confirmed funds and funds mature for the next block. The node computes both totals from one indexed read at the selected tip. Both totals include confirmed inputs reserved by pending payments. For a payment and its explicit fee, the wallet excludes reserved and immature coins. It chooses the smallest single coin that covers the total, or the fewest inputs needed by taking the largest eligible coins first. Coinbase outputs mature after 100 blocks. Regtest halves its 50-coin initial subsidy every 150 heights and uses an easy fixed target. These parameters apply to regtest. [Wallet input-selection measurements](research/wallet-input-selection.md).

An encrypted regtest wallet can sign a payment on a separate offline machine. First obtain the wallet's receiving address. On the connected node, prepare a request using that address and the intended recipient, amount and fee. Transfer the request to the offline machine and inspect it there. Check the recipient and amounts against your own payment instructions, review the input outpoints, then record the inspected transaction ID. Supply that ID and the independently established recipient, amount and fee when signing. Transfer only the signed transaction back to the node.

```sh
# Connected node (no wallet needed)
cupidcoin --datadir "$NODE_DIR" prepare-payment "$OWNER" "$RECIPIENT" 1.25 0.00001 payment.cprq
# Offline machine (encrypted wallet, no node required)
cupidcoin inspect-payment payment.cprq
cupidcoin --datadir "$WALLET_DIR" sign-payment payment.cprq "$REVIEWED_TXID" "$RECIPIENT" 1.25 0.00001 signed.bin
# Connected node
cupidcoin --datadir "$NODE_DIR" submit signed.bin "$REVIEWED_TXID"
```

The signer authenticates the amount, owner and scheme of each referenced output by hashing its parent transaction's witness-free contents and checking the output index. It accepts only unsigned single-owner regtest payments with change returned to the same owner, and rejects a different transaction ID even if the payment totals agree. Every signature commits to all authenticated previous outputs. Parent hashes establish the contents at those outpoints, not their existence on the selected chain, maturity or unspent status; the connected node independently validates the signed transaction on submission. Preparation does not reserve inputs. The request contains public transaction data and can reveal which coins the wallet holds. The pre-release version 1 request format is rejected; regenerate such files with the current `prepare-payment`. [Offline signing design](research/offline-payment.md).

`history ADDRESS FIRST COUNT [TIP]` reports confirmed activity for an address on the selected test network without unlocking a wallet. Start at height 1, request up to 16 blocks, and pass the returned `next_height` and `tip` to the next call. A null continuation means the scan is complete; if the selected tip changes, restart the scan. Each entry includes its block, confirmations, coinbase flag, and separate gross received and spent amounts (including change). Pending payments are excluded. A page may contain no matching entries and still have a continuation. This direct command reads stored block bodies and undo data. [History design](research/wallet-history.md).

For explicit opt-in to the public history cache, use `history-indexed ADDRESS FIRST COUNT [TIP]` or `watch-history-indexed FIRST COUNT ADDRESS...` (including the existing watch-history cursor syntax). They return the same JSON as their direct counterparts on the selected test network and require exclusive access to the node directory. They create or refresh `wallet-history.sqlite`, a separate rebuildable index bound to the selected network, genesis and consensus parameters. Every process opening the index verifies the entire selected history against the source, including an already populated cache. A one-page CLI query can therefore cost more than direct history, particularly on a long chain. In-process refreshes reuse independently checked block anchors but still check the retained rows. Use separate node directories for each network. Ordinary history and RPC commands remain independent of the cache. [Persistent history design](research/persistent-wallet-history.md).

`pending-history ADDRESS` reports gross receipts and spent confirmed outputs for payments currently in the local regtest mempool, with the selected tip hash and height. Change appears in both the receipt and debit calculation as appropriate. These entries are unconfirmed and can disappear after eviction, a conflicting block or confirmation. A reorganization can return an eligible disconnected payment to the pool. The query requires no wallet unlock, resolves inputs through a checked database snapshot and returns no partial result if an input is missing. The tip identifies the selected chain, not a version of the mempool: pending activity can change while the tip stays the same.

The first open of a version 1 SQLite chainstate builds the owner index and advances the local schema to version 2. Stop the node and back up the complete data directory before upgrading if you need to run the older binary again. A version 1 binary requires its own pre-upgrade copy. The [storage research record](research.md#indexing-owner-balances) covers the migration and its disk cost.

## Deterministic regtest wallets

Each explicit `.chd` file holds an encrypted random root and independent receiving and change issuance counters. Create separate files for independent wallets. Keep them on a private Linux filesystem. The wallet commands that issue, export, back up or restore addresses do not need node data.

```sh
cupidcoin hd-init "$WALLET_FILE"
cupidcoin hd-address "$WALLET_FILE" receive
cupidcoin hd-address "$WALLET_FILE" receive
cupidcoin hd-state "$WALLET_FILE"
cupidcoin hd-owners "$WALLET_FILE" receive 0 2
cupidcoin hd-backup "$WALLET_FILE" "$BACKUP_FILE"
cupidcoin hd-restore "$BACKUP_FILE" "$RESTORED_FILE"
```

Backup and restore prompt for the source passphrase and then a new destination passphrase twice. They never overwrite a file. Protect the backup separately. Keep only one issuing copy of a wallet: restoring an older snapshot cannot detect a counter rollback, and an unused address cannot be discovered on chain. `hd-recovery-owners FILE PURPOSE START COUNT` previews a finite range without issuing addresses. Export pages hold at most 128 owners; each purpose supports at most 1,000,000 issued indices.

To find confirmed activity after restoring an older snapshot, stop the local node service and run a bounded scan using its data directory:

```sh
cupidcoin --datadir "$NODE_DIRECTORY" hd-recovery-scan "$RESTORED_FILE" 300 40
```

This scans receiving indices 0 through 299 and change indices 0 through 39, including addresses beyond the backup's counters. The optional final argument is an expected selected tip hash. Output is newline-delimited JSON: each `page` record contains the tip, purpose, starting index, count, cumulative progress and matches, including spent-only addresses. A successful final `summary` reports the scanned counts, authenticated starting counters and highest historically observed indices plus one. Balances are confirmed amounts and amounts mature for the next block; they include confirmed coins reserved by pending payments. A failed or interrupted scan has no successful summary; discard partial results and restart at the current tip after a reorganization.

The scanner does not change counters or discover pending-only receipts, disconnected history, addresses outside the requested ranges, or previously issued addresses that never received funds. It always reports `issuance_complete: false`. Use independently retained issuance records to establish conservative next indices. Only then, as a separate authorized action, run `hd-advance-recovery FILE RECEIVE CHANGE` with those independently established counts. Never lower counters or interpret an unused gap or the highest observed index as proof of complete issuance recovery. Scanning requires an unlocked root and the direct path reads the selected chain once per owner page.

Use `hd-recovery-scan-indexed FILE RECEIVE CHANGE [TIP]` to opt in to the public history cache. It verifies the entire selected history on open, then uses indexed first-receipt lookups for every bounded owner page and the existing checked UTXO queries for balances. For a scan of many pages this avoids repeatedly reading all block bodies. The output and counter rules are unchanged. With `--network private-test`, suspended backups can be scanned but remain suspended; only the separate `hd-resume-issuance` operation with independently established bounds can resume them. No cache command establishes complete prior issuance. If cache validation fails, the direct commands remain available. To discard the derived index, stop the Node and preserve or remove only its `wallet-history.sqlite` and associated rollback journal, independently of the authoritative chainstate. Do not discard an unrelated file using that name.

`hd-rotate-passphrase FILE` changes the passphrase of an existing encrypted HD vault offline. With `--passphrase-fd`, provide the current passphrase and the new passphrase twice as separate lines. The replacement preserves the root, issuance state and any saved submission. Existing backups still use their original passphrases.

For an online payment, `hd-send FILE RECIPIENT AMOUNT FEE` durably reserves a fresh change address from one authenticated vault snapshot, streams the issued owner commitments in bounded pages, selects eligible inputs across all pages, derives the selected signing keys and publishes the exact signed transaction and issuance counts in a private recovery record before submitting to the local node. It clears the record only after local admission and a flushed receipt. If interrupted, inspect the record with `hd-submission FILE`, check the exact transaction ID and follow the [submission recovery procedure](research/wallet-submission-recovery.md) before issuing or signing again. `hd-create-payment FILE RECIPIENT AMOUNT FEE TXFILE` validates and writes a signed payment instead. These commands support the full issued address ranges, subject to the 128-input transaction limit. They retain bounded candidate and signing sets, but deriving public owners still requires the root and takes time proportional to the number of issued addresses. The reservation remains used even if no change is needed or the payment fails.

For offline multi-address payments, issue a fresh change address with `hd-address FILE change` on the offline signer and retain its index. Export issued public addresses with `hd-owners`; transfer only the addresses to the connected node. Run `hd-prepare-payment CHANGE RECIPIENT AMOUNT FEE REQUEST OWNER...`, including the designated change address in the owner set. For larger sets, save the exported addresses as plain text, one address per line, and use the alternative form:

```sh
cupidcoin hd-prepare-payment "$CHANGE" "$RECIPIENT" 60 0.001 "$REQUEST" --owners-file "$OWNERS_FILE"
```

Both forms select across bounded public owner pages, with a maximum of 2,000,000 supplied addresses. Each page must contain distinct owners; repeated owners across pages cannot count the same coin twice. The file must contain only addresses, not JSON or comments. A public owner list reveals which addresses belong together; keep it private.

These direct node commands require exclusive access to the data directory. If the node is running with `run --local-rpc` or `rpc-serve`, `rpc-hd-prepare-payment CHANGE RECIPIENT AMOUNT FEE REQUEST OWNER...` accepts up to 256 public owners. For up to 1,024 owners, use `rpc-hd-prepare-batches TIP CHANGE RECIPIENT AMOUNT FEE REQUEST --owners-file FILE`, obtaining the selected tip from `rpc-info`. This operation also accepts positional addresses and limits the coin rows, parent blocks and time spent preparing a request. Both commands leave wallet unlocking to the signer and do not reserve coins. Use `rpc-submit FILE TXID` for independently signed transactions. Larger owner streams, requests exceeding the work allowance, and the full recovery scan require direct commands with the service stopped. See the [local RPC boundary](research/local-rpc.md).

On the offline device, inspect the request and independently verify the recipient, amount, fee, transaction ID and change address. Run `hd-sign-payment FILE CHANGE_INDEX REQUEST TXID RECIPIENT AMOUNT FEE TXFILE` with the retained index. The signer authenticates every parent output, finds the selected owners within its issued derivation ranges, retains only the matching signing keys and requires the exact designated change owner. The version 3 request format is unchanged and remains distinct from the version 2 single-owner request. Signing does not establish unspent status or that a previously issued change index has never been used; never reuse a change index and retain the issuance records. Submit the signed file on the connected node using its reviewed ID.

The migration command `hd-migrate-payment CPW HD AMOUNT FEE TXFILE` signs an explicit transfer from the old encrypted single-key wallet to a newly issued receiving address in the deterministic wallet. It preserves the old key and does not submit the transaction. Review the returned recipient and transaction ID, then submit the file with that ID. Retain and verify both backups, including any remaining old-wallet funds. The old independent private key is not derivable from the new root.

Export public addresses to an observer through a trusted channel. `watch-balance ADDRESS...` aggregates confirmed and next-block mature funds; `watch-pending ADDRESS...` reports gross receipts and debits from the current local mempool. `watch-history FIRST COUNT ADDRESS...` scans selected blocks, up to 16 per page. Continue with `watch-history --cursor TOKEN COUNT ADDRESS...` and the same owner set. Cursors bind the selected tip and canonical owner set; they are not authentication tokens. All watch commands accept 1 to 256 distinct addresses and require no private key. There is no public child derivation or persistent watch-only database.

`watch-utxos COUNT ADDRESS...` lists up to 128 selected coins, including their outpoints, owners, values, creation heights, maturity and local reservation flags. Continue with `watch-utxos --cursor TOKEN COUNT ADDRESS...`. Reservations can change even at the same tip. The page retains bounded results but still scans all matching owner ranges and checks their completeness against the resident ledger. This is inspection, not explicit coin-control signing.

`fee-observe [BLOCKS] [TIP]` reports the aggregate fee rate over at most 16 recent selected blocks in atomic units per 1,000 framed bytes. Empty samples return `no_data` and a null rate; fewer than eight transactions or three nonempty blocks return `low_sample`. `fee-quote INPUTS OUTPUTS RATE` computes an exact signed-size fee rounded up for explicit counts and rate, without opening the node. Payments still require an explicit fee. The historical observation is not a confirmation forecast or relay guarantee. See the [vault specification](research/deterministic-vault.md) and [fee observation record](research/selected-fee-observation.md).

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

The bare port in this example binds and connects only to `127.0.0.1`. For IPv6 loopback, use `serve '[::1]:39444'` in the server terminal and `sync '[::1]:39444'` in the client terminal. `serve`, `sync` and `relay` also accept an explicit `IPv4:PORT` or `[IPv6]:PORT`; ports must be in 1..65535. A non-loopback bind is explicit and must name an address available to that host. Clients on other machines use the server's numeric address and port.

Wildcard listeners `0.0.0.0:39444` and `[::]:39444` bind their named address family. IPv6 listeners explicitly accept IPv6 only; `serve` has one listener, while `run` below can coordinate both families. Wildcards are rejected as destinations. Hostnames, IPv6 zones and link-local IPv6 addresses are unsupported. Mapped IPv4 literals normalize to IPv4. Endpoint and synchronization arguments are validated before Node opens or creates files, and relay validates its endpoint before opening the transaction file. The [endpoint decision](research/numeric-endpoints-2026-12-02.md) records these rules and the tested scope.

Wire version 2 exchanges a locator of at most 80 known hashes and pages of at most 16 active-chain headers. The client checks every header before requesting unknown block bodies, and every body passes independent consensus validation. Accepted progress survives disconnects and restarts. `run` can interleave several peers and offers admitted pending transactions to configured peers after synchronization. Non-loopback listeners cap concurrent sessions per source address and prefix. Stop `serve` or `run` before another command opens the same directory's blockchain state. Wallet-only commands use a separate lock. [Transport limits](research/inbound-source-limits.md) and [relay behavior](research/runtime-tx-relay.md).

The server handles up to 16 admitted peers through one nonblocking event loop. Waiting for one peer's bytes does not hold the other sockets. Default policy reserves at most 16 MiB for retained frame headers and payloads, closes connections that exhaust credit, and applies a five-second idle deadline and 60-second lifetime. Only transferred bytes renew idle time. Frame checksums hash the network and message-type prefix followed by the existing payload, without making a second payload-sized copy. Node validation and storage remain serial and can finish after a deadline; temporary dispatch data, peer metadata and kernel buffers are outside the frame allowance. The [scheduler record](research/peer-scheduler-2026-12-02.md) explains fairness, resource accounting and the remaining public-network work.

Each `sync` call shares one budget across all its connections. Optional limits follow the endpoint:

| Option | Default | What it limits |
| --- | ---: | --- |
| `--max-blocks N` | 256 | Previously unknown block-body requests |
| `--max-bytes N` | 134,217,728 | Reserved frame bytes in both directions, including handshakes and framing |
| `--max-time-ms N` | 30,000 | Cooperative elapsed-time allowance, including connection retries and socket waits |

The JSON result includes `new_blocks`, `height`, `charged_bytes` and `stop`. A stop of `complete` means this peer reported no continuation and the client finished its exchange. `block_limit`, `byte_limit` and `time_limit` preserve accepted progress; run `sync` again to continue, including after restarting the node. A zero allowance performs no peer work. Invalid options, malformed peer data, consensus failures and storage errors still fail the command.

`charged_bytes` measures reservations, not actual wire traffic: a payload admitted by its valid header remains charged if its transfer later stalls. An oversized reservation stops before the payload is allocated. The deadline interrupts socket waits and is checked between validation steps; validation or a durable commit already in progress may finish after the allowance expires. These limits do not bound total retained history or provide public peer discovery and independent outbound selection.

Use `create-payment ADDRESS AMOUNT FEE FILE` to save a signed transaction and `relay ENDPOINT FILE` to submit it to a running peer. A recipient node must first synchronize the blocks containing its funds. The mempool accepts spends of confirmed outputs; ordinary submission and relay reject conflicting payments. When the pool reaches its 256-transaction or 8 MiB serialized limit, a nonconflicting payment may displace lower fee-rate payments. Mining revalidates the bounded pool against the selected database snapshot and derives fresh fees and sizes before selecting higher fee rates first. Sizes include each signature and transaction length prefix. Equal rates retain arrival order; a candidate that exceeds a block limit is skipped while later candidates remain eligible. The [mining record](research/mining-coin-view-2026-12-02.md) describes the snapshot and failure boundaries.

`prepare-fee-bump REQUEST OLD_ID NEW_FEE FILE` prepares an unsigned replacement from a saved, reviewed request. It preserves the payment and inputs and draws the fee increase from the original change. Review the new ID and fee, then sign through the usual offline payment command. [Offline fee preparation](research/explicit-pending-replacement.md#offline-fee-preparation)

When only the payment receipt is available, use `prepare-pending-fee-bump OLD_ID CHANGE RECIPIENT AMOUNT NEW_FEE FILE` against a stopped node or `rpc-prepare-pending-fee-bump` against a running node. Both check the receipt's original payment and change before preparing the replacement. [Pending fee preparation](research/explicit-pending-replacement.md#preparing-from-a-pending-payment)

For an encrypted HD vault and a stopped node, `hd-replace-pending FILE CHANGE_INDEX OLD_ID NEW_ID RECIPIENT AMOUNT NEW_FEE` signs and submits the reviewed replacement in one command. Use the original change index from the payment receipt and the new ID from the unsigned review. The command checks both IDs and the exact payment terms before signing. It uses the original change to pay the fee increase. If the command is interrupted, inspect both IDs with `hd-submission` and check their status before attempting another payment. [Submission recovery](research/wallet-submission-recovery.md)

`replace-pending FILE OLD_ID NEW_ID FEE` explicitly replaces one unexpired pending transaction on a stopped node. `rpc-replace-pending` takes the same arguments on the running local service. Supply an independently prepared, signed replacement file and review its recipients, amounts, change, base transaction ID and exact absolute fee before invoking either command. The replacement must spend exactly the same confirmed inputs and increase both the absolute fee and framed-byte rate, with an additional fee of at least one atomic unit per replacement framed byte. It cannot evict unrelated payments. The command does not sign transactions or access a wallet. Check both IDs after an unacknowledged operation; the old payment may still be accepted by another node or included in a valid block. There is no automatic replacement or network-wide fee-bump guarantee. See [explicit replacement policy](research/explicit-pending-replacement.md).

Block acceptance prepares the replacement pending set before committing the selected chain. If the later mempool-file write fails, the block remains accepted and the live pending set already reflects it. Restart filters the older file; a payment recovered from a disconnected branch but never saved may need rebroadcast. Retrying an already known block does not repeat the file write. The [publication record](research/mempool-publication-2026-12-02.md) describes the tested boundaries.

## Run listeners and outbound peers together

`run` owns one Node while servicing listeners and repeated synchronization passes. With Alice's server on port 39444, Bob can listen on both loopback families and keep checking Alice:

```sh
"$NODE" --datadir "$BOB" run \
  --listen 127.0.0.1:39445 --listen '[::1]:39445' \
  --connect 127.0.0.1:39444
```

Explicit host addresses and the family-specific wildcard listeners above work with `run` too. At most one listener per family and 64 distinct numeric destinations are accepted. Listener-only and outbound-only operation are supported. All listeners bind before the readiness record or any peer dial; a partial bind failure closes the earlier listeners. Accepted blocks persist in the same indexed chainstate used by the one-shot commands.

Add `--remember-peers` to save endpoints that finish a synchronization pass. For example, start with `run --connect 127.0.0.1:39444 --remember-peers`, then restart with `run --remember-peers` to reconnect without typing the endpoint again. Explicit destinations take precedence over saved ones; both count toward the 64-peer limit. The local `peers.dat` file is bound to the network and genesis and checksummed. A corrupt or incompatible file causes startup to fail before any socket is opened. To stop using saved peers, omit the flag. To forget them, stop the node and remove `peers.dat`. Only explicitly configured or previously saved destinations can enter this cache. It neither discovers peers nor authenticates them. [Peer cache design](research/peer-cache.md).

The three synchronization options above apply to each pass and must be positive for `run`. Additional options are:

| Option | Default | Effect |
| --- | ---: | --- |
| `--max-outbound N` | 2 | Concurrent outbound passes, capped by the destination count |
| `--max-peers N` | 16 | Admitted inbound sessions |
| `--max-accepts-per-second N` | 128 | Accept attempts across both listeners in any rolling second (1–1024) |
| `--max-buffer-bytes N` | 16,777,216 | Aggregate retained/reserved frame allowance for both directions |
| `--refresh-ms N` | 30,000 | Delay after reaching a peer's reported tip |
| `--limit-interval-ms N` | 250 | Delay after a pass reaches its block, byte or time allowance |
| `--retry-initial-ms N` | 1,000 | Initial delay after a recoverable peer failure |
| `--retry-max-ms N` | 60,000 | Maximum exponential retry delay |

Outbound frame entitlements are reserved before the remaining allowance is assigned to inbound sessions. A full inbound set or a peer holding a partial response therefore cannot consume another admitted outbound slot's entitlement. Failed and refused accepts also consume the shared rate allowance. The runtime pauses accepting new connections until credit returns; existing sessions, outbound work and local RPC keep their normal schedules. A connection flood can still delay new legitimate peers. Each peer keeps its own validated progress hint during the run. Node validation, database work and callbacks stay on one owner thread; a synchronous validation or disk operation can still delay other peers. The [runtime decision](research/peer-runtime-2026-12-02.md) specifies these limits and the source comparisons behind them.

Concurrent outbound passes share ownership of requested block bodies. When two peers offer the same unknown block, one requests it and the other waits without charging a body request or reserving its payload. After the owner accepts the block, the waiting pass reuses it; after a failure, another pass can request it. Waiting retains the pass, idle and connection deadlines, and independent blocks can still download concurrently. Each pass processes its own page in order. The [download coordination record](research/shared-block-downloads.md) describes the bounds, failure behavior and remaining scheduling limits.

Use `run --connect ENDPOINT --announce-blocks` to offer blocks to a reachable peer. An outbound-only mining node can use this option with `--mine-to` and keep its listener disabled. After a complete sync, the publisher offers the next block after the peer's last reported or acknowledged position. The receiver checks a known parent, header rules and proof of work before requesting a body. It validates and stores the body through the same acceptance path as sync. The receiver can handle one offered body at a time. It shares duplicate detection with ordinary sync while leaving its outbound slots available. A missing parent or busy receiver can defer the offer. Older peers can reject offers and continue to synchronize. Use reachable peers and ordinary sync for long divergent histories. [Block offer design](research/outbound-block-relay.md)

Completed passes emit JSON with `peer`, `new_blocks`, `stop` and `charged_bytes`; peer failures go to standard error. Reporting keeps one bounded record per stream. An unread pipe, socket or direct devpts slave can cause later records to be omitted, with an omission count emitted when capacity returns. Permanent output errors disable that stream, and shutdown does not wait to drain it. Regular-file and arbitrary-device stalls remain operating-system limits. These records are best-effort status, not a durable transaction log.

SIGINT or SIGTERM wakes the owner, lets an executing Node unit finish, and closes the peer sessions. The command reports complete or failed synchronization passes. Sustained testing across independent hosts and public bootstrap remain open.

### Discover peer addresses

Add `--discover-port PORT` to `run` to let a test node ask compatible peers for addresses after synchronization. Start from at least one known `--connect` destination. The node only dials learned addresses on the selected port, which must be in `1024..65535`. A listening node can add `--advertise ENDPOINT` for one public endpoint per address family. Its advertised port must match `PORT`, and the process must listen outside loopback for that family.

The node can continue using learned addresses if the original bootstrap disappears. Add `--remember-discovered-peers` to save successfully used routes in `learned-peers.dat`, separately from the configured destinations saved by `--remember-peers`. A restart can use only the learned cache with `run --discover-port PORT --remember-discovered-peers`, using the same network, data directory and discovery port as before. The option reserves the configured outbound slots before it binds listeners. If there are no eligible records, supply a known `--connect` destination. Use `--connect` for private, loopback or other addresses excluded from automatic dialing. Keep the test profiles on isolated infrastructure and use addresses controlled by the test operators. [Discovery protocol and limits](research/solicited-peer-discovery.md).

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
| Storage | Atomic SQLite block/UTXO/undo/history updates, exclusive lock, checked cached restart and explicit full verification |
| Addresses | Default regtest `cpr1` hexadecimal format or opt-in `cprt1` Bech32m, both carrying the same 48-byte owner commitment |

The signed transcript commits to the complete unsigned transaction, the current input index and every spent output's amount and ownership rule. Unknown signature schemes and protocol versions are rejected. Ordinary inputs must use the supported final sequence value; no relative-locktime or replacement semantics are implied.

ML-DSA addresses the signature attacks associated with quantum computers. It does not remove mining concentration, eclipse attacks, implementation bugs or a possible quantum advantage in proof-of-work search. The whitepaper distinguishes these assumptions and avoids assigning one security-bit count to the whole system.

## Validation and development

Tests cover 70 pinned NIST ML-DSA-65 key-generation, signing and verification cases, all 210 cases in a pinned Wycheproof ML-DSA-65 verification set, an independently encrypted wallet compatibility fixture, hash/serialization vectors, malformed encodings, real signatures, monetary rules, maturity, proof of work, reorganizations and paged IPv4/IPv6 exchange. Storage tests exercise cached restart, migration, reindex, corrupt records and injected write, synchronization and process failures.

Linux endpoint tests exercise real loopback sessions, native address rejection and descriptor cleanup. A separate namespace test runs real nodes on isolated non-loopback IPv4 and IPv6 addresses. It reports a capability skip if user/network namespaces or required tools are unavailable; set `CUPID_REQUIRE_NETNS=1` to make missing coverage fail the gate. These one-host tests do not establish public routing, NAT/firewall behavior or multi-host reliability.

Linux wallet tests cover failed writes, synchronization, close, publication and readback; six process-interruption boundaries; concurrent wallet commands; and recovery with damaged node files or a running node. A restored wallet must sign a payment accepted by the regtest validator. These tests preserve the v1 compatibility fixture and distinguish process interruption from power loss.

Mempool regressions inject allocation failures before and after the durable block commit, veto a SQLite commit, and fail pending-file publication. They check confirmations, conflicts, reorganizations, restart, rebroadcast and subsequent mining. The previous implementation fails the same postcommit membership assertion used by the repaired code.

Linux CI builds with GCC on native x86-64 and ARM64 hosts. The x86-64 Clang job also runs the sanitizers and parser fuzzers. All three configurations run the same fixed serialization and ML-DSA vectors, build the pinned dependencies for their architecture, and exercise the block validation and residency benchmarks.

The hosted jobs provision a temporary network namespace with isolated IPv4 and IPv6 addresses. They drop privileges before running the endpoint and coordinated-runtime tests there. Both programs must complete for a passing job. The local CTest harness still uses an unprivileged user namespace when available.

On each Linux architecture the GCC job also builds the Release node and history utility from two copies of the same Git archive in different directories. Run `python3 contrib/check-node-rebuild.py` to repeat the comparison with the local pinned libraries. It compares both executables and prints the hashes of both static libraries. The host toolchain and the compiled dependency archives are shared inputs. Independent builds of those libraries and signed release packaging still need separate verification.

To run the independent ML-DSA checks locally, use the following commands.

```sh
python3 contrib/prepare-mldsa-test.py
cmake -S . -B build-interop -DCMAKE_BUILD_TYPE=Release \
  -DCUPID_CRYPTO_INTEROP=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-interop -j4
ctest --test-dir build-interop --output-on-failure
```

This optional test dependency uses a pinned mldsa-native source archive and its own portable polynomial arithmetic and SHAKE implementation. It is not linked into the node. Tests exchange actual CupidCoin signatures in both directions, check context separation and independently signed transactions, and require the exact finite fixture. Source bytes are verified at configuration and before building the independent test library. [Fixture provenance and regeneration](../tests/data/mldsa65_vectors.md) identify the public test keys and original data.

For a Clang sanitizer build:

```sh
cmake -S . -B build-sanitize -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TYPE=Debug -DCUPID_SANITIZERS=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-sanitize -j4
ctest --test-dir build-sanitize --output-on-failure
```

`CUPID_FUZZING=ON` adds the Clang libFuzzer targets `codec_fuzz` and `chainstate_fuzz`. `CUPID_BENCHMARKS=ON` builds the signature, chainstate, block-validation and block-body residency benchmarks; these use disposable keys and synthetic inputs. `block_body_bench` reports ordinary process observations, while `block_body_alloc_bench` adds counters for C++ allocation requests and their lifetimes. Run their small correctness checks with `python3 contrib/check-block-body-bench.py build/block_body_bench build/block_body_alloc_bench`. The [validation record](validation.md) identifies executed checks, and the [signature report](benchmarks/crypto-2026-12-01.md) records the measured algorithm comparison.

The database persists accepted blocks, UTXOs, transaction IDs, reversible changes and the selected tip in one commit. The chain index retains headers, body digests, work and reversible changes; complete block bodies are read as owning values when needed. Cached startup, verification and reindex consume bodies one at a time. Reference-format startup scans historical records and reconstructs accepted state without repeating historical signature verification. Unanchored schema-v3 startup also validates every retained block against its authenticated parent state, including input signatures on losing branches.

Consensus accepts an immutable `CoinView` that returns owned coins, retains historical-ID queries, and distinguishes failed reads from absent entries. Transaction submission and mining assembly read scoped SQLite snapshots pinned to the selected tip. Submission closes its snapshot before publishing pending state; mining closes it before reward construction and proof-of-work search.

New blocks with a known parent validate inside one owned SQLite write transaction. Direct extensions read the selected state. Competing branches reconstruct their parent from selected coins and transaction identifiers read through the same transaction. Each base lookup is checked against the resident ledger. [Transaction ownership and recovery](research/persistent-tip-2026-12-02.md).

The node stores a losing or tied candidate's body and undo. A winning candidate also changes the selected UTXOs and tip. Pending preparation reads that prospective SQL state before commit. The node publishes its prepared chain and pending state after acknowledgement. Deep competing segments can revisit the same fork repeatedly. [Fork lookup measurements and rollback tests](research/persistent-forks.md).

The compatibility `validate_block` API still materializes a complete ledger. Headers, transaction IDs, undo records and the active ledger remain resident. Cached startup builds the selected ledger once and compares its entries with ordered SQLite scans in the same snapshot. Mempool recovery reads one disconnected body at a time and retains admitted payments within the policy limits. Removing permanent body retention and branch copies does not bound total memory. The [block-body measurements](benchmarks/block-bodies-2026-12-02.md) record their own source revision and distinguish allocation observations from process memory. Bounded application caches, pruning and long-history performance work remain necessary for a public network.

## Storage and recovery

`chainstate.sqlite` is authoritative after the first successful import of an existing `blocks.log`. The old journal is retained as migration evidence and no longer receives new blocks. `chainstate.required` records that the database is required; a missing, empty or unrecognized database, or an incomplete authoritative import, is rejected. Format and required migration metadata are checked before persistent initialization, and a preflight failure preserves an existing WAL rather than checkpointing it during cleanup. Preserve the whole data directory for recovery. Stop the node before copying it, and keep SQLite sidecar files with their database if they are present.

Earlier binaries cannot read the database and must not open a migrated directory. If an old binary appends to the frozen journal, the new node refuses to ignore that conflicting history. Use a separate directory when testing an earlier version. Damage to obsolete journal contents does not invalidate sound SQLite state once migration is recorded, but its recorded length must still match.

`verify` revalidates every retained block, including side branches, and compares the reconstructed state. `reindex` performs full validation and atomically rebuilds UTXOs, active transaction identifiers, accumulated work, undo records and the selected tip from canonical database block bodies. A stopped schema v4 or v5 node with intact metadata can use the [offline body repair procedure](research/verified-history-archive.md#repair-one-stored-body). A missing record calls for restoring an intact backup or synchronizing a fresh node. Checksums detect accidental corruption, and cached startup assumes trusted local storage. Importing an untrusted database snapshot as validated history is unsupported.

For an existing schema-v3 node, the optional verified metadata restart
reuses the entry, arrival and active-height index at exactly the exported
generation. Stop the node and choose two new file paths outside the data
directory. The final two arguments limit the metadata node count and
artifact size in bytes.

```sh
cupidcoin --network private-test --datadir "$NODE_DIR" \
  export-metadata-restart "$ARTIFACT" "$DESCRIPTOR" 1000000 400000000
# Retain the printed digest independently of the node and cache files.
cupidcoin --network private-test --datadir "$NODE_DIR" \
  --indexed-chain-metadata --disk-selected-state \
  --verified-metadata-restart "$ARTIFACT" "$DESCRIPTOR" "$RETAINED_DIGEST" 1000000 400000000 info
```

The same options apply to supported indexed-node commands, including
`run` and `verify`. Export performs full ordinary validation and refuses
to overwrite either file. A failed export may leave a new file; preserve
the previously retained digest and use new destinations when retrying.
The two files are synchronized separately, not atomically as a pair.
Retain the digest outside the storage failure domain; it cannot establish
freshness when stored only with the database and cache.

Import still fully validates all accepted blocks and branches, reconstructs
root authority and the owner index, and compares selected state with SQL.
`info` reports `metadata_nodes_imported` on a successful opt-in open.
An invalid cache or a different accepted generation (including a losing
branch or an intact newer suffix) rejects the open. Omit the restart
option to perform ordinary full validation and export the current
generation again. This mode does not combine with restart anchors or
omitted bodies, and makes no startup speed guarantee. See the
[restart descriptor](research/restart-cache-descriptor.md).

Use `separate-block-bodies` to opt in to [schema v5](research/durable-block-metadata.md#separate-storage-in-schema-v5) from an existing v4 directory. The command validates history and moves each body into a separate table in one transaction. It retains the complete history.

For several explicit omissions in a stopped v5 directory, use [archive recovery](research/verified-history-archive.md#restore-all-omitted-bodies) to restore them together before reopening.
The [peer recovery command](research/historical-body-requests.md#recover-a-stopped-node-from-peers) can fetch the same bodies from explicit peers when an archive is unavailable.

On-demand reads check canonical body bytes, block identity and both the stored and loaded-index digests. A failed disconnected-body read aborts a reorganization before its database commit. Header serving uses metadata independently of body access; block serving and export require a valid stored body. The body-storage change preserves the database schema and wire encoding.

## Whitepaper

Build the [whitepaper](whitepaper.pdf) with Tectonic from the repository root.

```sh
SOURCE_DATE_EPOCH=1796342400 tectonic docs/whitepaper.tex
```

Tectonic 0.17.0 produced the checked-in edition. A conventional LaTeX
installation can run `pdflatex whitepaper.tex` twice from `docs/`.
The [protocol companion](protocol-companion.tex) preserves the longer
specification and research record. Compile it separately with
`tectonic docs/protocol-companion.tex`.

## License and references

CupidCoin is distributed under the [MIT license](../LICENSE). [NOTICE.md](../NOTICE.md) records Bitcoin and cryptographic dependency attribution. The supplied Bitcoin repositories remain research references; CupidCoin uses a distinct transaction format and is not compatible with the Bitcoin network.
