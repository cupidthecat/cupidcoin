# Recover a wallet submission after interruption

The Qt wallet, `hd-send` and `hd-replace-pending` save a recovery record before asking a node to accept a signed transaction. If the process exits or the connection drops, the saved record can be inspected and exported without sending it again. Qt clears the record after an acknowledgement or a positive status query, provided the vault includes its issuance bounds. Both clients support explicit abandonment, which leaves any queued or confirmed transaction in place.

The direct CLI holds the wallet directory lock through signing, record publication, local admission, receipt output and removal. Its record contains the exact signed transaction and both counters from the authenticated vault. For an ordinary payment this records the new change reservation. A replacement checks the existing change index and records both transaction IDs. The node cannot receive the transaction until the record's file and directory have been flushed. After local admission, the CLI writes and flushes its JSON receipt before removing the record. A failed receipt or an interruption before removal leaves the transaction available for recovery. A nonzero exit does not prove the node rejected the payment. Even a flushed receipt cannot establish that a downstream program read or durably stored it.

Qt binds its open vault's identity and counters to a digest of the encrypted bytes authenticated by the passphrase. It checks that those exact bytes are still present under the wallet directory lock before publishing or removing a submission record. It holds the lock through submission and acknowledgement. If another tool changes the vault, or the file is replaced by an older backup, close and reopen it before proceeding. Advancing recovery counts in Qt refreshes the binding. The digest is held in memory and detects changes to the file; it is not a credential or a replacement for encrypted vault authentication.

