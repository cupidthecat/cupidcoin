# Sustained local recovery diagnostic, December 5, 2026

Release candidate `4d3ed9ecc194ddd6a1c82a69c311ee5115038c70` failed this local
qualification. Its attested Linux x86-64 package completed all three active
windows, sixty signed growth payments, nine omitted-parent repairs and the
final replay checks. Two probes during the initial winning reorganization
exceeded the frozen two-second response-time limit. The completed workload and
matching state do not erase those failures.

This record also preserves two earlier Debug attempts. The first stopped during
preparation because of a sampler defect. The second failed the response-time
criterion and later stopped when its paying test wallet lacked funds. The
sampler correction and revised Release payment fixture are described below;
the failed attempts remain part of the evidence.

The first two attempts use the unoptimized GCC 13.3 Debug build of
`3cf29bc06e1158c141eae8ae3cc827ce6578c298`, previously qualified with Qt and
[98 passing local CTest suites](metadata-recovery-qualification-2026-12-05.md).
That implementation is identical to release candidate
`4d3ed9ecc194ddd6a1c82a69c311ee5115038c70`; the intervening changes are under
`docs/`. A response-time failure in this configuration does not establish a
defect in the separately [attested Release package](release-candidate-2026-12-05.md).
The Release configuration uses that package's exact x86 binaries and
preserves the block schedule, repair cases and limits, but sends active payments
from the already funded wallet A to B. Debug sent them from B to A. This fixture
correction, compiler settings and binary identities differ; the runs cannot
isolate one cause of any performance difference.

| Executable | Pinned SHA-256 |
| --- | --- |
| Debug `cupidcoin` | `9512cdb1066a9bb0485771ee2277efecf0fb6615123468f6d210fa146d2a4861` |
| Debug `cupidcoin-history` | `68f69f27996a2e32a0f72d1a8635c775fc3e3da5d84125b2792fff7da776751c` |
| Release `cupidcoin` | `ea1ae705cfb3677d851359844f21e2f3e2fdd4673c61ccd5b80879832c1e8924` |
| Release `cupidcoin-history` | `c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69` |

The test uses one operator, an Intel Core i7-13700H host with twenty visible
logical CPUs, WSL2 Linux 5.15.153.1 on x86-64, loopback services and fresh
disposable regtest wallets. The harness uses Python 3.12.3. Both builds report
OpenSSL 3.5.10 and SQLite 3.54.1; the Release package uses GCC 11.4.0.
The full reference is populated separately through
normal validation, but uses the same implementation. It is not an independent
consensus implementation or an external security review.

## Frozen workload and criteria

The fixture starts with a signed common chain through height 2,490, a selected
branch through 3,000, and a 200-block losing branch. The receiver begins with
3,200 accepted non-genesis records. Extending the competing branch by 311
blocks gives the reference a winner at height 3,001: the intended reorganization
disconnects 510 blocks and connects 511.

The receiver retains the newest 300 heights and every 128th historical tree.
Its bodies, undo and historical trees are pruned through the supported stopped
node interfaces. Probes begin before the sole configured archival source starts
listening. Initial recovery must restore missing known bodies and adopt the
winning branch through the live scheduler; the harness cannot supply bodies
through an offline repair during that interval.

After convergence, three windows each schedule twenty batches at 15-second
intervals. A batch submits one real signed payment to the reference, mines 64
blocks and waits for receiver convergence. The planned selected heights are
4,281, 5,561 and 6,841. Retention cutoffs advance from 2,700 to 3,981 and 5,261
while preserving the same receiver across the three cycles.

Each window also offers three new losing children whose parent state was
intentionally omitted. Two parents remain at common heights 2,175 and 2,303;
the third advances from height 2,431 to the old selected height 3,000 and then
to saved selected height 4,281. Each repair must begin with rejection, restore
the exact missing lineage, accept a retry and leave the selected tip unchanged.
Here, “cold parent” means omitted local state. OS caches are uncontrolled.

Before stopping either live service, the harness compares accepted records,
root commitments, selected coins and transaction IDs, exact retained bodies
and materialized undo. After clean stop it reopens the receiver, authenticates
every promised tree through the collector and compares materialized node bytes.
Any required stopped `restore-branch` work before the next retention cutoff is
recorded separately. Final full reindex and archive equality are additional
checks; they cannot replace the earlier live comparisons.

| Diagnostic gate | Fixed limit |
| --- | --- |
| Every post-ready RPC and header probe | Success within 2.0 seconds; each complete request has a 5-second hard timeout |
| Initial winning recovery | 300 seconds, including source startup and validation |
| Each omitted-parent repair | 180 seconds |
| Each signed growth batch through receiver convergence | 60 seconds |
| Each active window | At least 300 and at most 450 seconds |
| Clean service stop | 10 seconds after SIGTERM |
| Observed process RSS and high-water RSS | 512 MiB limit |
| Disposable files | 4 GiB limit |
| Fixture preparation | 900 seconds |
| Entire supervised attempt, including evidence copying | 2,700 seconds; a timeout fails, with up to 10 seconds for cleanup before SIGKILL |

