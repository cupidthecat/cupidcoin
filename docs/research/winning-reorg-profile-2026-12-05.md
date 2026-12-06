# Winning-fork recovery profile, December 5, 2026

The corrected focused profile **passed the unchanged two-second response
threshold and all state and cleanup checks**. Its instrumented winning
acceptance took 1.067269966 monotonic seconds, with 25 full omitted-undo
validations. The earlier focused baseline remains a failed result:
2.156341453 seconds and 2,050 such validations.

The change retains canonical undo that existing bounded tree recovery has
already fully validated. This pair used the same signed history, reconstruction
and diagnostic limits. The corrected run retained exactly the 463 additional
records predicted before execution; its other seven live state proofs were
unchanged.

These are two focused instrumented measurements. The ordinary corrected
shipping package passed a [separate sustained qualification](sustained-recovery-3e321eb98998-2026-12-05.md)
with fresh signed history, three 300-second windows and unchanged gates. The failed
historical shipping Release qualification remains recorded in
[the historical recovery report](https://github.com/cupidthecat/cupidcoin/blob/f1a4983f96113b57d0b82e8432c7c398ff03e9cf/docs/research/sustained-recovery-2026-12-05.md).

## Configuration and reconstruction

The baseline core was built from
4d3ed9ecc194ddd6a1c82a69c311ee5115038c70 with the retained diagnostic
[instrumentation patch](winning-reorg-profile-2026-12-05/data/build/instrumentation.patch). Its SHA-256 is
ef7fc1005b90539a4bce9d44d48b484dbaec11a34d82ad293d2fd8943b65c801.
The measured executable SHA-256 is
595e3711cb9aec5924722013e7f1a1078b7268df0428ef7a47ca3e34c0d4d61f.

This was GCC 13.3.0 Release with -O3 -DNDEBUG, CMake 3.28.3, Ninja 1.11.1,
static local OpenSSL/SQLite dependencies, Qt off and benchmarks enabled.
The host was x86-64 WSL2 Linux 5.15.153.1 with 20 visible logical CPUs.
Compiler, dependency, source and command identities are retained in the
[build record](winning-reorg-profile-2026-12-05/data/build/build-record.json) and
[execution specification](winning-reorg-profile-2026-12-05/data/focused/execution-spec.json).
The archive helper was the separately verified attested x86 executable with
SHA-256 c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69.

The profiled core is not the attested GCC 11.4 shipping binary. Compiler and
dependency differences, instrumentation, scheduling and filesystem caches
prevent an optimization-only comparison or a shipping latency claim.

The [frozen plan](winning-reorg-profile-2026-12-05/data/focused/PLAN.md) reused public regtest history from the
completed sustained trial. Preparation copied a hash-bound, stopped
3,000-record old-selected snapshot into a disposable receiver and restored a
3,511-record archive into a disposable provider. Ordinary bounded sync added
200 losing-side records while keeping the selected tip at height 3,000.
The receiver's accepted metadata and roots matched the provider's first 3,200
records before pruning.

History pruning kept 300 recent heights; tree pruning kept every 128th older
tree. At cutoff 2,700 the receiver had 2,900 omitted bodies/undo records and
2,877 omitted trees. The provider endpoint stayed closed until three seconds
of receiver baseline monitoring had completed. All endpoints were loopback.
No mining, wallet creation, payment, offline body repair or reindex occurred
in this focused run.

## Failed baseline and attribution

Initial recovery and live-state comparison completed in 51.309320887 monotonic
seconds. It retrieved 468 known bodies, including 30 signed-payment blocks,
and selected the expected height-3,001 winner with 3,511 accepted records.
Accepted records, headers, roots, selected coins/history and retained
body/undo bytes matched the complete provider before stopping either service.
Reopen and authenticated retained-tree checks also completed.

The recorder retained 30 of 30 operations with zero dropped records and zero
recorder errors. Sequence 30 was the committed winner: 510 disconnected
blocks, 510 already accepted connected blocks and the new winning candidate,
for 511 connected blocks in total.

| Winning-acceptance measurement | Recorded value |
| --- | ---: |
| Monotonic operation envelope | 2.156341453 s |
| Owner-thread CPU envelope | 2.146792900 s |
| Undo reads across five callers | 5,100 |
| Retained undo decodes | 3,050 |
| Omitted-undo full validations | 2,050 |
| Exclusive omitted validation | 0.947992758 s |
| Inclusive omitted replay | 1.037390118 s |
| Primary commit | 0.007502683 s |

Scratch reconstruction, parent-key checking, primary apply, selected-state
checking and owner-index preparation each performed 1,020 undo reads:
610 retained decodes and 410 omitted replays. Exclusive omitted validation
accounts for approximately 44% of this operation's recorded wall envelope.
Exclusive phase totals partition that envelope. Inclusive timings and
caller-attributed replay durations overlap their enclosing phases and must
not be added as extra time.

Two probes overlapped almost the entire winning acceptance and exceeded the
unchanged limit:

| Probe | Complete probe | Request portion | Recorded post-request interval |
| --- | ---: | ---: | ---: |
| Authenticated RPC info | 2.144866681 s | 2.144240824 s | 0.000626154 s |
| Ordinary header request | 2.150331473 s | 2.150330979 s | 0.000000854 s |

The RPC post-request interval includes validation against the provider's
selected ancestry; its complete duration is not pure RPC latency. The exact
header-page check occurs within the header request; its recorded post-request
interval is bookkeeping. Separate monotonic reads produce these fields, so
the columns need not sum exactly at sub-microsecond precision.
Across the run there were 1,027 RPC probes,
533 header probes and 600 resource samples. These two slow responses were
the only probe failures. All 451 command completions and three service stops
returned zero. Peak sampled receiver/provider high-water memory was
24,969,216 / 22,622,208 bytes.

The inner result is completed=true, passed=false. The independent supervisor
returned exit 1 with no timeout or leftover process group.
[Raw observations and phase evidence](winning-reorg-profile-2026-12-05/data/baseline-facts.json) preserve the
failed outcome; successful state checks do not turn it into a passing trial.

## Six recovered lineages

The recorder directly identifies each repair target, optional replay hint,
replayed-block/root/validation counts and commit acknowledgement. It did not
record every replayed block ID or the complete initial omission set.
The later [lineage analysis](winning-reorg-profile-2026-12-05/data/lineages/repair-lineage-summary.json)
derives those IDs from canonical parent headers, the fixed pruning rule and
each recorded target/hint/count. Lookahead length uses the successful recorded
count; transient body availability is not inferred.

| Recorder sequence | Derived lineage | Blocks | Canonical undo payload | Repair wall time |
| --- | --- | ---: | ---: | ---: |
| 2 | Competing branch, heights 2,689–2,690 | 2 | 366 B | 0.028773577 s |
| 17 | Old selected branch, heights 2,689–2,699 | 11 | 2,418 B | 0.036393820 s |
| 19 | Old selected branch, heights 2,561–2,687 | 127 | 26,481 B | 0.144940343 s |
| 25 | Common heights 2,433–2,490, then old selected 2,491–2,559 | 127 | 26,481 B | 0.139708033 s |
| 27 | Competing branch, heights 2,491–2,559 | 69 | 14,652 B | 0.098503223 s |
| 29 | Competing branch, heights 2,561–2,687 | 127 | 26,481 B | 0.159981576 s |

All six returned with acknowledged commits. Their 463 unique derived removals
exactly reconcile the actual reduction from 2,877 to 2,414 omitted trees.
Of the final fork's 410 omitted undo records, 405 lie in these already
validated lineages. The five exceptions are the retained checkpoints at
heights 2,560 and 2,688 on both branches, plus old-selected height 2,700.

The 463 repaired records' canonical undo payload totals 96,879 bytes, compared
with 27,780 marker bytes. For the 405 records relevant to the final fork,
the corresponding values are 85,050 and 24,300 bytes. These are measured BLOB
payloads, not SQLite page/WAL growth, memory demand or a performance forecast.
Every individual repair's payload is below the 256 KiB retention
budget, but this baseline did not execute that change.

## Corrected focused result

The corrected source was captured from
f1a4983f96113b57d0b82e8432c7c398ff03e9cf plus the complete tested eight-file
[production patch](winning-reorg-profile-2026-12-05/corrected-data/build/production.patch), SHA-256
8761864566308b1916484972b38f895edeb7713c54a3646a71ba183548a06051.
Its committed equivalent is
c7028f4114b79f53c7c928833fd28e002ffa65d8; the
[source binding](winning-reorg-profile-2026-12-05/corrected-data/regression/committed-source-binding.json)
records exact complete-diff equality. The separate
[rebound instrumentation patch](winning-reorg-profile-2026-12-05/corrected-data/build/instrumentation.patch)
has SHA-256
2d6dcb762b2475d488f50cfe09b506116ee0a123928ad54832d8d6d0c6b38b08.
The measured corrected core has SHA-256
2b9b8f785d7a956a3f23d3cb3943613518ac2978e643cf5d200ebda81d61179f.

The [corrected build record](winning-reorg-profile-2026-12-05/corrected-data/build/build-record.json) retains
the same GCC 13.3 Release configuration, pinned local dependencies, epoch and
normalized compile commands used by the baseline. The signed archive helper,
six-file snapshot, complete provider archive, pruning rules and response
threshold remained unchanged. The only declared live proof change was the
precomputed retained-undo count and digest. The unchanged comparison helper
still checked every retained undo byte against the full provider.

The [frozen storage expectation](winning-reorg-profile-2026-12-05/corrected-data/focused/storage-expectations.json.gz)
required 1,074 retained undo records, up from 611. The actual count and digest
matched exactly: 463 added canonical records with 96,879 payload bytes.
All seven other live proof dictionaries matched the baseline. The same six
repair targets, optional hints, lineage sizes and validation counts were
recorded, with acknowledged commits. Initial recovery retrieved the same
468 known bodies, including 30 signed-payment blocks, and completed its live
comparison in 50.453226213 monotonic seconds. Reopen and authenticated tree
checks also passed.

| Winning-acceptance measurement | Failed baseline | Corrected focused run |
| --- | ---: | ---: |
| Monotonic operation envelope | 2.156341453 s | 1.067269966 s |
| Owner-thread CPU envelope | 2.146792900 s | 1.159850800 s |
| Undo reads across five callers | 5,100 | 5,100 |
| Retained undo decodes | 3,050 | 5,075 |
| Omitted-undo full validations | 2,050 | 25 |
| Exclusive omitted validation | 0.947992758 s | 0.011320172 s |
| Inclusive omitted replay | 1.037390118 s | 0.012762955 s |
| Primary commit | 0.007502683 s | 0.005131179 s |
| Maximum complete RPC probe | 2.144866681 s | 1.053507498 s |
| Maximum complete header probe | 2.150331473 s | 1.058363546 s |

Each caller still read 1,020 undo records. It decoded 1,015 retained deltas
and fully validated the same five records outside the repaired lineages.
Thus the observed validation count fell from five times 410 to five times
five, without removing any caller's selected-state check.

The corrected run recorded 1,036 RPC probes, 538 header probes and 591
resource samples, with zero slow or failed probes. All 457 command
completions and three service stops returned zero. Receiver/provider sampled
high-water memory was 24,961,024 / 22,646,784 bytes. All 30 recorder attempts
produced records, with zero errors or drops. The raw stderr also preserves
32 ordinary diagnostic lines, including ten expected connection refusals
before the provider started and typed body/branch availability messages.
Neither the result parser nor the publication discards those lines.

The six extra command completions were receiver convergence polls:
433 in the baseline and 439 in the corrected run. The existing wait loop
pauses 100 ms between unsuccessful observations, so its iteration count is
data dependent. All polls occurred during initial recovery before live proof.
The other 18 argument sequences were identical after replacing only declared
binary paths, disposable run paths and the reconstruction provider's loopback
port: sixteen preparation commands and two post-stop reopen/collection
commands. There was no added repair or reindex operation. The
[command comparison](winning-reorg-profile-2026-12-05/corrected-data/focused/command-comparison-summary.json)
retains this distinction from the separate monitoring probes.

Both the corrected inner result and independent process-group supervisor
passed, with no timeout or leftover group. The
[corrected observations](winning-reorg-profile-2026-12-05/corrected-data/corrected-facts.json) and raw records
preserve the exact outcome. This single matched diagnostic pair establishes
the recorded work reduction and observed response times; it does not establish
a general speedup, a production latency guarantee or a shipping-package result.

## Separate ordinary regression

The uninstrumented GCC 13 Release build of the same production change passed
all 99 selected CTest cases once. The configured inventory contained 101;
only endpoint_namespace and runtime_namespace were excluded under the
hosted workflow's namespace policy. Qt and optional external cryptographic
interoperability checks were disabled in this local headless build.
The [JUnit evidence](winning-reorg-profile-2026-12-05/corrected-data/regression/ctest-junit.xml.gz) and
[reconciliation](winning-reorg-profile-2026-12-05/corrected-data/regression/independent-reconciliation.json)
retain the exact inventory and results.

The first cleanup scan reported no regression-process match but failed on
two unreadable existing systemd user-session processes. That failed scan is
preserved. A separate read-only check identified their pre-existing groups
and boot start times outside the regression and closed those two denials;
it did not turn the original scan into a success or claim a continuous
whole-system audit.

## Clock limits and remaining work

Two separate clock observations need to stay visible:

| Scope | Monotonic duration | UTC endpoint span |
| --- | ---: | ---: |
| Baseline inner profile, including evidence copy | 120.538065288 s | 130.896602 s |
| Baseline independent supervisor | 120.663180887 s | 131.021961 s |
| Corrected inner profile, including evidence copy | 122.171851088 s | 132.340635 s |
| Corrected independent supervisor | 122.365291721 s | 132.534371 s |

The reason for these differences was not established. Separately, 23 earlier
baseline records and 26 corrected records report more owner-thread CPU time
than monotonic wall time. The corrected set includes the winning acceptance.
Both raw clock series are retained. No cause, clock adjustment, CPU utilization
estimate or adjusted timing is inferred.

This was one finite, local regtest reconstruction, using the same
implementation as its reference provider. It supplies phase attribution
and state evidence, not independent consensus validation, an external
security review, an independent reproducible rebuild or sustained public
operation. "Omitted" state refers to intentionally removed history/tree
records; it does not imply a cold operating-system cache.

The separately bound [shipping qualification](sustained-recovery-3e321eb98998-2026-12-05.md)
passed the funded sixty-payment, nine-repair, three-window workload with
every original response/resource limit. It generated fresh signed history;
it did not substitute this focused snapshot or force older block hashes.
The focused results remain diagnostic evidence. Release, deployment and
mainnet approval decisions are separate.

The [artifact and reproduction notes](winning-reorg-profile-2026-12-05/REPRODUCTION.md) include both verified
public history archives and the completed clone-only export evidence.
Archive restoration reproduces accepted history; it does not claim the
original snapshot's SQLite or policy bytes, or a new measured timing result.
