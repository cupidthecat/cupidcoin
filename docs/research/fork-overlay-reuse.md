# Bounded competing-branch reuse

Experiment, December 2, 2026. Base: `9c3cf5ed78ea5d6a646cd725f4d5e0a9abd4ac8a` (the checksum PR merge). This is a storage optimization proposal, not a consensus change or a production readiness finding. Tracking: [#54](https://github.com/cupidthecat/cupidcoin/issues/54).

## Design

Retain one owned overlay for an immediately adjacent losing or equal-work branch. Bind it to the selected tip, parent, chain identity, arrival count and SQLite connection change counters. Drop it on an incompatible branch, direct extension, failed publication or excessive retained state. The retention limit of 4,096 items counts map entries and path-vector capacity; it is not a process memory limit. A candidate that would change the selected tip always reconstructs and validates its complete branch using the existing durable path. Cached keys used by a later candidate are checked against the selected SQL coin view again.

SQLite's [data_version](https://sqlite.org/pragma.html#pragma_data_version) is a connection-local indicator of commits by other connections. [total_changes64](https://sqlite.org/c3ref/total_changes.html) counts row changes made by the same connection, including changes subsequently rolled back. Read the counters within the write transaction and retain the overlay only after the expected single losing-block insertion commits. Bitcoin Core's [coin view cache](https://github.com/bitcoin/bitcoin/blob/master/src/coins.h) is a useful reference for separating owned changes from the underlying coin view; it does not establish the correctness of this different persistence scheme.

## Measurements

The focused branch fixture produced these SQL point-read counts for a sequence of adjacent losing/tied blocks. Results were identical with 8 or 1,024 unrelated outputs.

| Fork depth | Baseline coins | Experiment coins | Baseline history | Experiment history |
| ---: | ---: | ---: | ---: | ---: |
| 8 | 100 | 24 | 108 | 32 |
| 32 | 1,552 | 96 | 1,584 | 128 |

The larger retention fixture observed 2,816 coin reads on a cold import, 256 on the next adjacent import and 3,072 after reopening. It confirmed uncached reconstruction when the retention cap was exceeded.

The `fork_overlay_bench` executable runs two independent fixtures with a 20-block active branch and 128 outputs per competing block. Adjacent imports extend one competing branch; churn alternates between two competing branches. Both finish with a winning block. Trace counts cover point reads of coins and transaction history. Allocation counts and peak live bytes cover tracked C++ allocations, including other live fixture state, but exclude SQLite and provider C allocations, allocator overhead and RSS.

| Workload | Build | Coin reads | History reads | Allocation calls | Peak live bytes |
| --- | --- | ---: | ---: | ---: | ---: |
| Adjacent | Baseline | 83,202 | 673 | 605,590 | 3,149,633 |
| Adjacent | Experiment | 48,002 | 398 | 358,595 | 3,191,281 |
| Churn | Baseline | 161,282 | 1,303 | 1,123,852 | 3,590,747 |
| Churn | Experiment | 164,098 | 1,325 | 1,132,333 | 3,632,395 |

Raw data: [baseline](../benchmarks/fork-overlay-baseline-2026-12-02.csv), [experiment](../benchmarks/fork-overlay-revised-2026-12-02.csv). To reproduce, enable `CUPID_BENCHMARKS` in a GCC Release build and run `fork_overlay_bench`. For the baseline, compile the same benchmark source against the PR #73 code and headers (`a2e688e`, the code merged into the base above) with the same allocation instrumentation and dependencies. These runs used OpenSSL 3.5.10 and SQLite 3.54.1 under WSL. The measurements count operations and requested bytes, not elapsed-time speedups.

## Validation and limitations

The initial experiment passed all 33 configured CTest entries with GCC Release and Clang Debug with ASan, UBSan and leak detection. The focused GCC branch test passed 62,030 checks, including 820 Node precommit allocation-failure cases. The baseline failed the new adjacent-read bound. Other fixtures cover persisted coin and history changes, checksum failures and retry, rollback, replacement of the chain object, policy failure, signed spends on sibling branches, winning reorganizations, reopening and retention fallback. The local configurations did not enable the optional independent ML-DSA oracle or fuzz targets.

Additional warm losing-block regressions keep the parent overlay in the same live Node before injecting failures. They interrupt requested cached coin and transaction-history SQL reads without changing either SQLite counter, veto COMMIT, fail acknowledgement after the WAL commit, and sweep 398 reached precommit allocation failures. Each case checks exact live and durable state, transaction cleanup and retry or reopen. The successful allocation sweep also denies allocation after acknowledged losing commit and verifies complete publication. Both rebuilt full branch suites passed: GCC Release in 13.90 seconds and Clang Debug ASan/UBSan with leak detection in 38.57 seconds. The focused Clang `branch_tests --warm-fork` run passed 18,568 checks. These tests do not cover allocation failure exactly at the retention cap, establish untouched-prefix integrity parity, or bound aggregate fallback reconstruction.

The result is not sufficient to close #54. Churn has no benefit in this single-entry design, and the uncached fallback still has quadratic total reconstruction work on long competing branches. A cached prefix key not touched by the next candidate is not read again: the SQLite counters do not authenticate the database or detect all physical damage and read failures. Same-connection schema changes through an unsupported raw database handle may also escape the row-change counter. Counter wrap and raw file replacement are not covered by these tests. Full reconstruction on a winning fork remains mandatory, but it does not make the earlier losing-block checks identical to baseline behavior. Compare a bounded same-transaction batch design or other independently validated representation before accepting this trade-off. Keep the experiment out of the main implementation until the integrity and worst-case work questions are resolved.