This follows the ordering used by Bitcoin Core, which adds a locally created transaction to the wallet before it submits it to the node. CupidCoin currently keeps one unresolved submission record per vault identity and directory. It leaves periodic rebroadcast and a complete transaction journal for separate work. [Bitcoin Core 30.0 wallet implementation](https://github.com/bitcoin/bitcoin/blob/v30.0/src/wallet/wallet.cpp#L2074)

## Check a saved payment

Use **Check submission** in the Qt wallet with a node connected. In the CLI, export the signed payment and query it with its reviewed ID and network profile. Direct access requires exclusive ownership of the node directory. RPC uses the running node over its authenticated local socket.

```sh
cupidcoin --network testnet-v1 hd-export-submission "$VAULT" "$TXID" "$SIGNED_FILE"
cupidcoin --network testnet-v1 --datadir "$NODE_DIR" rpc-payment-status "$SIGNED_FILE" "$TXID"
cupidcoin --network testnet-v1 --datadir "$NODE_DIR" payment-status "$SIGNED_FILE" "$TXID"
```

Use `transaction-status` or `rpc-transaction-status` if you have only the reviewed ID.

For fee replacements, `hd-submission` also reports `original_txid` and `original_fee`. Use both IDs when reconciling an interrupted replacement. Qt reports the original's status alongside an unknown replacement when both observations share a selected tip. Recovery keeps the record until the replacement itself is pending or confirmed and the issuance bounds are present, or until you explicitly abandon tracking.

For a stopped node with pruned history, pass its restart anchor and
`--allow-omitted-bodies` before the command. Transaction status, pending
activity, watch balances and watch UTXOs use the selected state and the
local pool. They work when the body that confirmed a payment has been
omitted. A historical scan of that block still needs its body.

The result includes the exact transaction ID, selected tip and tip height. **Pending** reports a transaction in the node's current local pool. **Confirmed** reports inclusion in the complete selected chain at the returned tip. A reorganization can change the result. **Unknown** covers a transaction absent from both places, including an evicted or never-received payment. Absence cannot establish whether the node rejected the initial submission or whether another peer holds it. The wallet keeps the record and allows an exact signed export in that case.

The saved-payment query adds an `inputs` field when the transaction is
unknown. `present` means every input is in the selected set of unspent
outputs and the local pool reserves none of them. `reserved` means all are
in that set and another locally pending transaction uses at least one.
`missing` means the selected set lacks at least one input. This includes
outputs that were spent and outputs from a branch that lost a reorganization.
These are observations at the returned tip. In particular, a reorganization
can restore an input. The query leaves the saved record in place for all
three unknown outcomes. The field is `null` for pending or confirmed
payments and when an older node provides only its exact-ID result.

## Restore an older vault

The encrypted backup may predate a saved submission. In particular, the blockchain cannot establish the indices of addresses that were issued but never funded. [BIP 44's account discovery](https://bips.dev/44/#account-discovery) uses transaction history and assumes a bounded unused-address gap; it cannot recover arbitrary issuance metadata. [Bitcoin Core's wallet guide](https://github.com/bitcoin/bitcoin/blob/master/doc/managing-wallets.md#15-backup-frequency) likewise distinguishes deterministic key recovery from recovery of wallet metadata.

The submission record preserves the issuance counts from the authenticated vault snapshot at preparation. Qt displays their maximum with the restored counters and refuses to remove the record while either restored count is lower. A status query can still report a pending or confirmed transaction, and signed export and recovery scanning remain available. Advance the encrypted counters with the vault passphrase and explicit confirmation before checking again or abandoning tracking. This does not resume a suspended private-test or testnet-v1 vault; resumption remains a separate operation after tracking is resolved.

The bounds cover only the issuing copy at that submission. They do not establish whether further addresses were issued, including from another copy or after losing a record. Retire other issuing copies and use independent issuance records to establish complete bounds.

The CLI and Qt use the same record decoder. These offline commands work with the encrypted vault and require its passphrase; they do not open node storage.

```sh
cupidcoin --network testnet-v1 hd-submission "$VAULT"
cupidcoin --network testnet-v1 hd-export-submission "$VAULT" "$TXID" "$SIGNED_FILE"
cupidcoin --network testnet-v1 hd-advance-recovery "$VAULT" "$RECEIVE_COUNT" "$CHANGE_COUNT"
cupidcoin --network testnet-v1 hd-abandon-submission "$VAULT" "$TXID"
```

Inspection reports the exact transaction ID, current counts and minimum counts; `none` means no local record exists. Export refuses occupied destinations and preserves the record. After checking the node status separately, recording the bounds and preserving any signed bytes needed for further reconciliation, explicitly abandon tracking with the exact ID. This command does not cancel, submit or establish confirmation of the transaction. The wallet authenticates the current encrypted vault and checks both bounds while holding the directory lock before removing the exact record. Issuance, payment preparation and signing, and resuming a suspended vault are blocked until the record is removed. Do not retry `hd-send` to reconcile an uncertain result. Exporting an offline payment or using the standalone `submit` command does not create a wallet submission record.

## Local record

The owner-only file is named `.cupid-submission-` followed by the hexadecimal receive-index-zero owner commitment. Its name survives a vault rename in the same directory. Keep the file with the vault when moving it to another directory. The file contains public transaction data, including the exact signed bytes and reviewed fee, as well as links to the vault and selected network. Store it on the same private filesystem as the vault. The encrypted vault backup does not contain this record. While a record exists, the backend refuses to copy the vault to another directory; resolve tracking first. A backup already separated from the record cannot discover it.

Qt refuses to open a vault with a damaged or unreadable submission record and leaves the file available for recovery. The CLI also refuses issuance, signing, counter changes, copying and record removal in this case. Read-only inspection of the encrypted vault and independently recorded transaction IDs remains possible. A damaged record leaves the submission outcome unknown.

Version 1 has the eight-byte magic `CUPSUB\x01\x00`, four 48-byte hashes (the vault identity, profile genesis, selected tip and change owner), a little-endian u32 change index, a little-endian u64 fee, one canonical signed transaction, then a 48-byte domain-separated SHA3-384 checksum over the preceding bytes. Version 2 uses `CUPSUB\x02\x00` and inserts two little-endian u32 issuance counts, receive then change, after the fee and before the transaction. Its checksum domain is `CupidCoin/wallet-submission/v2`. The reader still accepts version 1 and uses its change index plus one as the minimum change count, with no additional receive bound. Older clients cannot read version 2.

Version 3 is used for fee replacements. It uses the magic `CUPSUB\x03\x00` and appends the original 48-byte transaction ID and little-endian u64 original fee after the issuance counts, before the signed replacement. Its checksum domain is `CupidCoin/wallet-submission/v3`. The original ID must be nonzero and distinct from the replacement ID, and the original fee must be lower than the replacement fee. Ordinary submissions continue to write version 2. Use a current wallet to recover a version 3 record.

The transaction carries the network ID. Recovery verifies the checksum, vault and genesis. It derives the recorded change owner from the unlocked vault and checks that the counters in versions 2 and 3 are in range and include the recorded change index. A restored earlier vault can verify the address without advancing its counters. The owner-only filesystem permissions protect the public record from other users. The checksum detects storage corruption.

The wallet writes and flushes a temporary file, publishes it without replacing an occupied name, and flushes the directory before sending the transaction. The wallet directory lock serializes publication and removal. Removal compares the record's exact bytes before unlinking it and flushes the directory. A failure before publication blocks submission. A failure after publishing, or after a node admits the transaction, can leave a record to reconcile when the wallet reopens. A successful acknowledgement still represents local pool admission. [Linux rename semantics](https://man7.org/linux/man-pages/man2/rename.2.html) · [Linux fsync semantics](https://man7.org/linux/man-pages/man2/fsync.2.html)
