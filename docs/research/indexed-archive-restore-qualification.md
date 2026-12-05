# Indexed archive restore qualification — 2026-12-05

Measured the resident `restore` and authenticated, disk-selected `restore-disk`
paths on source revision `3824bae70773755ea94f1da911818e9e34f574fc` (PR #207
merged). The benchmark uses a GCC 13.3 Release build on x86-64 WSL2, with
OpenSSL 3.5.10 and SQLite 3.54.1. Other builds and tests ran on the same host;
these timings are observations, not isolated throughput measurements.

## Method and evidence

`contrib/measure-history-archive.py BUILD --blocks 100 1000 3000 --disk-restore
--restore-pairs 3` produces one disposable standard-regtest history and a
source-bound archive per size, then runs three matched restore pairs in fresh
directories, alternating the order. Every restoration is separately reopened
and verified. The checker streams the common logical tables in canonical order:
blocks (arrival, identifier, body, body hash, work, undo and state hash), coins,
transaction identifiers and selected tip. It checks row counts and SHA-256
digests against the resident restoration, archive reports and verified chain
reports, the legacy log size, and the intended v2/v3 schema versions. The
logical-table comparison is additional test evidence, not an authentication
mechanism. The node's ordinary independent verification remains mandatory.

All 18 restorations and subsequent verifications succeeded. Each pair matched
the same archive commitment and all four logical-table digests. Raw observations,
binary/source hashes, commitments, sizes, and commands' reports are retained in
[`history-archive-restore-2026-12-05.json`](../benchmarks/history-archive-restore-2026-12-05.json).

## Observations

Median of three samples per mode; restore wall time excludes the separate
verification process. Peak RSS is GNU time's per-process maximum, in KiB.
SQLite file sizes exclude sidecar files. OS caches were not evicted.

| Blocks | Resident restore (s) | Indexed restore (s) | Resident RSS (KiB) | Indexed RSS (KiB) | Resident DB (bytes) | Indexed DB (bytes) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 100 | 0.234 | 0.335 | 10,420 | 11,868 | 147,456 | 491,520 |
| 1,000 | 2.033 | 7.100 | 13,892 | 21,528 | 2,781,184 | 9,289,728 |
| 3,000 | 3.977 | 21.198 | 21,404 | 22,008 | 8,658,944 | 31,649,792 |

The 3,000-block fixture contains 3,725 transaction identifiers and UTXOs and
4,694,350 bytes of block bodies. Between 1,000 and 3,000 blocks the median
indexed restore RSS increases by 480 KiB versus 7,512 KiB for the resident
path. It nevertheless has higher absolute RSS at every measured size and takes
more time, with greater on-disk space for the authenticated index. This is
consistent with moving growth out of resident maps at the cost of database
work, but it is not proof of constant memory, nor a startup-speed improvement.
Larger payment-heavy histories, deep forks, cold-cache trials, and independently
reproduced measurements remain necessary for production qualification.
