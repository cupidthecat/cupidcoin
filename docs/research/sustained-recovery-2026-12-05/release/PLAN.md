# Attested Release recovery qualification

Frozen before execution on December 5, 2026 (America/New_York).

This is the first run of a separately specified Release configuration. It
preserves both earlier Debug attempts and their failed outcomes. Execution
requires the reviewer's acceptance of these frozen controls and the root
agent's launch authorization. No concurrent workload, production edit, network
activation or mainnet operation is part of this run.

## Build identity and isolation

Use only the two checked executable members extracted from the retained signed
candidate archive into
`${RELEASE_BINARY_DIR}`.
The archive source revision is
`4d3ed9ecc194ddd6a1c82a69c311ee5115038c70`; its implementation is unchanged from
the earlier Debug source `3cf29bc06e1158c141eae8ae3cc827ce6578c298`.

| Artifact | SHA-256 |
| --- | --- |
| Candidate Linux x86_64 archive | `5049e65b4f23f24bd86895b7e19b1df07f9a74de7212de5f26faf6d9d09773cb` |
| `cupidcoin` | `ea1ae705cfb3677d851359844f21e2f3e2fdd4673c61ccd5b80879832c1e8924` |
| `cupidcoin-history` | `c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69` |
| Retained package identity JSON | `8c3d60e1db0fac72b08122c54ac203386edeee78b3fc22367939a250cb4dabf8` |

`release-package-identity.json` retains the full archive path, exact extracted
paths, package BUILD-INFO, dependency identities and the existing signed-bundle
verification reference. BUILD-INFO identifies GCC 11.4.0 on Ubuntu 22.04.
The attested packaging workflow uses `contrib/check-node-rebuild.py`, whose
line 88 sets `CMAKE_BUILD_TYPE=Release`. No source rebuild is performed and no
build cache is synthesized. The executed binary hashes are checked again by
the harness.

The earlier Debug binary used GCC 13; this Release package used GCC 11.4.
These are separate compiler/build configurations, not a controlled isolation
of optimization. The later active-payment fixture also differs as described
below. A timing difference cannot be attributed solely to optimization, and
these runs do not support a general speedup ratio.

All node commands still use explicit regtest and loopback. Fresh data and
disposable wallets live in a new WSL directory. No public peer, existing wallet
or existing service is used. Exported evidence excludes private wallet files.

## Disclosed fixture correction

Debug attempt 2 preserved two responsiveness misses during initial winning
recovery, then stopped when wallet B could not fund its 34th active payment.
Its total balance was 15,977,337 atoms against a 100,001,000-atom request.
The independent stopped-state ledger is in
`../attempt-2/funding-review-independent.json`, SHA-256
`a3abdfe397026bd28360c190080c9858bc1bcdf8aa55f04069979122d5a0712b`.

The only fixture change is the active payment direction: wallet A pays B,
replacing B paying A. A has 1,491,684,021,013 mature atoms at the initial winning
tip, while all sixty payments and fees require 6,000,060,000 atoms. Its two
largest mature outputs already cover that complete budget. Payment change
returns to A and every payment must confirm before the next preparation.

Setup transfers, initial winning-recovery preparation, mining reward owner B,
payment amounts and fees, transaction counts, block counts, cutoffs, repairs,
probes, state checks and every time/resource limit are unchanged. This is a
revised overall fixture, not an identical replay of the Debug run. Active
payment input selection can differ with the payer. Each run also generates
fresh disposable keys and block identities. The initial recovery shape and
preparation remain comparable, but a Debug latency miss alone does not establish
a Release-client defect or justify a production change.

The corrected sampler logic from Debug attempt 2 is retained unchanged. Its
frozen controls were harness
`f1edbb33ac41c8f5c7fae9e9ac7abd16b3654676c71513e76c694a84728f6eaf`,
supervisor
`d403b11ed1689776079cd49bf30cb0257fb81d7bc9cfc1fa18eb41868875d68e`,
and plan
`17d7d8ee381fdcde1c50554c68a150a1561d673f56293e0c0fa176af35898f85`.

The historical 3,200-record rehearsal's temporary script was unavailable.
This diagnostic uses current supported CLI/RPC/peer operations and its own
retained evidence.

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

## Reused implementation and scope

The shape follows `docs/research/branch-state-retention.md` and
`docs/research/archived-branch-recovery.md`. Fixture generation follows
`benchmarks/history_archive_fixture.cpp` and its
`contrib/measure-history-archive.py` caller. Supported command and wire
sequences come from `tests/history_archive_cli_tests.py`,
`tests/local_rpc_cli_tests.py`, `tests/mining_worker_cli_tests.py` and
`src/network_wire.*`. The setup payment cadence differs from the historical
benchmark and is stated above.

This measures the attested Linux x86_64 Release package under a growing, signed
regtest workload. It does not establish long-term reliability, independent consensus
agreement, external security review, cold-disk performance, WAN performance,
independent operators or a production memory/latency guarantee. The full
reference is independently populated but uses the same implementation.
Any production design change follows separately from observed failures.
