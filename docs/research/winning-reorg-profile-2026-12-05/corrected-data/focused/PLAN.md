# Corrected-source winning-recovery profile

Prepared on December 5, 2026 (America/New_York). These controls are for review.
They do not authorize a build or node execution. Freeze the completed build,
production diff, diagnostic instrumentation and execution specification before
the parent and reviewer authorize one supervised run.

The original focused profile completed its state checks and failed the fixed
two-second response criterion. Its results, raw records, specification and
inputs remain unchanged. This separately named profile tests the proposed
retention of authenticated canonical undo during existing bounded branch
recovery. No performance improvement is assumed.

## Source and build identity

Use base `f1a4983f96113b57d0b82e8432c7c398ff03e9cf`, the frozen production
diff from `build/fix-winning-reorg`, and separately rebound diagnostic
instrumentation. The proposed change retains canonical undo only after the
existing full block validation, accepted undo commitment and resulting root
checks. Newly retained undo has a 256 KiB byte budget per repair. This driver
does not alter production code.

Match the failed focused profile's compiler, dependencies, build options and
recorder implementation. Its execution specification is SHA-256
`c4f168374bc328533fced2125f2a5fd19bd5406ee3023babf2f03c7e69cb8f03`.
The baseline used GCC 13.3.0, CMake 3.28.3, Ninja 1.11.1, Release
`-O3 -DNDEBUG`, and the recorded local OpenSSL and SQLite archives. Freeze
the complete source manifest, production and instrumentation diffs, build
commands, logs, tool and dependency identities, and resulting binary hash.
Build provenance must establish the intended production delta and matching
diagnostic configuration.

The archive helper remains the attested binary with SHA-256
`c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69`.
The driver imports the unchanged Release helper only after checking SHA-256
`e8929338745afbaf1963b0f85a3e9ddfd5a3370b06886ec5c23a31896dd4f667`.
Its service, probe, watchdog, body/state comparison and tree comparison
functions remain unchanged. This is an instrumented diagnostic build. The
attested shipping binary used GCC 11.4 and different dependency archives.

## Immutable inputs and exact storage expectation

The original `input-manifest.json` is copied byte for byte, SHA-256
`fd3d303c98fa35b69201bf544d9b0ab54be38740aae840ec89f05d0b34b914b1`.
It binds the completed Release run's `prefix-old-selected-3000` snapshot,
`before-cycle-1.archive`, archive commitment, original control/results,
tips, body identities and state proofs. All source snapshots remain unchanged.

`prepare_corrected_profile_inputs.py` reads the stopped baseline databases
with SQLite immutable/read-only access after rejecting any nonempty WAL. It
binds the existing lineage analysis and produces `storage-expectations.json`,
SHA-256 `e439b3aabdf8fe90319b942402b263243e5a3b639db9614ca140fed1728b6423`.
This is an expectation computed before the new run.

The baseline recorder captured six successful repair targets, optional replay
hints, block/root/validation counts and commit acknowledgements. Their 463
distinct block identities were derived from canonical parent headers and the
fixed pruning policy; the entire derived final omission set equals the actual
stopped baseline database. The recorder did not record individual replayed
block IDs. These are derived identities, not a separate per-block trace.

| Baseline repair | Derived range | Blocks | Canonical undo bytes |
| --- | --- | ---: | ---: |
| 2 | Competing branch, 2689 through 2690 | 2 | 366 |
| 17 | Old selected branch, 2689 through 2699 | 11 | 2,418 |
| 19 | Old selected branch, 2561 through 2687 | 127 | 26,481 |
| 25 | Common history, 2433 through 2490, then old selected branch, 2491 through 2559 | 127 | 26,481 |
| 27 | Competing branch, 2491 through 2559 | 69 | 14,652 |
| 29 | Competing branch, 2561 through 2687 | 127 | 26,481 |

Every complete repair payload fits the 262,144-byte retention budget. The
frozen expectation adds exactly those 463 undo records to the baseline's 611,
for 1,074 retained records. Their ordered arrival/undo digest must be
`3ffb185b1172937a695c237800f7f10ee7653c140a2bb37bd318920e52cc32fb`.
The added canonical payload is 96,879 bytes, replacing 27,780 bytes of omission
markers. These are BLOB payload sizes, not a prediction of SQLite file growth,
memory use or elapsed time.

