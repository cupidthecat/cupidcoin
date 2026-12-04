# Private index collection phase evidence

This archive measures owner and metadata collection at explicit source boundaries.
Metadata traversal accounts for most of the observed time in this workload.
The ordinary benchmark supplies the control; the profiling binary adds phase
observations. The [method note](../../private-index-phases.md) defines their scope.

## Qualified source and inputs

The qualified source is `79ae68aba52f55627a6b0408ea1fb8f3ff667e2b`.
Both fresh Linux x86-64/WSL2 builds used `-j2`; the 255-file source catalogs
matched after qualification. These are **53 selected suites**, with Qt,
optional independent cryptographic interoperability and fuzz targets disabled.

| Gate | Selected suites | CTest elapsed time |
| --- | ---: | ---: |
| [GCC 13.3 Release](qualification/gcc/command-output.log) | 53/53 | 101.21 s |
| [Clang 18.1.3 Debug](qualification/clang/command-output.log), ASan + UBSan, leak detection | 53/53 | 213.85 s |

Clang used `detect_leaks=1:halt_on_error=1` and
`halt_on_error=1:print_stacktrace=1`. The reused OpenSSL and SQLite static
libraries were not sanitizer-instrumented. The full transcripts supply these
durations; [validation-summary.json](validation-summary.json) also preserves
JUnit's coarser values. Final compiler/sanitizer diagnostic review found none.
Each build also completed a signed 16-block smoke replay in all four variants.

The measured runs used the GCC Release binaries, OpenSSL 3.5.10 and SQLite
3.54.1. The separately recorded 256- and 1,024-block signed fixtures, original
recording results and their exit/stderr sidecars were copied byte for byte from
[the first collection archive](../private-index-collection-2026-12-03/README.md),
published at `c2c44c66c783cb6d52f8e47a6c6dd0e67d222e72`. Their original
producer was `40916c19b984c8654da11f1278bba14a51fc35f1`.

| Blocks | Uncompressed bytes | Signed-input SHA-256 |
| ---: | ---: | --- |
| 256 | 2,799,082 | `c150d889a14aec36d8f9b7799d70081bc9724721ace9ab36978e188a8dc7286a` |
| 1,024 | 11,244,010 | `346fa27b05e4421aa97fb37143298a6639b58db3318cfcc440745b364c683e27` |

[fixture-manifest.json](fixture-manifest.json) binds the raw input, compressed
files and original record hashes. Each size has four fresh-process replays:
control/profiling, each with collection off/on. Collection occurs at height one
and every 64 blocks through the final height, followed by an immediate unchanged
repeat. That gives 5 first + 5 repeat calls at 256 blocks and 17 + 17 at 1,024:
**44 measured calls per binary**. Two VFS self-checks bring the serial measurement
command count to ten. [measurement-run.json](measurement-run.json) retains the
commands and successful process results. Neither the two sizes nor their calls
are independent repeated trials.

## Phase boundaries and accounting

Each collector records six signed native timestamps around five contiguous
intervals. The native `steady_clock` period in these runs is exactly
1/1,000,000,000 second. No absolute epochs are compared between processes.

| Phase | Included work |
| --- | --- |
| Setup | Readiness and descriptor/state checks, workspace preparation, initial space observations, private transaction and auxiliary-table setup. |
| Mark | Capture/authenticate the live roots, traverse their trees, insert marks and check counts and mutations. |
| Sweep | Delete unmarked nodes and verify the collector's affected-row/mutation postconditions. |
| Rewalk | Independently authenticate retained trees and verify the remaining marks, descriptors and counts. |
| Finalization | Auxiliary cleanup, remaining state/count checks, commit, final space observations and destruction of the original local objects. |

