# Extended local recovery diagnostic

Frozen before execution on December 5, 2026 (America/New_York).

Attempt 2 preserves the workload and all diagnostic limits from attempt 1.
The first attempt stopped during preparation at 58.159 monotonic seconds when
its process sampler treated missing memory fields as proof that a live command
had lost metrics. The command exited successfully 0.000327 seconds later.
Its raw process state was not captured. A separate `/bin/true` reproduction on
the same Python runtime proved that the sampler can fail on a normally exited
child while another waiter owns Python's process-exit lock.

The correction retains transient-command sampling and every observed memory
limit violation. It records missing process status and requires confirmed exit
within a 0.1-second recheck; a child that remains running fails. No production
code changes. The prior failure remains in
`../cupid-extended-recovery-oosznp7h/result.json`, with its supervisory outcome in
`../supervision-result.json`. The controlled reproduction is
`../exit-sampling-diagnosis.json`. This separately numbered attempt requires a
new review before execution.

## Purpose and isolation

Measure service responsiveness and resource growth while a pruned node recovers
signed history, adopts a winning fork, and advances its retention cutoff.
Use the existing qualified GCC Debug binaries in
`${BUILD_DIR}`.
The implementation is commit `3cf29bc06e1158c141eae8ae3cc827ce6578c298`,
identical to the implementation in candidate
`4d3ed9ecc194ddd6a1c82a69c311ee5115038c70`.

Every node uses explicit regtest and loopback. Fresh data and disposable wallets
live in a newly created WSL directory. Do not use public peers, existing wallets,
mainnet, or existing node services. Do not rebuild or modify production code.
The earlier diagnostic and its evidence remain unchanged.

The historical 3,200-record rehearsal's temporary script was not located. This
test rebuilds its fork shape using the current supported CLI, authenticated
local RPC, mining worker, and peer protocol. Its new results stand on their own.

## Fixed workload

1. Build a signed common chain to height 2,490. Retain stopped snapshots at
   heights 2,175, 2,303 and 2,431. Mine a selected branch to height 3,000 and
   retain its stopped snapshot. Independently extend the common snapshot with
   a 200-block competing branch, then stage that losing branch into the full
   reference. Copy the 3,200-record result into the receiver.
2. Extend the competing branch by 311 blocks. Import it into the complete
   reference through normal synchronization. Its winner at height 3,001
   disconnects 510 blocks and connects 511. Initial preparation funds disposable
   regtest signing wallets; subsequent setup batches contain one real signed
   payment followed by up to 16 mined blocks. Record every submitted transaction
   and its confirmed status. No private wallet material goes in the exported
   evidence bundle.
3. Before each receiver cycle, retain a current complete archive and local
   restart anchor, then use supported stopped-node commands to omit bodies,
   undo and historical trees. Keep the most recent 300 heights and every 128th
   historical tree. These are fixture choices within the supported CLI limits.
   The first cutoff is 2,700.
4. Start the receiver with probes running before its configured archival
   endpoint starts listening. Require baseline probe and resource coverage,
   mark the initial recovery phase, then start the complete reference peer.
   The first cycle must fetch missing old bodies and adopt the winning fork
   through the production recovery scheduler. The harness does not copy bodies
   into the receiver or call an offline repair during this live interval.
5. After convergence, run three active windows of at least 300 seconds each.
   Each window schedules twenty batches at 15-second intervals. A batch submits
   one signed payment to the complete reference, mines 64 blocks through the
   existing mining worker, and requires the receiver to converge. This grows
   selected height by 1,280 per cycle: 3,001 to 4,281, 5,561 and 6,841.
6. In each window, offer three new losing children of intentionally omitted
   parents. The first two parents are common-chain heights 2,175 and 2,303.
   The third is common height 2,431 in cycle one, the original selected height
   3,000 in cycle two, and the saved selected height 4,281 in cycle three.
   Each child has a distinct regtest reward commitment. Retained ancestor
   heights for the third repair grow from 2,304 to 2,944 to 4,224. Generate
   those children from stopped snapshots, then offer the exact same bytes to
   the full reference and receiver. Require rejection while the parent is
   omitted, actual body restoration, retry acceptance, and unchanged selected
   tip for these losing offers.
