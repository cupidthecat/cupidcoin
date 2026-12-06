# Corrected shipping Release recovery qualification

Prepared controls only. The eventual main merge, signed Linux x86_64 package,
extracted executables and reviewed controls are not bound yet. No corrected
shipping sustained trial has started.

The funded historical Release run completed its workload but failed its frozen
two-second probe gate. Its candidate was
4d3ed9ecc194ddd6a1c82a69c311ee5115038c70. Its controls, package identity,
failed result and supervisor result remain unchanged and are identified in
BASELINE-CONTROLS.json. Earlier failed Debug attempts remain separate.

## Required identity binding and execution review

Use the eventual main merge that contains the reviewed durable undo-retention
change. The unmerged development PR head is not a substitute for that source
identity. Before execution, bind the exact signed package and its two extracted
regular executable members, complete package BUILD-INFO, retained attestation
bundle and successful saved-bundle verification receipt in execution-spec.json.
The receipt must identify that exact filename and digest, the packaging
workflow, refs/heads/main, the full source revision, and hosted runners.

The example spec is deliberately incomplete and cannot launch a process.
The real spec may be written only after its package and control identities have
been independently reviewed and the root agent has authorized the one run.
Both the supervisor and harness check the frozen spec and artifact hashes.
Their spec digests must agree. The helper binds an existing verification
receipt; it does not replace cryptographic attestation verification.

The supervisor's 2,700-second clock starts before its local input checks. The
harness retains its own preparation and whole-run clocks. Identity checks
precede any package executable, including the version query. Input verification
does not create a second node or a competing workload.

The harness makes a fresh disposable directory below the explicitly bound
scratch parent. It generates new wallets and signed history through the
unchanged preparation function. No focused-profile snapshot, historical wallet,
or copied historical database is an input. Generated block and transaction
identities are measured outputs; they must not be forced to match an older run.
All node invocations remain explicit regtest and every peer remains loopback.

## Retained undo and comparison contract

The only harness changes from the historical funded Release controls are
startup identity binding, provenance fields and the fresh directory prefix.
Every other function and class, including compare_live, prepare_cutoff,
cold_repair, probes, sampling and all workload/deadline logic, is byte-identical.
The retained count, digest and canonical-byte equality already produced by
compare_live are sufficient for the live gate. Any further undo byte totals or
omission counts must be derived from stopped evidence after the trial.

Existing cutoff preparation restores the parents needed to authenticate
retained undo, then history pruning runs before tree pruning. Its actual
archive restoration reports, including optional restored_undos and
restored_undo_bytes fields, are retained. Their counts may differ after the
production fix. No old prerequisite count or result hash is a pass criterion.
Previously retained undo may be omitted again by the next history prune.

The active payer remains A, the recipient B, and mining rewards B. The sixty
payments and fees need 6,000,060,000 atoms. Fresh setup and signed confirmations
remain unchanged from the already funded Release fixture. The earlier Debug
payment-direction defect and its independent funding diagnosis are preserved
in the historical record; they are not reintroduced here.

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
   Each window schedules twenty batches at 15-second intervals. A batch uses
   wallet A to send one signed payment of 1 coin plus a 0.00001-coin fee to B
   through the complete reference, mines 64 blocks through the existing mining
   worker with rewards still paid to B, and requires the receiver to converge. This grows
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

## Interpretation and publication

RPC probe duration includes the CLI request and validation against the
reference's selected ancestry. It is not a pure server RPC latency. The peer
header-page check is within the peer request; its separately recorded
post-request interval is bookkeeping. Independently sampled intervals need not
sum exactly at sub-microsecond precision.

Cold parent means intentionally omitted persisted state. It does not mean a
cold operating-system cache. Cache state and host scheduling remain
uncontrolled. Each completed result needs both inner and outer outcomes,
original control/package identities, all failures, process cleanup evidence,
and the monotonic durations and UTC spans without an assumed clock cause.

A later corrected result extends the historical report as a separate shipping
configuration. Preserve the failed baseline, the diagnostic instrumentation
result and its clock caveats. Phase attribution from an instrumented binary
does not qualify a shipping package. Compare workload shape and actual
measurements, while recording new history identities and exact build/toolchain
provenance. Do not claim an identical byte-for-byte fixture or an
optimization-only speedup.

This remains one finite local regtest workload using the same implementation
for receiver and separately populated reference. It does not establish an
independent audit, independent rebuild, independent operators, WAN or cold-disk
behavior, long-term reliability or production resource promises. The owner's
deferral of independent-operator trials does not satisfy independent review or
rebuild gates. No preview publication, deployment, genesis, mainnet activation,
mining or payment is authorized by this plan.
