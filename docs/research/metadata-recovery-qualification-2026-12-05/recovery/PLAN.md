# Local branch recovery diagnostic

Plan frozen before workload execution, December 5, 2026 (America/New_York).

Use the existing GCC Debug candidate binaries from
`${BUILD_DIR}/` after the build
worker reports that full CTest is finished. Do not build, change production
source, or contact a public peer. All nodes use explicit regtest and loopback.

## Workload

- Generate separate 256- and 1,024-block coinbase-only histories. The histories
  grow UTXO and transaction-ID state; they do not measure signature-heavy repair.
- Retain every 32nd historical branch tree and the most recent 32 heights.
  The three repair parents are H-65, H-129 and H-193. Each has a retained
  ancestor 31 blocks earlier. Their lineages do not overlap.
- At each size, perform two prune/start/live-repair/stop/reopen cycles. In each
  cycle, offer three new losing side blocks from the omitted parents. A local
  archival peer supplies missing historical bodies through the production
  recovery scheduler. There are twelve planned live repairs across both sizes.
- Run authenticated `rpc-info` probes every 50 ms and ordinary peer greeting /
  empty header-page probes every 100 ms after readiness. These measure complete
  requests, including local CLI launch cost for RPC. Probe intervals are delays
  after completion, not a promise of fixed-rate arrivals during a pause.
- Sample receiver RSS/high-water RSS, process I/O, named database/WAL bytes,
  and open unlinked temporary-file bytes every 100 ms. Preserve raw samples.
- Record body/tree omission counts before and after repair, exact side-block
  acceptance, selected tip, restart results, and final full restoration/reindex.
  The final complete archive must match the independently populated reference
  archive byte for byte.

## Diagnostic acceptance criteria

These are local Debug regression targets chosen before measurement. They are
not consensus rules, protocol requirements, production SLOs, or evidence that
long-duration or independently operated trials have completed.

- Every post-ready RPC and header-page probe succeeds within 2.0 seconds.
  Each probe has a five-second hard timeout; any timeout is retained as a
  failure, never removed by a successful later request.
- Each live repair cycle completes within 120 seconds and each receiver exits
  cleanly within ten seconds after SIGTERM.
- Receiver peak RSS is at most 512 MiB. At a fixed history size, the second
  cycle's peak RSS is at most 32 MiB above the first cycle's peak.
- Exact accepted bodies, selected tip, replayed commitments, clean reopen,
  full reindex and final reference archive agreement are mandatory.
- The whole diagnostic is bounded to twenty minutes. A setup/command failure
  or this bound prevents a complete result; it is not silently retried.

Record disk and temporary storage as observations, without inventing a
production disk budget. Read all results in the context of measured host load,
the GCC Debug build, WSL storage, warm/uncontrolled filesystem caches, and this
small, coinbase-only workload. The retained 3,200-record signed deep-fork
rehearsal provides separate correctness evidence; this diagnostic does not
replace it or claim new independent cryptographic validation.

## Existing mechanisms reused

`tests/history_archive_cli_tests.py` supplies the supported migration, pruning,
archive recovery and inbound-block offer sequence. `src/network_wire.hpp` and
`src/network_wire.cpp` specify the greeting, locator and frame encodings.
The harness does not edit SQLite to fabricate omissions. SQLite access is
read-only observation; supported CLI operations perform every state change.

The read-only review identified synchronous branch repair before the runtime
poll and a full retained-ancestor tree walk. This diagnostic tests whether that
documented work produces an unacceptable pause under the stated local targets.
If a gate fails, preserve the original threshold and evidence. Any production
repair design follows separately.
