# Focused winning-recovery profile

Prepared for review on December 5, 2026 (America/New_York). This plan does not
authorize execution. The parent agent and independent reviewer must accept the
frozen driver, input manifest, instrumented binary and instrumentation diff
before one bounded run starts. The sustained Release run must finish first.

The sustained attested Release qualification retained two responses above its
fixed two-second diagnostic threshold during initial winning recovery. This
profile will locate time spent in that recovery and final winning acceptance.
It does not replace the failed qualification or establish a production service
promise. Instrumentation can perturb timings.

## Inputs and implementation

Use the completed Release run's immutable `prefix-old-selected-3000` snapshot
and `before-cycle-1.archive`. Read the closed evidence result and command logs
to bind their identities. `prepare_profile_inputs.py` writes a new
`input-manifest.json` with file sizes/SHA-256, archive commitment, original
result/control hashes and expected counts, tips and recovered-body identities.
It reads stopped SQLite state with immutable/read-only access after rejecting
any nonempty WAL. Original inputs are never changed.

The focused driver imports helpers from the original frozen Release harness
only after verifying SHA-256
`e8929338745afbaf1963b0f85a3e9ddfd5a3370b06886ec5c23a31896dd4f667`.
It does not call the original preparation, signing, mining, growth, side-block
or final reindex functions. The helper source is retained with the evidence.

Use an explicitly supplied, hash-checked instrumented core built from
`4d3ed9ecc194ddd6a1c82a69c311ee5115038c70`, plus the original attested archive
helper (SHA-256
`c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69`).
The frozen execution specification must record compiler/build settings and the
instrumentation diff/hash. This profile is not the attested shipping binary.
Instrumentation records go to retained stderr without changing protocol output.
Only the receiver inherits `CUPID_REORG_PROFILE_HEIGHT=3001`; probes, provider
and CLI preparation run without that selector. Require exactly one terminal
receiver summary, no lost records or recorder errors, sequential records and
exclusive wall/CPU phase sums equal to each operation envelope. Require the
exact committed winner, 510 disconnected blocks, 510 existing connected blocks
and 511 connected blocks including the candidate. Inclusive phase and replay
attribution times overlap and must not be added as extra cost.
Require acknowledged commits for returned repairs and the intended winner
phase rows, including scratch reconstruction, parent-key checking, primary
apply/commit and policy/publication work. Require positive observed omitted-undo
replay counts without assuming their count or share of the runtime.
All node commands use regtest and loopback endpoints. All writes go to a fresh
WSL data directory and this new evidence directory.

## Reconstruction and measured interval

1. Copy the hash-bound old selected snapshot to a new receiver. Verify it has
   exactly 3,000 accepted records and the original selected tip at height 3,000.
   Restore the complete 3,511-record archive to a fresh provider through the
   supported archive CLI with its expected commitment; migrate the provider
   through the same four supported schema transitions.
2. Briefly serve the provider and run ordinary receiver synchronization with
   `--stage-losing-forks --max-blocks 200 --max-bytes 134217728
   --max-time-ms 120000`. Require `block_limit`, exactly 200 additions,
   unchanged selected tip/height, and exactly the original 3,200 records after
   the receiver migrations. The sync implementation commits completed staged
   bodies when its block allowance ends. No accepted table is truncated or
   edited. Require exact equality of the reconstructed first 3,200 archive
   identities/metadata/roots with the full provider.
3. Retain the receiver restart anchor. Use the same supported stopped commands
   to keep 300 recent heights and every 128th historical tree. Require cutoff
   2,700, exactly 2,900 omitted bodies and 2,877 omitted trees, and the original
   receiver's pre-recovery counts and anchor.
4. Start the receiver with the original indexed metadata/disk state/restart
   anchor/omission flags and the configured provider endpoint still closed.
   Start the original RPC, ordinary peer and resource monitors. Require three
   seconds of baseline coverage, then mark initial winning recovery and start
   the provider at the reserved endpoint.
5. Let normal sync and recovery fetch the missing known bodies and accept the
   winning fork. Require height 3,001, exactly 3,511 accepted records and the
   original winning tip. Require the exact original restored-body IDs, hashes
   and sizes: 468 recovered bodies, including 30 blocks with signed payments.
   Compare accepted rows, headers, roots, selected coins/history, exact retained
   bodies and materialized undo with the complete provider before any stop or
   maintenance. Keep profiler records for the final winner separately from
   earlier body/tree recovery.
6. Record three seconds of steady observations and three seconds of final idle
   coverage. Stop and join monitors before shutting down both services. Reopen
   the receiver with the same flags and require unchanged tip/count. Only after
   the live equality and reopen checks may the supported authenticated tree
   collector verify reachable trees and compare retained node bytes. No offline
   body repair, reindex, mining, wallet creation or payment occurs.

The profile ends there. It does not run the sustained windows or later cold
repairs. Its input and recovery shape are explicitly bound to the retained
Release run, rather than newly generated keys or blocks.

## Fixed diagnostic limits and evidence

- Whole execution, cleanup and evidence copying: 900 monotonic seconds, enforced
  by an independent fresh-process-group supervisor; timeout is a failure.
  The supervisor allows up to ten additional seconds for termination before
  SIGKILL, solely for cleanup.
- Preparation: 300 seconds. Complete initial recovery, including provider startup,
  body identity checks and live-state comparisons: 300 seconds. Every successful
  operation must finish before its deadline.
- Preserve the original two-second completed RPC/peer diagnostic threshold and
  five-second complete exchange timeout. Preserve every failed or late response;
  an operationally completed profile may still fail the response-time criterion.
- Preserve the strict receiver/provider resource sampler and command exit-race
  handling. Any observed RSS or high-water value above 512 MiB fails. Abort at
  more than 4 GiB of disposable files. Require baseline/recovery/steady/final
  monitoring coverage and source resource observations.
- Each service must stop cleanly within ten seconds. Monitor errors, missing
  coverage, unexpected process exit, failed commands, wrong input identities or
  state mismatch fail; there is no automatic retry.
- Retain paired UTC/monotonic records, pure request and validation times,
  the absolute harness monotonic origin for alignment with recorder timestamps,
  raw profiler stderr, all command outcomes, original/helper/control identities,
  restored-body proofs, live and reopened state, and both inner/supervisor
  outcomes. Distinguish profiler attribution from response-time observation.
- Retain the complete fresh disposable data for follow-up diagnosis. Export only
  evidence, not private wallet directories from the source run. Original run
  artifacts and reports remain unchanged.

The full provider uses the same implementation, so equality is a controlled
state comparison rather than an independent consensus implementation. Host
scheduling and filesystem caches remain uncontrolled. A proposed production fix
must follow from the profile's concrete findings and receive its own validation.