The existing `compare_live` function still compares every retained canonical
undo byte with the full reference. The driver preserves exact equality of the
other seven original proof dictionaries: accepted records, metadata, branch
roots, selected coins, selected history, selected tip and retained bodies.
Only the separately declared retained-undo count/digest changes. If repair
scheduling changes the retained subset, retain that as a failed storage
expectation; do not substitute a new expected digest from the observed run.

## Reconstruction and measured interval

1. Copy the original hash-bound old selected snapshot into a fresh receiver.
   Require exactly 3,000 accepted records, height 3,000 and the original tip.
   Restore the complete 3,511-record archive to a new provider with its expected
   commitment and the same supported schema migrations.
2. Serve the provider briefly and synchronize with
   `--stage-losing-forks --max-blocks 200 --max-bytes 134217728
   --max-time-ms 120000`. Require the block limit stop, exactly 200 additions
   and the unchanged selected tip. After receiver migrations, require all
   3,200 accepted identities, headers and roots to equal the original archive
   prefix. Do not edit or truncate accepted tables.
3. Use the same stopped history and branch pruning commands: retain 300 recent
   heights and every 128th historical tree. Require the original anchor,
   cutoff 2,700, 2,900 omitted bodies, 2,877 omitted trees, and every original
   pre-recovery count.
4. Start the receiver with the original indexed metadata, disk selected state,
   restart anchor and omission flags while the reserved provider endpoint is
   closed. Start the original monitors and require three seconds of baseline
   coverage. Mark initial winning recovery before starting the provider.
5. Let ordinary sync fetch missing bodies and accept the winning fork. Require
   the original winning tip at height 3,001 and all 3,511 accepted records.
   Require exactly the original 468 recovered body identities, hashes and sizes,
   including 30 blocks with signed payments. Run every live reference comparison
   before stopping services or maintenance, including the frozen storage
   expectation above.
6. Record three seconds of steady observations and three seconds of final idle
   coverage. Stop and join every monitor, then stop services cleanly. Reopen
   the receiver with the same flags and require unchanged tip/count. Only after
   live equality and reopen may the supported authenticated tree collector
   verify reachable trees and compare retained node bytes.

Every node command uses regtest and loopback endpoints. Writes go only to a
new disposable WSL directory and this separate evidence directory. No mining,
wallet creation, payment, offline body repair or reindex occurs. This profile
ends after the initial recovery and tree comparison; it does not claim the
sustained workload has passed.

## Recorder and fixed diagnostic limits

Only the receiver inherits `CUPID_REORG_PROFILE_HEIGHT=3001`. Provider, CLI
preparation and probes retain the ordinary environment. Require one terminal
recorder summary, no dropped records or recorder errors, sequential records,
and exact exclusive wall/CPU partitions of every operation envelope. Require
the exact committed winner, 510 disconnects, 510 existing connects and 511
connects including the candidate. Returned nonempty repairs require commit
acknowledgement. Preserve the required winner phase rows and positive actual
omitted-undo replay counters. Do not assume an improved counter or timing value.

- Whole execution, cleanup and evidence copying: 900 monotonic seconds under a
  fresh-process-group supervisor. It allows ten additional seconds only for
  termination before SIGKILL.
- Preparation: 300 seconds. Complete initial recovery, including provider
  startup, body checks and all live/storage comparisons: 300 seconds. Successful
  operations must complete before their deadlines.
- Completed RPC and ordinary-peer response threshold: two seconds. Complete
  exchange timeout: five seconds. Retain every late response even if state
  checks pass.
- Receiver and provider RSS and high-water limit: 512 MiB each. Disposable file
  limit: 4 GiB. Preserve strict sampler coverage, command exit-race handling
  and baseline/recovery/steady/final observation requirements.
- Services must stop cleanly within ten seconds. Input or recorder errors,
  failed commands, lost coverage, unexpected process exits, state mismatches
  and storage expectation mismatches remain failures.
- Require both inner and supervisor outcomes. Keep the first attempt and all
  failures. Do not retry automatically or adjust thresholds.

Retain the complete disposable data, original raw stderr and command streams,
control/build/input identities, state and storage proofs, paired UTC/monotonic
records, absolute monotonic origin, pure request and validation durations, and
both outcomes. The baseline had unexplained differences between UTC and
monotonic spans; some earlier recorder operations also showed thread CPU
greater than monotonic wall time. Keep both clocks without inferring a cause
or reporting CPU utilization. Inclusive phases and replay timings overlap and
must not be added to exclusive totals.

The full provider uses the same implementation. Host scheduling and filesystem
caches remain uncontrolled. A successful diagnostic would support this focused
change; release qualification still needs the appropriate subsequent validation.