All monitoring exceptions, missing required coverage, incorrect state, missing
signed confirmations or body restoration, failed operations and incorrect
cutoff movement fail the diagnostic. A later successful request cannot erase
an earlier failure. The supervisor starts a new process group containing only
the diagnostic and its children; both its result and the inner result must pass.

RPC probes wait 50 ms after completion; header probes wait 100 ms. The RPC
duration includes the local client request and reference-ancestry validation.
The request and validation components are retained separately. These are
completed-request intervals, not a fixed offered load or pure receiver RPC
latency. Header probes request the immutable first sixteen common headers so
ordinary tip changes cannot create false failures. Resource observations target
100 ms intervals and record actual gaps, both services' RSS and high-water RSS,
I/O, named receiver files and open unlinked temporary files.

## Attempt 1: failure during preparation

The first attempt stopped before any recovery window. At 58.159041 monotonic
seconds its watchdog reported missing RSS and high-water fields for a child
command. The raw failing process status was not captured.

`command-01225`, a sixteen-block mining worker, returned 0 only 0.000327 seconds
after that event. Its output contained exactly sixteen results through height
2,874 and stderr was empty. All 1,225 completed commands returned 0 and all five
setup services stopped cleanly. It recorded 173 confirmed signed setup batches.
The failed attempt supplies no live recovery qualification because recovery had
not begun.

A separate controlled reproduction on Python 3.12.3 used `/bin/true` to show
that `Popen.poll()` can return `None` while another waiter holds Python's
waitpid lock, even when the child is a zombie without RSS fields. This proves
the sampler's assumption was invalid. It does not reconstruct the uncaptured
process state from the failed attempt.

| Attempt 1 observation | Monotonic seconds | UTC span, seconds |
| --- | ---: | ---: |
| Inner harness, including cleanup and evidence copying | 72.951217 | 81.264101 |
| Supervisor | 73.034857 | 81.348003 |

The supervisor's UTC endpoints are December 6, 03:03:04.028136 and
03:04:25.376139. The inner result is failed and incomplete. The supervisor
returned 1, reported no timeout and found no leftover process group. Both clock
spans are retained; the differences are unexplained.

## Reviewed sampler correction

Attempt 2 retains the failed preparation, the measured binaries, workload and
every diagnostic limit. The narrow correction records command PIDs and raw
missing-memory observations, checks any observed RSS or high-water violation
first, and allows one public `wait(timeout=0.1)` to confirm that a child exited.
A child that remains running without valid metrics fails. Live receiver and
reference sampling remains strict.

Three sampler-only regression checks passed before execution: a normally
exited child with the waitpid lock held was resolved; a running child with
controlled missing metrics failed after the bounded wait; and a partial
snapshot exceeding the high-water limit failed immediately. These checks
started no CupidCoin process and do not count as recovery qualification.

## Debug attempt 2 observations

The corrected sampler completed preparation in 133.476624 monotonic seconds.
Initial live recovery adopted the winner at height 3,001 in 54.525153 seconds,
restoring 468 previously omitted bodies, including 30 with signed regular
transactions. Accepted records, branch-root commitments, selected coins and
history, retained bodies and undo matched the reference before maintenance.

Two overlapping probes exceeded the unchanged 2.0-second criterion during that
winning reorganization. The RPC probe took 3.281577 seconds, of which 3.280907
was the request and 0.000671 was reference validation. The header probe took
3.284768 seconds, including a 3.284767-second request. Both returned valid
responses; there were no probe transport or validation errors. The recorded
request time establishes a service pause in this Debug run. The expensive
suboperation was not profiled, and these records do not establish the behavior
of the optimized Release package.

The run continued its fixed workload to retain state and resource evidence.
Cycle 1 completed twenty active payments and three omitted-parent repairs,
reached height 4,281 with 4,794 accepted records, and ran its active window for
300.000161 seconds. Its live-state comparisons passed before stop; ordinary
reopen, authenticated tree collection and materialized-node comparisons also
passed. Cycle 2 completed thirteen more payments and two repairs before the
next payment preparation was rejected at height 5,113. There is no completed
second or third window, final reindex, or final archive comparison.

