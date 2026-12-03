# Opt-in staged fork synchronization

December 3, 2026. Base: `4c80da83930b5feb7706e9887a97a9853fb7f93c`. Builds on [staged competing-branch imports](staged-fork-import.md) and tracks [#54](https://github.com/cupidthecat/cupidcoin/issues/54).

## One-shot integration

Set `SyncLimits::stage_losing_forks` to true when calling `sync_peer`. The default remains immediate, single-block acceptance. The one-shot client retains at most eight fully received, frame-verified, decoded-identity-checked bodies in their original encoded form. The total retained payload is at most 256 KiB, charged to a separate fixed extension of the one-shot frame budget; the usual full-block response reservation and request credit remain available. The collection window is 500 ms from the first retained body. A slow peer receives no extension to its wire deadlines. There is no live SQLite transaction or borrowed ledger state across socket waits.

Only contiguous, unknown competing bodies whose cumulative header work does not exceed the selected tip qualify. The work comparison is an eligibility hint; the storage batch independently checks headers, work and every consensus rule. The client flushes at the count, byte, collection-window and page boundaries, and before a winning or oversized body. A single retained body uses ordinary acceptance. A successful losing batch advances the sync cursor and import count only after acknowledged publication. Winning blocks use the original Node path, including pending policy preparation, reorganization and pending-file persistence.

`Node::try_accept_losing_batch` returns zero when the storage batch is ineligible or when a definite consensus rule rejects it and rollback leaves the store usable. The caller then validates and commits each block in order through ordinary Node acceptance; the first invalid body still ends the pass and preceding valid blocks remain durable. Block and header rule failures now use the existing `ConsensusViolation` type. No validation predicate changes. Other errors, including provider errors, coin-view failures, SQL errors, failed cleanup and ambiguous COMMIT acknowledgement, propagate without this fallback. An operational batch failure may leave no durable prefix, as required by the atomic storage operation. The client must reopen an unavailable store rather than retry its batch.

When a later frame fails or the peer disconnects, the client processes the already admitted complete prefix before reporting the error. If prefix validation fails, that earlier validation error takes precedence. A block, byte or elapsed-time limit similarly finishes the admitted queued unit before returning, without requesting another body. The opt-in unit can finish after the time limit, including up to eight ordinary validations if staging declines. This is a cooperative limit, not a hard latency guarantee. Only bodies admitted to the queue participate; a response that fails its frame/identity/time checks is excluded. Abrupt process termination may discard these received but unaccepted bodies. Reopening and resuming uses only accepted block IDs, so they can be fetched again. The default behavior does not defer validation or publication.

## Why continuous passes remain unchanged

The repeated multi-peer owner reserves one full response and one shared body-download claim per outbound slot. Holding several unaccepted bodies while requesting another would either release claims too early or require a new multi-claim lifetime and shared resource allowance. More importantly, runtime shutdown deliberately finishes an executing Node operation and closes sockets without starting more Node work. Flushing a retained prefix on shutdown would violate that contract; dropping it would change immediate-acceptance behavior. Therefore repeated passes ignore the one-shot flag and retain their existing buffer, claim, cursor and shutdown semantics. No change to `network_runtime.cpp` or the CLI parser is needed for the library integration. The command-line opt-in is a separate change to the one-shot parser.

## Local TCP comparison

The `staged_sync_tests` executable includes a 16-block competing page, 128 outputs per block, and a 16-block selected branch. A loopback mock peer uses the real frame protocol and serves each body on request. GCC Release and Clang Debug ASan/UBSan on WSL with OpenSSL 3.5.10 and SQLite 3.54.1 produced the same counts:

| Mode | Coin reads | History reads | Durable commits | Largest commit group | Charged wire bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Ordinary | 50,176 | 408 | 16 | 1 | 126,426 |
| Staged | 16,384 | 144 | 2 | 8 | 126,426 |

These are SQL statement executions, including the independent final rereads. Both clients accept exactly the offered 16 bodies and retain the same selected ledger. The reduction depends on consecutive losing bodies arriving within the collection window and fitting the byte and storage budgets. A slow connection, small group, large block, or storage-budget fallback may offer little or no improvement. The fixed queue cannot eliminate the quadratic worst case of repeated fork reconstruction.

## Validation

The staged-sync suite checks actual TCP batching followed by a winning block, signed pending-policy recovery, an independent connection acquiring the SQLite writer between requests, valid prefix persistence on disconnect and invalid commitment, block/byte/time limits, exact restart suffix requests, and unchanged pending files on losing imports. It also exercises typed SQL read errors, failed INSERT, COMMIT veto and WAL acknowledgement failure without retry, aggregate and single-body byte boundaries, canonical identity of known blocks, and repeated-owner immediate publication despite the one-shot flag. The two TCP comparison modes verify their stored branches with the full existing verifier.

GCC Release and Clang Debug ASan/UBSan with leak detection each passed the 713-check staged-sync test and the staged-fork, branch, persistent-tip, storage, node, consensus, network, network-download, network-runtime, network-server, provider-failure and source-inventory suites. Neither draft PR #74 nor the existing storage branch is changed.
