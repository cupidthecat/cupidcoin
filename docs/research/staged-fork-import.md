# Staged competing-branch imports

December 3, 2026. Base: `13dd800127598f2ec274c8f51092d4c3ffd213d1` (PR #118). Follow-up to [#54](https://github.com/cupidthecat/cupidcoin/issues/54) and the separate draft PR #74. This report describes the original v2 staging implementation and measurements. For current v3 acceptance, see [persistent branch state](../persistent-branch-state.md); for the subsequent network integration, see [staged fork synchronization](staged-fork-sync.md).

## Acceptance and ownership

`Chainstate::accept_losing_batch` accepts a contiguous sequence of two to sixteen new blocks whose cumulative work never exceeds that of the selected tip. The caller supplies already decoded blocks and the serialized chainstate owner calls the method synchronously. The caller must fall back to ordinary acceptance when the method returns zero. A known block, discontinuity, unknown first parent, winning block or exhausted staging budget declines the entire batch. A validation or storage error throws. No valid prefix is published separately.

The method begins one SQLite write transaction, binds the selected tip, and reconstructs the first parent with the existing sparse overlay. Each candidate uses the same header and transaction validator as single-block acceptance. A staged header can contribute to the next block's ancestry, including the full difficulty adjustment window. The candidate's validated delta updates the transaction-local branch overlay. All previously selected-base reads go through the checksummed SQL view and the independent resident mirror on first touch.

All entries, bodies and the arrival vector capacity are prepared before persistence. The selected state stays unchanged. In the apply phase, the owner inserts just the canonical block and undo records in arrival order. The selected phase uses a new SQL view in the same pinned transaction to reread every original value in the overlay, including absent coins and historical IDs. The selected tip must still agree; the connection's total row change count must account for exactly the inserted block records. The count detects unexpected writes on the owning connection, but is not a data authentication mechanism. No other connection can commit selected-row changes during `BEGIN IMMEDIATE`.

After acknowledged COMMIT the prepared map nodes transfer into the chain index, and the reserved arrival vector receives their IDs. No allocation or new SQL is needed after acknowledgement. No overlay, statement or query result survives the transaction. An interrupted reread, invalid tail or failed INSERT rolls back the whole batch. A failed COMMIT acknowledgement makes the store unavailable until reopening; recovery follows the durable all-or-none outcome. Winning reorganizations and pending policy use the ordinary path.

## Resource limits

The staging budget is 16 blocks, 8 MiB of canonical body bytes and 16,384 work items. Items charge each ancestor header visited, each entry of the initial disconnect/connect paths, every spent coin, created coin and historical ID in those deltas, and each proposed transaction, input and output. Initial paths and deltas must fit before materialization. The budget conservatively charges even outputs consumed inside the same block. The existing block/transaction limits apply during encoding and validation.

These limits bound the optional staging operation, not fork depth, consensus validity, total process memory or wall time. A caller must retain the decoded input blocks; temporary encoding buffers and container capacity can exceed the byte count. The resident index and arrival vector still grow with the accepted chain, and a capacity expansion can require memory proportional to the existing arrival index. Deep or wide branches remain eligible for ordinary acceptance. No stored block or undo is removed.

## Measurements

The GCC Release benchmark uses the same chainstate build for both modes, with OpenSSL 3.5.10 and SQLite 3.54.1 under WSL. Each competing block creates 128 outputs. The active chain has 32 blocks except in the budget-fallback case (127). Adjacent and burst-churn cases group consecutive blocks by parent, up to the staging limit. Strict alternation switches branches after every block. The fallback case proposes two blocks from genesis against the wide active branch.

| Workload | Blocks | Single point reads | Staged point reads | Single / staged commits | Single / staged peak transient C++ bytes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Adjacent | 32 | 200,240 | 33,056 | 32 / 2 | 2,193,365 / 2,337,224 |
| Burst churn | 64 | 400,480 | 115,648 | 64 / 8 | 2,193,365 / 2,275,808 |
| Alternating | 64 | 400,480 | 400,480 | 64 / 64 | 2,193,365 / 2,193,365 |
| Budget fallback | 2 | 33,155 | 33,155 | 2 / 2 | 4,396,781 / 4,396,781 |

Point reads count indexed coin and historical-ID statement executions, including the final reread. The benchmark also records allocation calls, retained bytes, per-call peak incremental bytes, per-call transient bytes (peak live bytes minus live bytes at return), elapsed time and maximum call time. The adjacent workload reduces cumulative reads by about sixfold, but increases the largest single call's read count from 8,257 to 18,592. This matters when a future runtime uses the synchronous API. The strict alternation workload has no reuse opportunity; the wide fork exceeds the item budget and falls back before materialization. All workloads preserve the exact retained undo and arrival order of ordinary acceptance. The tracked retained byte counts are equal in both modes. The allocation instrumentation counts requested C++ allocation sizes, excluding allocator overhead, SQLite and cryptographic C allocations, and process RSS.

Raw measurements: [staged-fork-import-2026-12-03.csv](../benchmarks/staged-fork-import-2026-12-03.csv). To reproduce, configure with `-DCUPID_BENCHMARKS=ON` and run `staged_fork_bench` from the build directory. Timings are one local run; they do not establish a latency bound.

The staged-fork regression exercises signed payments across staged parent entries, a difficulty adjustment spanning more than the median-time window, contention from a second connection, invalid tails, interruptions of final coin and history rereads after all inserts, a failed second INSERT, checksum damage introduced during insertion, unexpected writes outside the overlay, and budget fallback. It also exercises COMMIT veto and failed WAL acknowledgement, reopening after both outcomes, and 629 reached ordinary C++ allocation failures before successful publication with allocation denied after acknowledgement. GCC Release and Clang ASan/UBSan with leak detection passed the staged suite and the existing branch, persistent-tip, storage, node, network and consensus suites. The staged suite reported 31,456 checks in the Clang run.

## Remaining work

The staged method is an opt-in storage API. Network synchronization still accepts one block at a time. A future caller needs bounded ownership of received bodies and explicit policy for failed or declined batches. It must preserve peer accounting, normal acceptance of valid prefixes after an invalid tail, known-body identity checks and fairness to other node operations. It must not hold the SQLite writer while waiting for a peer.

The independent reread covers the original selected keys used by this transaction's reconstructed overlay. It does not authenticate raw database files, force a physical disk read through SQLite's page cache, or revalidate the durable bodies and undo of every previously accepted block. The latter still follow the existing loaded-index and recovery checks. A repeated failure at an intermediate candidate does not have the same boundary as committing each block separately; the atomic batch either commits all candidates or none.

With a fixed batch limit, repeated reconstruction still grows quadratically in the length of a competing segment. Large forks can fall back, and strict alternation gains nothing. Eliminating that cost without skipping independent durable checks requires a different authoritative representation of branch state. This work does not close #54 and does not make draft PR #74 suitable for merging.