| Debug attempt 2 retained observation | Result |
| --- | --- |
| Active payments confirmed | 33 of 60 planned |
| Omitted-parent repairs completed | 5 of 9 planned; each restored 127 bodies |
| Completed active windows | 1 of 3 planned |
| RPC / header probes | 10,181 / 5,294 |
| Probe errors / probes over 2.0 seconds | 0 / 2 |
| Resource samples | 5,533 |
| Highest observed receiver / reference high-water RSS | 26,116,096 / 26,882,048 bytes |
| Highest observed disposable-directory size | 185,698,460 bytes |
| Completed commands | 4,369; only `command-04369` returned 1 |
| Services stopped | 13 of 13 returned 0; longest stop 0.015393 seconds |

These are observations from an interrupted workload. Passing state comparisons
and low observed resource use cannot turn its response-time failures or missing
windows into a pass. The inner result is failed and incomplete. The supervisor
returned 1, with no timeout or leftover process group.

| Attempt 2 observation | Monotonic seconds | UTC span, seconds |
| --- | ---: | ---: |
| Inner harness, including cleanup and evidence copying | 814.531549 | 877.804409 |
| Supervisor | 814.665516 | 877.938633 |

The supervisor's UTC endpoints are December 6, 03:11:34.867380 and
03:26:12.806013. These clock differences are also unexplained. Neither overall
clock span establishes fifteen minutes of completed active windows.

## Funding diagnosis and revised payment fixture

`command-04369` asked wallet B to prepare active payment 34: 1 CUP plus a
0.00001 CUP fee to A. Its generic RPC rejection does not expose the internal
exception. A separate read-only review of the stopped databases found B had
0.15977337 CUP in total, of which 0.15976337 was mature for the next block.
The total was already below the requested 1.00001 CUP, independently of input
selection or maturity. The retained arithmetic reconciles the thirty-three
setup receipts, regtest subsidies and fees with thirty-three active payments.
Ordinary fixture underfunding is sufficient to explain this rejection.

The same review found A already held 14,916.84021013 mature CUP at the initial
winning tip, against 60.0006 CUP required for all sixty active payments and fees.
The Release correction changes only the active sender and recipient to A and
B. Setup transfers, mining payouts to B, transaction amounts and fees, scheduled
heights, repairs, resource limits and response-time criteria stay fixed. It
does not erase the two Debug response-time failures. The funding review retains
the stopped database hashes and decoding method; those local databases and
private wallets are excluded from this publication.

## Attested Release comparison

The separately named run uses the reviewed funding correction and the exact
attested Release binaries. Preparation took 110.650460 monotonic seconds.
Initial winning recovery completed in 50.671551 seconds, restored 468 omitted
bodies, including thirty with signed regular transactions, and matched the
reference's live state at height 3,001.

Two overlapping probes exceeded 2.0 seconds during that initial recovery. The
RPC probe took 2.136665 seconds, including a 2.135978-second request and
0.000688 seconds of reference validation. The header probe took 2.092665
seconds. Both returned valid responses; there were no probe transport or
validation errors. No later probe exceeded the limit. The inner result is
`completed: true`, `passed: false`; its sole failure entry is
`cycle-1: 2 probe diagnostic failures`. The supervisor returned 1, with no
timeout or leftover process group.

| Release cycle | Retention cutoff | Final selected height / accepted records | Active seconds | RPC / header probes | Receiver / reference peak high-water RSS, bytes |
| --- | ---: | --- | ---: | --- | --- |
| 1 | 2,700 | 4,281 / 4,794 | 300.000051 | 6,451 / 3,376 | 25,038,848 / 25,161,728 |
| 2 | 3,981 | 5,561 / 6,077 | 300.000117 | 5,626 / 2,947 | 24,072,192 / 26,075,136 |
| 3 | 5,261 | 6,841 / 7,360 | 300.000061 | 5,583 / 2,938 | 24,027,136 / 26,914,816 |

Every cycle confirmed twenty signed growth payments and completed three
omitted-parent repairs. Seven repairs restored 127 bodies each; the later
height-3,000 and height-4,281 parents required 56 and 57 bodies. Each repair
began with rejection, restored the exact missing bodies, accepted a retry and
left the selected tip unchanged. The longest repair took 2.735625 seconds,
below its separate 180-second operation limit. The nine repairs total 1,002
body-retrieval occurrences, including 55 signed-block bodies; counts across
cycles are not globally distinct blocks.

All four live-state comparisons passed before service shutdown and maintenance:
one after initial recovery and one at the end of each cycle. Each cycle also
passed ordinary reopen, authenticated tree collection and materialized-node
comparison. Only after those checks, final full reindex restored the remaining
5,466 omitted bodies. The two complete public archives then matched byte for
byte: 3,542,636 bytes, SHA-256
`edb67c4027afefafe200a67f9fe4f87e15b0a359ff4c04c9205fe0e6a2285cae`.
Their restart anchors also matched at 7,360 accepted records.

