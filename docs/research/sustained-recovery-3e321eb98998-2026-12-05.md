# Shipping recovery qualification for `3e321eb98998`

The attested Linux x86-64 package for
`3e321eb98998db10019da058881cd97ea0348ef8` **passed this finite local regtest
qualification**. It completed three 300-second active windows, sixty signed
growth payments, nine omitted-parent repairs and final full replay/archive
verification. All 27,033 service probes met the unchanged two-second
criterion. Both the harness and supervisor passed, with no recorded failure
or surviving measured process group.

The [internal independent reconciliation](sustained-recovery-3e321eb98998-2026-12-05/run/parent/independent-reconciliation.json)
checked every file in the 12,928-file original catalog, raw events, payment
streams, final stopped state and cleanup. The reviewer was a separate agent
within the same project team. This is not an external security review,
independent-operator trial or separately operated rebuild. Those gates remain
open.

The [historical failed qualification](sustained-recovery-2026-12-05.md)
preserves the earlier shipping failure and both Debug attempts. The
[focused recovery profile](winning-reorg-profile-2026-12-05.md) separately
records the measured cause, failed baseline and corrected instrumented run.
This report concerns the ordinary shipping binaries.

## Candidate and package provenance

The source tree is `81e6b08b5eceb6ff1939cbd2c691c710f8669598`, identical to
the tested production change `c7028f4114b79f53c7c928833fd28e002ffa65d8`.
The build epoch is `1796533493`. [PR #234](https://github.com/cupidthecat/cupidcoin/pull/234)
retains canonical undo that existing bounded tree recovery has already fully
validated, up to 256 KiB of new payload per repair transaction. Current-row and
omission-marker authentication, per-read commitments, atomic undo/tree writes,
rollback and restart-anchor authority remain in force. Records beyond the
allowance keep their existing replay path. See
[branch recovery](archived-branch-recovery.md) for the contract and limits.

| Measured input | SHA-256 |
| --- | --- |
| `cupidcoin-testnet-v1-linux-x86_64-3e321eb98998.tar.gz` | `bb2847f6c52f5c239ebf5aed0f964429060cdf1e6b5d320b370946c3b4b8165b` |
| `cupidcoin` | `5e2301ed88fbae38aa581539de2398bf53c68ad1578f38bdef148dcf76cd7135` |
| `cupidcoin-history` | `e98c36ddd9ae7b667537c0562499ce993f5756c68fd56e645dc1630545734303` |
| Frozen execution specification | `79ab5c176bb7d86ca091594e4d33dd624f9b9fbf2d768ea42c0098d2c2bbc798` |

The [execution specification](sustained-recovery-3e321eb98998-2026-12-05/run/execution-spec.json)
binds the package, actual executable members, build information, saved
attestation verification and five frozen controls. The package was built with
GCC 11.4.0 on Ubuntu 22.04 in Release configuration, without the diagnostic
instrumentation. The run used Python 3.12.3, WSL2 Linux 5.15.153.1 on x86-64
and an Intel Core i7-13700H host with twenty visible logical CPUs. OpenSSL
3.5.10 and SQLite 3.54.1 were the pinned dependencies.

All fourteen hosted jobs ran against this exact source and passed:

| Workflow | Completed jobs |
| --- | ---: |
| [Core validation](https://github.com/cupidthecat/cupidcoin/actions/runs/47611299687) | 3 |
| [Windows wallet storage](https://github.com/cupidthecat/cupidcoin/actions/runs/47611299667) | 1 |
| [macOS wallet storage](https://github.com/cupidthecat/cupidcoin/actions/runs/47611299727) | 2 |
| [Linux testnet packages](https://github.com/cupidthecat/cupidcoin/actions/runs/47611337325) | 3 |
| [Ubuntu wallet packages](https://github.com/cupidthecat/cupidcoin/actions/runs/47611340253) | 5 |

The [exact-source receipt](sustained-recovery-3e321eb98998-2026-12-05/candidate/exact-source-checks.json)
links the retained workflow records. Both architecture-specific package jobs
rebuilt at separate paths and compared bytes. These are project-operated
repeat builds.

The [package verification receipt](sustained-recovery-3e321eb98998-2026-12-05/candidate/verified-packages.json)
and [saved-bundle verification](sustained-recovery-3e321eb98998-2026-12-05/candidate/retained-bundle-verification.json)
identify all four exact node/wallet subjects. Verification required the named
source revision, expected signing workflow, `refs/heads/main` and hosted
runners. The saved bundles retain their original bytes. Signed provenance
covers those package subjects; this report, local receipts and workflow
transcriptions are separate unsigned evidence. Package binaries are excluded
from the documentation repository.

The retained [initial source record](sustained-recovery-3e321eb98998-2026-12-05/candidate/candidate-source.initial.json)
has the original bookkeeping epoch `1796551493`. Its
[explicit correction](sustained-recovery-3e321eb98998-2026-12-05/candidate/candidate-epoch-correction.json)
records that a PowerShell date conversion lost UTC interpretation.
The [corrected record](sustained-recovery-3e321eb98998-2026-12-05/candidate/candidate-source.json)
uses the authoritative Git epoch `1796533493` before package binding.
The original record and both hashes are preserved. The source revision/tree
were unchanged, and package workflows obtain the Git epoch independently.
This correction does not explain the run clock differences below.

The downloaded x86 package also passed the
[test-profile and disk-history checks](sustained-recovery-3e321eb98998-2026-12-05/candidate/local-x86-package-qualification.json).
Fresh pull-only syncs from `45.56.117.237:39454` and `3.144.252.148:39454`
both verified height 14, chainwork `0x329dd` and identical ancestry. The
[peer receipt](sustained-recovery-3e321eb98998-2026-12-05/candidate/public-peer-probe.json)
retains the complete common tip. This short IPv4 observation involved one
operator and does not supply IPv6 or sustained public-network qualification.

## Frozen workload and observations

The [plan](sustained-recovery-3e321eb98998-2026-12-05/run/PLAN.md) preserves the
funded A-to-B fixture used in the earlier shipping trial. It generates fresh
isolated wallets and signed regtest history. It does not use the focused
profile's stopped snapshot. The common chain ends at height 2,490; the
receiver's selected tip is 3,000 with 3,200 accepted non-genesis records.
The competing winner reaches height 3,001, disconnecting 510 blocks and
connecting 511.

The receiver intentionally omits historical bodies, undo and trees, retaining
the newest 300 heights and every 128th historical tree. Probes begin before
the sole archival source listens. The initial winning recovery completed in
49.026969 monotonic seconds, restored 468 known bodies including thirty signed
blocks, and matched the full reference's live state.

Each active window sends twenty signed payments of one regtest coin plus a
`0.00001` fee from wallet A to B, mines 64 blocks per payment, and waits for
receiver convergence. All sixty signed transaction files and 3,840 mined rows
were independently checked. The largest recorded signing/mining/convergence
interval was 7.744306 seconds, below its sixty-second bound.

| Cycle | Retention cutoff | Active seconds | Selected height | Accepted records | RPC / header probes |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 2,700 | 300.000143 | 4,281 | 4,794 | 6,458 / 3,369 |
| 2 | 3,981 | 300.000073 | 5,561 | 6,077 | 5,651 / 2,951 |
| 3 | 5,261 | 300.000073 | 6,841 | 7,360 | 5,649 / 2,955 |

Each window includes three losing-child offers whose parent state was
intentionally omitted. Their first offer rejects and eventual acceptance
leaves the selected tip unchanged. The nine repairs retrieved 1,002 body
occurrences, including 55 signed-block occurrences, over lineages of 56, 57
or 127 blocks. These are counts across repair cycles, not globally distinct
blocks. The longest repair took 2.742124 seconds against the 180-second limit.
“Cold parent” describes omitted state; it does not establish a cold operating
system or disk cache.

| Probe | Count | Largest complete duration | Request portion | Recorded post-request interval |
| --- | ---: | ---: | ---: | ---: |
| Authenticated RPC info | 17,758 | 1.145889784 s | 1.145195638 s | 0.000694605 s |
| Fixed common-page headers | 9,275 | 1.101100790 s | 1.101100425 s | 0.000000789 s |

Both maxima occurred during initial winning recovery. No probe exceeded two
seconds or reported an error. RPC duration includes reference-ancestry
validation. The header page is checked within its request, so its recorded
post-request interval is bookkeeping. Separate monotonic reads mean the
columns need not sum exactly at sub-microsecond precision. These are service
probes, not large-sync throughput measurements.

The run retained 9,514 receiver and 9,381 reference resource samples.
Receiver peak sampled `VmHWM` was 25,079,808 bytes; the reference peak was
26,947,584 bytes, within the 512 MiB process bound. The largest sampled sum
of named receiver files and open unlinked regular files was 80,279,113 bytes.
The watchdog's largest full disposable-directory observation was 216,667,573
bytes, below 4 GiB. The largest sampling gap was 0.184934 seconds; every required
phase had both probe types and resource observations. The records retain
first/last steady-quarter summaries and I/O counters.

Two transient setup commands lacked memory fields in a sampled `/proc` record.
Both raw states were `R` and resolved to confirmed exit zero within the
existing 0.1-second wait. They were not observed zombie states. All 6,442
tracked commands and fifteen service stops returned zero. The longest service
stop took 0.015470 seconds against its ten-second bound. Post-run checks found
no recorded supervisor/service PID or matching process group/session and no
process-stat read errors.

## State proof before maintenance

The initial recovery and each completed cycle compared accepted records,
metadata, branch-root commitments, selected coins, selected transaction history
and selected tip against the normally populated reference. Every retained body
and canonical undo byte was also compared with its reference value. The
reference uses the same implementation.

Each cycle's live proof occurred before either service stopped. Clean reopen
and authenticated tree collection followed, with exact materialized-node
comparison. Only after all those proofs did final full replay restore the
remaining omissions. The independently repeated stopped-database comparisons
occurred after that final replay. They are additional evidence and do not
replace or re-execute the historical live comparisons.

The two final public history archives are byte-identical: 3,542,636 bytes,
SHA-256 `b254ef33e60569da63ab9467e6f4570895e33d0dc7d9898b2b6584c0f7eae35c`.
Both stores have the same complete restart anchor:

~~~text
7360:c58ef3f9cd1c7a56a7b6561c1f9955720d5730cf0c94a1f48d8ff15239c6d4af804a5647f6a62f7efdbef707a8cd8101
~~~

## Command comparison and clocks

The [closed command comparison](sustained-recovery-3e321eb98998-2026-12-05/run/parent/command-comparison-summary.json.gz)
accounts for `6,343 → 6,442` tracked commands entirely through receiver
`rpc-info` observations: initial convergence −9, then growth convergence
+17, +62 and +29. Other command-kind/role counts and the 2,001 remaining
operation sequence match, including maintenance, `mine-worker` counts and
payment amount/fee arguments.

The comparison preserves the first classifier failure and its correction for
already existing startup flags. No workload or threshold changed. This is
classified workload equivalence; fresh keys, addresses, transactions,
commitments and files were not byte-identical. Tracked command events exclude
the monitor's separately recorded RPC subprocesses and header probes. No
general speedup ratio follows from these runs.

Preparation took 113.613156 monotonic seconds. The active windows total
900.000289 seconds; final replay, cleanup and evidence copying are outside
those active intervals.

| Recorded interval | Monotonic seconds | UTC span, seconds | UTC minus monotonic, seconds |
| --- | ---: | ---: | ---: |
| Inner harness, including final copying | 1,282.001111 | 1,409.396350 | 127.395239 |
| Supervisor | 1,282.334881 | 1,409.730122 | 127.395241 |

Both clock series remain unadjusted. The difference has no established cause.
The frozen duration gates use monotonic time; the separate 300-second windows
are not inferred from either whole-run span. The whole-run limit is 2,700
seconds, and the preparation limit is 900 seconds.

## Post-qualification testnet deployment

After the shipping qualification was accepted, the owner-authorized upgrade
replaced the original public seed's client with this exact package. The
[upgrade record](sustained-recovery-3e321eb98998-2026-12-05/deployment/seed-upgrade.json.gz)
retains all 42 successful commands, configuration hashes, the verified backup
and old/new client checks against disposable clones. Both clients agreed at
height 14 before replacement. The existing backup was retained.

Five service observations spanned 240.399807 monotonic seconds with the same
PID, no restart and a running service. A separate
[post-upgrade peer check](sustained-recovery-3e321eb98998-2026-12-05/deployment/peer-check-result.json)
then pulled a fresh local copy from each IPv4 seed. Each transfer used four
bounded passes of 4, 4, 4 and 2 blocks. Both copies verified the same height-14
tip, chainwork and ancestry as before the upgrade. The checker completed in
7.676725 seconds with empty stderr, unchanged pinned inputs and no remaining
processes or scratch state.

These are supplementary observations after qualification. They do not change
the frozen regtest inputs or outcome, and do not extend the sustained claim.
Both checks involved one operator and IPv4 peer access; listening on an IPv6
socket is not external IPv6 qualification. The
[supplement provenance](sustained-recovery-3e321eb98998-2026-12-05/deployment/provenance.json)
preserves original/public hashes and the publication inventory before this
addition.

## Evidence inspection and remaining gates

The adjacent data retains both outcomes, raw events, every command/service
stream, exact frozen controls, all original catalog identities, source/package
provenance and the independent receipt. The
[post-run input check](sustained-recovery-3e321eb98998-2026-12-05/run/parent/post-run-input-verification.json)
confirms the original bindings remained unchanged. The
[source-state receipt](sustained-recovery-3e321eb98998-2026-12-05/run/parent/post-run-git-binding.json)
transcribes retained read-only Git results; it is an unsigned observation.

[Reproduction notes](sustained-recovery-3e321eb98998-2026-12-05/REPRODUCTION.md)
describe inspection and its limits. From the repository root:

~~~sh
python3 docs/research/sustained-recovery-3e321eb98998-2026-12-05/verify_evidence.py
python3 docs/research/sustained-recovery-3e321eb98998-2026-12-05/verify_deployment.py
~~~

The checker validates evidence consistency separately from the recorded
qualification outcome. It performs no signature verification, node execution
or historical-control replay. Original/public hashes record local-path,
hostname and disposable-password-source normalization. Signed bundles and
decoded public archive bytes remain unchanged. A scoped `.gitattributes`
preserves evidence bytes through Git; public inventories must also pass from
the staged and committed objects.

This local result does not establish indefinite reliability, cold-disk
performance, WAN behavior, independent consensus or a production latency
guarantee. Independent security review and independent rebuilds remain unmet.
Independent-operator trials are deferred by the owner and remain open. The
testnet deployment does not authorize mainnet genesis creation, activation,
first mining or the first real payment; each retains its separate approval
boundary.
