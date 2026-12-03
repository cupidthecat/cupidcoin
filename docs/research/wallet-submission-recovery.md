# Recover a wallet submission after interruption

The Qt wallet saves a recovery record before it asks a node to accept a signed transaction. If the process exits or the connection drops, opening the vault restores the exact payment review without trying to send it. Disconnecting the node or closing the vault leaves the record in place. The wallet clears it after an acknowledgement, a positive status query, or the user's explicit decision to abandon tracking. Abandoning tracking leaves any queued or confirmed transaction in place.

This follows the ordering used by Bitcoin Core, which adds a locally created transaction to the wallet before it submits it to the node. CupidCoin currently keeps one unresolved submission record per vault identity and directory. It leaves periodic rebroadcast and a complete transaction journal for separate work. [Bitcoin Core 30.0 wallet implementation](https://github.com/bitcoin/bitcoin/blob/v30.0/src/wallet/wallet.cpp#L2074)

## Check a saved payment

Use **Check submission** in the Qt wallet with a node connected, or use either CLI query below with the exact reviewed ID and the matching profile. Direct access requires exclusive ownership of the node directory. RPC uses the running node over its authenticated local socket.

```sh
cupidcoin --network testnet-v1 --datadir "$NODE_DIR" rpc-transaction-status "$TXID"
cupidcoin --network testnet-v1 --datadir "$NODE_DIR" transaction-status "$TXID"
```

The result includes the exact transaction ID, selected tip and tip height. **Pending** reports a transaction in the node's current local pool. **Confirmed** reports inclusion in the complete selected chain at the returned tip. A reorganization can change the result. **Unknown** covers a transaction absent from both places, including an evicted or never-received payment. Absence cannot establish whether the node rejected the initial submission or whether another peer holds it. The wallet keeps the record and allows an exact signed export in that case.

## Local record

The owner-only file is named `.cupid-submission-` followed by the hexadecimal receive-index-zero owner commitment. Its name survives a vault rename in the same directory. Keep the file with the vault when moving it to another directory. The file contains public transaction data, including the exact signed bytes and reviewed fee, as well as links to the vault and selected network. Store it on the same private Linux filesystem as the vault. Exporting a backup of the encrypted vault is a separate operation and does not include this record.

Qt refuses to open a vault with a damaged or unreadable submission record and leaves the file available for recovery. The CLI can still inspect the encrypted vault and check any independently recorded transaction ID. A damaged record leaves the submission outcome unknown.

Version 1 has the eight-byte magic `CUPSUB\x01\x00`, four 48-byte hashes (the vault identity, profile genesis, selected tip and change owner), a little-endian u32 change index, a little-endian u64 fee, one canonical signed transaction, then a 48-byte domain-separated SHA3-384 checksum over the preceding bytes. The transaction carries the network ID. Recovery verifies its checksum, vault and genesis, and derives the recorded change owner from the unlocked vault. A restored earlier vault can derive and verify that address without advancing its counters. The checksum detects storage corruption. The owner-only filesystem permissions are the trust boundary for the public record.

The wallet writes and flushes a temporary file, publishes it without replacing an occupied name, and flushes the directory before sending the transaction. The wallet directory lock serializes publication and removal. Removal compares the record's exact bytes before unlinking it and flushes the directory. A failure before publication blocks submission. A failure after publishing, or after a node admits the transaction, can leave a record to reconcile when the wallet reopens. A successful acknowledgement still represents local pool admission. [Linux rename semantics](https://man7.org/linux/man-pages/man2/rename.2.html) · [Linux fsync semantics](https://man7.org/linux/man-pages/man2/fsync.2.html)