The complete run retained 17,660 RPC probes, 9,261 header probes and 9,525
resource samples. All 6,343 commands and fifteen services returned 0; the
longest clean stop took 0.015620 seconds. The highest observed disposable-tree
size was 216,499,421 bytes. Receiver physical `read_bytes` remained zero, so
these observations provide no cold-disk evidence. Maximum resource-sample gaps
were 0.186725, 0.157290 and 0.202503 seconds in cycles one through three.

The corrected sampler recorded four transient child-command snapshots without
memory fields. Each captured status said `R (running)`; a bounded wait then
confirmed exit 0 within 0.001299 seconds. These records are separate from the
controlled zombie reproduction and do not establish that the observed children
were zombies.

The three active windows total 900.000229 monotonic seconds. Preparation,
maintenance, final replay and copying are outside that total:

| Release observation | Monotonic seconds | UTC span, seconds |
| --- | ---: | ---: |
| Inner harness, including cleanup and evidence copying | 1,277.620667 | 1,380.818133 |
| Supervisor | 1,277.767259 | 1,380.965183 |

The supervisor's UTC endpoints are December 6, 03:37:56.282701 and
04:00:57.247884. These clock differences remain unexplained. Both overall spans
are below the frozen 2,700-second bound, but neither can replace the separately
recorded active-window intervals.

No concurrent trial, production code change or relaxed criterion is part of
this configuration. Its active payment direction and compiler/build settings
differ from Debug attempt 2. It cannot isolate an optimization effect or replace
either earlier Debug outcome. The observed Release response-time failure
requires separate investigation and qualification; this report records no fix,
preview publication, deployment or mainnet approval.

## Evidence and reproduction

The bundle retains all three failed qualifications, the preparation and funding
diagnoses, supervisory outcomes, raw event/command records and
original-to-published hashes. Before copying Debug attempt 2 and the Release
run, the publisher verified all sizes and hashes in their respective 8,771-file
and 12,726-file catalogs. Bulky events, results and command streams use
deterministic gzip or tar/gzip containers. Recorded transformations replace
workstation paths and hostname with placeholders, remove the fixed disposable
password from source copies, and normalize line endings and final blank lines. Original evidence
remains unchanged. Private wallet directories and passwords are excluded.

From a checkout containing this report, inspect the retained records without
running a node:

```sh
evidence_dir="$PWD/docs/research/sustained-recovery-2026-12-05"
python3 "$evidence_dir/verify-evidence.py"
```

The checker verifies published hashes, compressed-member inventories and the
recorded outcomes, clocks and counts. It does not verify release signatures,
reconstruct a blockchain or turn an unsigned diagnostic report into an
attestation.

To reproduce the Release workload, first obtain and verify the exact Linux
x86-64 candidate archive using the [package evidence instructions](release-candidate-2026-12-05.md#reproducing-the-checks),
including its retained signed bundle and exact statement subject. The original
workflow artifacts expire after fourteen days; later reproduction needs the
same archived bytes. On Linux x86-64 with compatible runtime libraries and
Python 3.12, set `archive` to that verified archive, then run:

```sh
(
  set -eu
  work_root="$(mktemp -d /tmp/ccr.XXXXXX)"
  python3 "$evidence_dir/portable/release/extract-release-binaries.py" \
    --archive "$archive" --binary-dir "$work_root/binaries"
  python3 "$evidence_dir/portable/release/supervise_extended_recovery.py" \
    --binary-dir "$work_root/binaries" \
    --output-dir "$work_root/results" --work-root "$work_root"
)
```

The extraction helper checks the fixed archive and executable hashes and writes
only the two regular executables to a fresh directory. It installs and runs
nothing. The supervisor runs only disposable regtest services on loopback,
retains both result files and enforces the original 2,700-second limit through
evidence copying. The work directory includes private disposable wallets;
publish the exported evidence directory, not that entire work directory.

Portable scripts remain distinct from the compressed executed source copies.
Their declared adaptations add paths, separate frozen inputs from new output,
generate a fresh disposable password and omit the hostname. The Release copy
binds the normalized package-identity and funding reports by their published
digests; provenance preserves their original digests. The frozen plans retain
their executed control identities; `SHA256SUMS` identifies the published copies.
Executable hashes,
workload functions, probe logic and criteria are unchanged. The portable Debug
copy preserves its historical B-to-A funding deficiency. It requires the exact
recorded Debug binaries and build metadata; a newly built binary is a separately
identified configuration, not a substitute under those hash guards. None of
these commands reproduces a historical timing result or establishes independent
operation by itself.

## Limits

These are finite local workloads with the same implementation on both sides.
They do not establish independent consensus agreement, external security
review, long-term reliability, cold-disk behavior, WAN operation or a production
memory/latency guarantee. Signed setup batches and a growing selected chain
extend the earlier small recovery diagnostic, but do not cover every wallet,
fork or failure pattern. No production change or mainnet approval follows
automatically from this record.