7. Compare the receiver's live accepted records, root commitments, selected
   coins and transaction IDs, exact retained bodies and materialized undo with
   the separately populated full reference before stopping or repairing it.
   After clean stop, reopen and use the supported authenticated collector to
   check every promised tree; compare materialized node bytes with the full
   reference. Only then prepare the next cutoff. If a newly eligible undo
   record needs an omitted parent, record the required stopped
   `restore-branch` operation explicitly before advancing retention.
8. Preserve the same receiver across all three cycles. The second and third
   cutoffs must strictly increase, to 3,981 and 5,261. Save the reference snapshot
   at height 4,281 for the later cold-parent offer. After the final live checks,
   restore remaining omissions with full reindex, verify, and require identical
   complete archives and restart anchors. This final replay is an additional
   check; it cannot substitute for the earlier live comparisons.

## Probes and observations

Authenticated `rpc-info` probes run after a 50 ms completion delay. Validate
their returned tip and height against the reference's selected ancestry in a
pinned read snapshot. The old selected tip is allowed only during the initial
transition. Ordinary peer probes run after a 100 ms completion delay and
complete a greeting plus a genesis-locator request for the exact immutable
first sixteen common headers. A valid tip change must not manufacture a probe
failure. These are completed requests, not fixed-rate offered traffic.

Sample receiver RSS/high-water RSS, I/O, named directory bytes and open
unlinked temporary-file bytes every 100 ms. Retain raw phase-labelled samples,
paired monotonic/UTC event times, process exits, operation outputs and failures.
Record every restored known body ID, its canonical hash/size and whether its
block contains a non-coinbase transaction. The source is the only configured
peer and no archive repair runs during live intervals.

Report preparation time separately from active service windows. For each
cycle report initial/final accepted counts, selected heights, cutoff, tree
rows and authenticated reachable-node counts. Compare the same steady phases'
RSS, I/O and request latency as history grows. Record host load and sampling
gaps. Filesystem caches and host scheduling are uncontrolled.

## Diagnostic gates and abort bounds

These are fixed engineering diagnostics, not production service promises.

- Every post-ready RPC and peer probe must succeed within 2.0 seconds.
  Each complete request has a five-second hard timeout. Preserve every
  failure even if a later request succeeds.
- Monitoring exceptions, absent baseline/repair/final coverage, early receiver
  exit, wrong state, missing signed confirmations, missing body restoration,
  failed operations or incorrect cutoff movement fail the trial.
- Initial winning recovery has a 300-second bound. Each cold-parent repair
  has a 180-second bound. Each growth batch must converge within 60 seconds.
  Each active window lasts at least 300 and at most 450 seconds.
- Each service must exit cleanly within ten seconds after SIGTERM.
- Receiver and reference process RSS must remain below 512 MiB. Abort if the
  disposable tree exceeds 4 GiB. Disk and memory measurements remain explicit;
  a passing sample does not establish a production resource budget.
- Preparation is bounded to 900 seconds. Total execution, including final
  verification and evidence copying, is bounded to 2,700 seconds. Command
  timeouts and a watchdog stop the run on a reached bound.
- Execute through `supervise_extended_recovery.py`. Its independent deadline
  remains active through cleanup and evidence copying. It stops only the
  diagnostic's new process group at 2,700 seconds and allows up to ten seconds
  for cleanup before SIGKILL. Any timeout fails, regardless of an inner result.
- Do not automatically retry a failed full attempt, weaken a criterion, or replace a failure
  with a later success. Diagnose a failed attempt and retain its evidence.

## Reused implementation and scope

The shape follows `docs/research/branch-state-retention.md` and
`docs/research/archived-branch-recovery.md`. Fixture generation follows
`benchmarks/history_archive_fixture.cpp` and its
`contrib/measure-history-archive.py` caller. Supported command and wire
sequences come from `tests/history_archive_cli_tests.py`,
`tests/local_rpc_cli_tests.py`, `tests/mining_worker_cli_tests.py` and
`src/network_wire.*`. The setup payment cadence differs from the historical
benchmark and is stated above.

This measures one local Debug implementation under a growing, signed regtest
workload. It does not establish long-term reliability, independent consensus
agreement, external security review, cold-disk performance, WAN performance,
independent operators or a production memory/latency guarantee. The full
reference is independently populated but uses the same implementation.
Any production design change follows separately from observed failures.