These intervals include C++ checks, hashing, SQLite work, waiting and probe cost.
The metadata checks after auxiliary cleanup remain in finalization. The enclosing
timer covers `Node::collect_private_indexes()`; primary-store snapshot work and
other work outside both collector spans form the reported residual. The
[method note's per-index table](../../private-index-phases.md#what-a-phase-includes)
gives the precise differences between owner and metadata scopes.

Every one of the 44 profiled calls has complete successful spans, valid serial
ordering and exact native accounting. Summed over those calls,
623,694,945 collector ticks + 2,239,189 outside ticks = 625,934,134 call ticks.
Metadata accounts for 97.8835% of that sum, owner collection 1.7587%, and the
residual 0.3577%. Metadata marking and independent rewalking account for 38.7316%
and 46.6866% of the whole-call sum. These are weighted ratios of observed
durations, not means of percentages or population estimates.

## Observed durations

[comparison.json](comparison.json) retains every call, its resource observations,
phase ranges and exact rational shares. Whole-call maxima below are in
milliseconds. Counts apply separately to the first and repeat columns.

| Blocks | Binary | Calls of each kind | First maximum (ms) | Repeat maximum (ms) |
| ---: | --- | ---: | ---: | ---: |
| 256 | Control | 5 | 8.293491 | 6.618035 |
| 256 | Profiling | 5 | 11.378338 | 7.637480 |
| 1,024 | Control | 17 | 47.377763 | 41.146785 |
| 1,024 | Profiling | 17 | 37.685237 | 33.818626 |

The following decomposition is for the **final height**, also in milliseconds;
the 1,024-block repeat maximum above occurred in a different call.

| Component (ms) | 256 first | 256 repeat | 1,024 first | 1,024 repeat |
| --- | ---: | ---: | ---: | ---: |
| Owner setup | 0.083640 | 0.065653 | 0.055889 | 0.058560 |
| Owner mark | 0.035022 | 0.028506 | 0.035925 | 0.022855 |
| Owner sweep | 0.192023 | 0.042558 | 0.134243 | 0.035862 |
| Owner rewalk | 0.009916 | 0.005108 | 0.005082 | 0.004917 |
| Owner finalization | 0.072571 | 0.050248 | 0.060899 | 0.046359 |
| Owner total | 0.393172 | 0.192073 | 0.292038 | 0.168553 |
| Metadata setup | 0.072268 | 0.058574 | 0.269511 | 0.326748 |
| Metadata mark | 3.911720 | 3.707280 | 14.660719 | 12.508715 |
| Metadata sweep | 2.618423 | 0.384287 | 5.766059 | 1.621914 |
| Metadata rewalk | 4.150879 | 3.187158 | 16.051038 | 17.070803 |
| Metadata finalization | 0.130404 | 0.069180 | 0.593085 | 0.481979 |
| Metadata total | 10.883694 | 7.406479 | 37.340412 | 32.010159 |
| Outside collectors | 0.101472 | 0.038928 | 0.052787 | 0.039388 |
| Whole call | 11.378338 | 7.637480 | 37.685237 | 32.218100 |

No speedup follows from the cross-binary differences. These serial runs used an
otherwise uncontrolled host, warm private-index observations and unflushed OS
caches. Scheduling and instrumentation remain in the timings.

## Probe observations and resource agreement

Before replay, each profiling process ran 32 warmups and 1,024 measured empty
two-collector samples. Capture construction and result validation were outside
the sample timer. [environment.json](environment.json) retains all three
interval summaries; these are the complete-sample observations in nanoseconds.

| Profiling process | Minimum | Maximum | Sum of 1,024 samples |
| --- | ---: | ---: | ---: |
| 256, collection off | 240 | 276 | 248,051 |
| 256, collection on | 186 | 4,372 | 196,281 |
| 1,024, collection off | 188 | 213 | 194,648 |
| 1,024, collection on | 197 | 893 | 210,439 |

All four loops observed zero C++ allocation calls, requested bytes, live-byte
peaks and live bytes at return. Their cost was **not subtracted** from collection.
These small empty samples do not bound probe cost during real collector work.

All 88 collection calls observed a 40,392-byte peak of requested live C++ storage.
Calls requested 41,846–42,580 bytes through 23–27 allocations and retained zero
measured C++ bytes at return. Stack, earlier buffers, allocator overhead and
SQLite/OpenSSL C allocations are excluded.

Control/profiling identities and complete collection reports matched at every
checkpoint. Final SQL node/page counts also matched between the binaries:

| Blocks | Index | Nodes: off → collected | Pages: off → collected | Free pages after collection |
| ---: | --- | ---: | ---: | ---: |
| 256 | Owner | 766 → 3 | 53 → 15 | 13 |
| 256 | Metadata | 4,568 → 1,535 | 276 → 175 | 40 |
| 1,024 | Owner | 3,070 → 3 | 213 → 15 | 13 |
| 1,024 | Metadata | 22,407 → 6,143 | 1,313 → 547 | 99 |

Each page is 4,096 bytes. Page-accounting extents do not measure physical shrink.
Live metadata grows with accepted history. The archive preserves
SQLite process-global heap/cache highwaters, sampled per-connection caches and
VFS simultaneous logical extents separately. Their peaks must not be added or
described as isolated Node RSS. Arithmetic `sum_of_samples` for memory peaks or
RSS adds observations; it does not measure simultaneous or total memory use.
Only current public roots are retained here; copied historical Chains, deep
forks and automatic collection are separate work.

## Verification and reproduction

Run these commands from this archive directory:

```sh
python3 -B verify.py --self-test
python3 -B verify.py .
```

Strict verification requires both cases, successful process sidecars, exact
original input/record provenance, both VFS checks, full phase schemas/arithmetic,
cross-variant identities/reports, `SHA256SUMS`, all seven source/binary/dependency
catalogs, and both passed build-identity proofs. Proofs bind to the retained
helper and their compiler's four core/benchmark artifact digests. The verifier
preserves the exact old `base_verify.py`; its 52 negative controls and 127
supplemental controls pass. The independent review transcript is in
[provenance](provenance/phase-verifier-independent-review-01.txt).

The default checks retained evidence, not external source, binary or dependency
files. Use the recorded paths for full mapped verification:

```sh
phase_builds=/home/imike/.local/state/cupidcoin-validation/private-index-phases-79ae68aba52f
phase_archives=/mnt/c/Users/imike/cupidcoin/build/private-index-phases/build
python3 -B verify.py . \
  --source-root "gcc-source-sha256.txt=$phase_builds/src" \
  --source-root "clang-source-sha256.txt=$phase_builds/src" \
  --source-root "source-archive-sha256.txt=$phase_archives" \
  --binary-root "gcc-binary-sha256.txt=$phase_builds/gcc" \
  --binary-root "clang-binary-sha256.txt=$phase_builds/clang" \
  --check-dependencies
```

[verification-roots.json](verification-roots.json) records those directories.
Adapt mappings to reviewed copies; dependency hashing uses the absolute paths
in the retained catalogs. Hash agreement does not authenticate the author, and
the Python verifier does not independently execute consensus or ML-DSA.

[commands/](commands/) preserves qualification, build inspection, decompression
and exact replay commands. Use fresh output/build directories: the recorded
scripts refuse to overwrite prior evidence. The derivation calls the same strict
mapped gate and records `initial_assembly_allowance: false`. It refuses existing
derived outputs; adding outputs requires refreshing `SHA256SUMS` and repeating
strict verification. Replay the retained signed bytes for comparisons: a new
recording can change randomized signatures.

## Whitepaper reproduction

The updated [49-page whitepaper](../../../whitepaper.pdf) was compiled twice
with cached Tectonic 0.17.0 resources and
`SOURCE_DATE_EPOCH=1796256000`. Both final builds completed without warnings
and produced identical bytes:

- PDF SHA-256: `44c52c8d0fff5d600923b3b7f84a00042c31fa218f56e5e4cd8c4fabb8ccc08c`.
- LaTeX SHA-256: `1b39c6e9f298be5201b054e319995e497086eff0cdeb37315da89afe96f49b50`.

Poppler rendered all pages at 90 dpi. All 13 pages changed from the previously
published PDF were visually reviewed. The first double build exposed an
awkward break before the new equation; keeping its introductory sentence with
the equation corrected pages 38–39. The other 47 rendered pages stayed byte
identical to that first build. Final pages 38–39 were reviewed again.
The [paper records](paper/) retain both final compilation logs, source/PDF
identity, render comparison and review scope. Earlier compilation records and
the original LaTeX source remain under [provenance](provenance/paper-before-layout/).

## Retained corrections and limits

The first development gate passed seven suites in 2.20 s but emitted a GCC
vector-comparison warning in the integration fixture. Its original source and
logs remain under [provenance/development](provenance/development/). The fixed
`Hash`-key fixture passed its focused check in 0.87 s before the fresh final gates.

The initial build inspector checked archive names too weakly. The final helper
binds actual archive member sizes/hashes and exact Ninja object paths, and rejects
hidden forwarded inputs and driver linker scripts. The earlier helper/report
remain preserved; final GCC/Clang proofs use the corrected helper.

A qualification-summary helper initially rejected CTest's padded duration line.
[The failed attempt](provenance/qualification-summary-attempt-01/result.txt)
records exit 1 before any summary rewrite. The parser was corrected without
rerunning a build, test or benchmark; original JUnit values and full logs remain.

The results establish the observed decomposition and state agreement for this workload.
They do not establish concurrent collection, a pause bound, constant total memory,
physical shrinking, durable scratch reuse, faster startup, history pruning,
production readiness or an independent security audit.
