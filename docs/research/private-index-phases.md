# Timing private index collection

The collection study measured complete calls, allocations and SQLite file
extents. [Issue #151](https://github.com/cupidthecat/cupidcoin/issues/151) also
requires the cost of marking and sweeping. Source
`79ae68aba52f55627a6b0408ea1fb8f3ff667e2b` adds a separate profiling executable
that observes the existing collectors at explicit source boundaries. The
ordinary benchmark remains the control. The underlying collection design is
documented in [private index collection](private-index-collection.md).

## What a phase includes

Each successful collector call has six timestamps defining five contiguous intervals. The
observation scope is its first local object, so its exit timestamp follows
destruction of the original local objects. The existing checks stay in their
original order.

| Phase | Owner index | Metadata index |
| --- | --- | --- |
| Setup | Check readiness and the published descriptor's binding to the supplied tip/primary root, capture that descriptor, observe space, start the private transaction and create the mark table. | Check readiness, allocate the traversal workspace, observe state and space, start the private transaction and clear auxiliary tables. |
| Mark | Authenticate the complete published tree, insert marks and check their counts and mutations. | Capture trusted live descriptors, authenticate every complete tree and validate the captured roots, marks, counts and mutations. |
| Sweep | Delete unmarked nodes and check the affected rows, mutations and correspondence with marks. | Delete unmarked nodes and check the exact mutation count. |
| Rewalk | Authenticate the retained tree again without using marks to skip paths; recheck the published descriptor and mutations. | Walk every captured tree independently; reject missing, extra or unreachable marks and inconsistent retained counts. |
| Finalization | Drop marks, check cleanup, commit, observe space and finish local cleanup. | Finish statements, clear auxiliary rows, perform the existing post-cleanup state/count checks, commit, observe space and finish local cleanup. |

These are C++ source intervals. They include hashing, validation, SQLite work,
waiting and probe cost within their boundaries. A SQL statement profile cannot
cover all of those operations, including empty trees. The metadata checks after
auxiliary cleanup belong to finalization; they were not moved to make the phase
labels symmetric.

The enclosing timer still measures the complete
`Node::collect_private_indexes()` call. Primary-store snapshot work, readiness
checks outside the collectors and the remaining call overhead appear in an
explicit residual. The sum of both collector durations plus that residual must
equal the enclosing duration exactly.

## Recorder and failure behavior

The private header `benchmarks/private_index_collection_timing.hpp` supplies
fixed recorder state and a thread-local capture pointer. Source probes are
`noexcept` and perform no SQL, callback or C++ allocation. Capture construction
warms the clock, thread-local access and unwind-status path before the enclosing
timer. Captures must have normal lexical lifetimes. A nested capture invalidates
the observations without changing collection's storage error handling.

The recorder retains signed 64-bit native boundaries and checked unsigned
durations. It rejects backward or explicitly invalid stamps, missing or repeated
spans, incorrect transitions, overlap, incomplete exits, invalid index/order,
out-of-envelope intervals and arithmetic overflow. Unsigned subtraction after
an ordering check handles intervals that cross signed zero. A successful record
requires both collectors to finish every phase successfully.

Only after collection returns does the benchmark validate the record and convert
its enclosing duration to nanoseconds. The rational conversion checks products
and sums without an overflowing wide intermediate, and floors any fractional
nanosecond. Invalid observation rejects the measurement; it does not turn a
collector exception into a success or alter a retry/reopen decision.

The format records the native clock period and leaves its epoch unspecified.
The C++ working draft specifies a nondecreasing, steady clock and a `noexcept`
`now()` operation, while leaving its representation and period unspecified
([steady_clock](https://eel.is/c++draft/time.clock.steady)). The profiling header
requires a signed integral representation that fits its recorded tick type.
This compile-time restriction belongs to the optional Linux benchmark. Injected
invalid stamps exercise recorder rejection; they do not establish coverage of
hardware clock failures that the clock API does not report.

Before replay, each profiling process performs 32 warmups and 1,024 measured
empty samples, each containing two complete collector scopes. It reports the
minimum, maximum and sum for their enclosing, collector and residual intervals.
Capture construction and result validation sit outside these timed intervals.
The sample loop runs under the C++ allocation counter and must record zero
requests and bytes. Its measured cost is reported without subtraction. Empty
samples cannot establish an upper bound on instrumentation cost in real
collection, and stack/inline recorder storage is outside the allocation counter.

## Separate build and control

With Linux benchmarks enabled, CMake copies the complete `cupid_core` source
list into the dedicated static target `cupid_core_phase_timing`. That target and
`private_index_collection_phase_bench` privately define
`CUPID_PRIVATE_INDEX_PHASE_TIMING=1`. They share the ordinary core's dependency,
warning and optional fuzz-instrumentation settings. The profiling executable
links only its dedicated core. It does not depend on archive extraction order
to replace two ordinary objects.

The ordinary `cupid_core` keeps its existing shared/static selection and omits
the probes. Its benchmark omits the extra timing fields. CMake's documented
[library type selection](https://cmake.org/cmake/help/latest/command/add_library.html)
and [target source list](https://cmake.org/cmake/help/latest/prop_tgt/SOURCES.html)
are the mechanisms used here.

The retained build inspector checks both compilation databases and Ninja
commands, matching core source sets and profiling definitions. It also checks
the actual archive target and member bytes against the compiled objects,
executable inputs and recorder symbols. It rejects unsupported hidden input
forms instead of treating an unexamined forwarded linker argument as evidence
of isolation. These observations accompany complete build logs and artifact
hashes; configured command inspection alone is not proof that a command ran.

## Replays and verification

The follow-up reuses the exact compressed 256- and 1,024-block fixtures and
original recording results from
[the first archive](data/private-index-collection-2026-12-03/README.md).
Each size has four fresh-process replays: control and profiling executables,
each with collection off and on. Collection runs at height one, every 64 blocks
and the final height, with an immediate unchanged repeat. Both executables also
run their VFS self-check independently. The two sizes were recorded separately.

Every replay reconciles the full selected ledger and history, accepted metadata,
arrival order, active heights, work and owner ranges against the resident Chain
and manual ledger, then verifies the reopened state. The new verifier preserves
the previous verifier's exact source hash and reuses its fixture, identity,
allocation, SQLite and VFS checks. Supplemental checks require exact phase
schemas and integer types, valid complete boundaries, native-period conversion,
ordered serial call intervals, correct residual accounting, unchanged report
contents across variants and exact recording provenance.

The archive's default verification checks the retained evidence and catalogs.
External source and binary bytes require explicit directory mappings;
dependency hashing requires its corresponding option. Hash agreement does not
authenticate an archive's author. The Python verifier parses the signed fixture
and compares commitments, but does not implement ML-DSA or rerun consensus.
The benchmark processes perform those checks.

## Recorded observations

The qualified GCC executable replayed both retained fixtures once in each mode
and variant. All ten measurement commands exited successfully with empty
stderr. The 44 profiled calls match their control counterparts in collection
reports and counted C++ allocations; all 88 corresponding index snapshots
match. Each replay reconciles and reopens the same public state.

The observed native period is exactly one nanosecond per tick. These are the
final-height calls, in milliseconds:

| Blocks | Invocation | Whole call | Owner | Metadata | Outside collectors |
| ---: | --- | ---: | ---: | ---: | ---: |
| 256 | First | 11.378338 | 0.393172 | 10.883694 | 0.101472 |
| 256 | Immediate repeat | 7.637480 | 0.192073 | 7.406479 | 0.038928 |
| 1,024 | First | 37.685237 | 0.292038 | 37.340412 | 0.052787 |
| 1,024 | Immediate repeat | 32.218100 | 0.168553 | 32.010159 | 0.039388 |

At height 1,024, the first metadata mark and rewalk take 14.660719 and
16.051038 ms; sweeping takes 5.766059 ms. On the immediate repeat, mark and
rewalk take 12.508715 and 17.070803 ms even though neither index removes a node.
These source intervals show that authentication work remains when collection
has nothing to reclaim. They do not isolate hash, SQL or storage costs.

Across all 44 profiled calls, the whole intervals sum to 625.934134 ms:
612.686335 ms in metadata, 11.008610 ms in owner collection and 2.239189 ms
outside both collectors. These sums combine different checkpoint states and
immediate repeats. They are not repeated observations of one fixed workload.

Every collection call in both executable variants records a 40,392-byte peak
of newly requested live C++ allocations and zero such bytes at return.
The four profiling processes' empty-sample observations range from 186 to
4,372 ns, with zero allocation requests. Neither result establishes a bound
on total node memory or probe latency. Serial run order, reconciliation and
uncontrolled caches also prevent a reliable instrumentation-cost or speedup
estimate from the differences between executable variants.

The [archive](data/private-index-phases-2026-12-03/README.md) retains every
call, first/repeat maxima, exact rational shares, probe observations and
resource records. Its derived summaries were produced only after strict
verification against the signed inputs, qualified sources, executable bytes
and pinned dependencies.

## Regression coverage

The recorder suite checks boundaries, conversion, overflow, wrong order,
incomplete and unwound scopes, nested captures, thread-local separation and
allocation-free observation. The integration suite calls the actual collectors
on empty and genesis-only stores, signed forks, copied leases, released versions,
repeats and reopened state.

Reached failures include an owner allocation failure after marking begins,
metadata workspace allocation failure after owner commit, denied sweeps, commit
vetoes, owner cleanup denial, failed rollback and metadata post-commit metric
failure. The fixtures compare full private node bytes and public state, check
clean retry where allowed and require reopening where the original collectors
latch failure. A completed owner span followed by metadata failure cannot be
reported as a successful combined call. Nested captures can invalidate timing
while the actual store remains usable for a later operation.

These checks cover selected boundaries under the existing single-threaded
collection contract. They do not establish concurrent-collector safety, device
power-loss durability or an independent security assessment.

The exact implementation revision passed all 53 selected suites with GCC
13.3.0 Release in 101.21 seconds and Clang 18.1.3 Debug with address,
undefined-behavior and leak checks in 213.85 seconds. Both configurations
passed the signed 16-block recording and four replay smokes. All 255 cataloged
source files match the frozen revision. The local gates exclude Qt, optional
independent cryptographic interoperability and fuzz targets; the pinned
OpenSSL and SQLite libraries are not sanitizer-instrumented.

## Scope

The follow-up measures existing behavior. Collection remains explicit and may
take longer as live history or retained versions grow. The sampled runs do not
establish a latency bound, constant total memory, physical file shrinking,
automatic maintenance, faster ordinary startup, accepted-history pruning or
production readiness. Detailed observations, raw commands and qualification
records belong in [the phase archive](data/private-index-phases-2026-12-03/README.md).
