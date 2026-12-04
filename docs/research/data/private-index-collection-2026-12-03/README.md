# Private-index collection evidence

This archive compares explicit private-index collection with collection disabled.
Both modes replay the same recorded, signed blocks in fresh processes. The
[benchmark](../../../../benchmarks/private_index_collection_bench.cpp) uses a
disposable regtest profile with coinbase maturity one, alternates two test owners,
and spends the complete previous UTXO set in every block after the first. One
coin remains at height one; two remain thereafter. The transaction-ID history
and accepted block metadata continue to grow.

The fixture pays a fixed 2,000-unit fee and returns it through coinbase. This keeps
both outputs positive even after the subsidy reaches zero. A manual ledger checks
the exact input set, outputs, subsidy, fee, coin count and history count. A
separately validated resident Chain and the combined disk-selected/indexed Node
must agree with it. These checks share the production codec and cryptographic
primitives; they are not an independent implementation of the protocol.

The archive supports the remaining storage work tracked in
[issue #151](https://github.com/cupidthecat/cupidcoin/issues/151) and its parent,
[issue #3](https://github.com/cupidthecat/cupidcoin/issues/3). It does not establish
mainnet readiness, an independent security audit, a total disk bound, or a limit
on collection latency for other workloads.

## Recorded results

The measurement used benchmark revision
40916c19b984c8654da11f1278bba14a51fc35f1, GCC Release, OpenSSL 3.5.10 and SQLite
3.54.1 on the recorded x86-64 WSL host. It ran from 2026-12-04 03:18:14 to
03:18:34 UTC. Each size has one signed fixture and one fresh process per replay
mode, with a checkpoint at height one, every 64 blocks, and the final height.
The two sizes were recorded separately; exact-input comparisons apply within
each size. All seven captured commands exited zero with empty stderr.

The final observations were:

| Blocks | Mode | Owner nodes | Metadata nodes | Owner logical page bytes | Metadata logical page bytes | Owner / metadata reusable bytes |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 256 | Off | 766 | 4,568 | 217,088 | 1,130,496 | 0 / 0 |
| 256 | Collect | 3 | 1,535 | 61,440 | 716,800 | 53,248 / 163,840 |
| 1,024 | Off | 3,070 | 22,407 | 872,448 | 5,378,048 | 0 / 0 |
| 1,024 | Collect | 3 | 6,143 | 61,440 | 2,240,512 | 53,248 / 405,504 |

All recorded pages are 4,096 bytes. Reusable pages are part of the logical page
extent; they are not additional storage. The retained metadata count grows as
6N−1 in this workload. Collection removes obsolete paths while preserving that
live history.

The five and seventeen checkpoints produced ten and thirty-four collection
calls respectively, including the immediate repeat at each checkpoint. Every
repeat removed zero nodes. The largest observed first/repeat pauses were
7.672537 / 6.708128 ms at 256 blocks and 36.794599 / 34.349027 ms at 1,024
blocks. Both 1,024-block maxima occurred at height 960; its final first/repeat
pauses were 35.102744 / 32.045156 ms. These are observed pauses from single
replays, not a statistical comparison or a latency bound.

| Observation across collection calls | 256 blocks | 1,024 blocks |
| --- | ---: | ---: |
| Peak live requested C++ bytes | 40,392 in every call | 40,392 in every call |
| Maximum process-global SQLite heap bytes | 6,294,768 | 10,716,232 |
| SQLite heap high-water minus entry value | 232,496–331,864 | 232,496–331,864 |
| Maximum SQLite page-cache overflow bytes | 5,381,720 | 9,741,256 |
| Maximum tracked temporary-database extent | 0 | 2,240,512 |
| Maximum tracked rollback-journal extent | 562,760 | 1,765,232 |
| Maximum simultaneous temporary-plus-journal extent | 562,760 | 4,005,744 |
| Maximum simultaneous extent of all tracked files | 9,009,392 | 26,837,936 |

The scoped C++ counter recorded 23–27 successful allocation requests and
41,846–42,580 requested bytes per call, with zero owned bytes left at return.
Configured SQLite page-cache usage was zero throughout; the overflow and heap
counters describe different allocation categories and their peaks must not be
added. Current connection-cache snapshots and their cumulative pager-write
counts are retained in the raw rows and comparison JSON.

The SQL page extent and VFS file length are separate observations. For example,
the 256-block collected metadata database reported 716,800 logical page bytes
while the VFS temporary-file extent was zero. At 1,024 blocks with collection
off, metadata reported 5,378,048 logical page bytes while the tracked temporary
extent was 5,361,664 bytes. The final metadata collection also increased its
logical page count from 152 to 175 at 256 blocks and from 512 to 547 at 1,024
blocks while freeing nodes. None of these figures establishes physical file
shrinking. RAM journals are outside the VFS measurement.

Each index showed three net freelist-decrease events at 256 blocks and fifteen
at 1,024 blocks. The summed decreases were 38 / 103 pages for owner / metadata
at 256 blocks and 187 / 490 at 1,024 blocks. These are interval observations of
reuse, not counts of distinct physical pages. Fourteen of the fifteen owner
reuse intervals and eleven metadata intervals at 1,024 blocks needed no logical
page growth.

Final process-lifetime peak RSS was 18,329,600 / 18,677,760 bytes for off /
collect at 256 blocks and 25,571,328 / 24,780,800 at 1,024 blocks. This includes
the input, resident oracle, manual ledger, verification, reopen work and the
1,057,192-byte fixed VFS observer. It does not isolate Node or collector memory.
The complete observations and derived ranges are in [comparison.json](comparison.json);
[environment.json](environment.json) retains the start contexts and configurations.

## Qualification and provenance

The production implementation was qualified at
1faee1546e511a0e518fd0f0726521a15dfeac64. All 49 selected CTest entries passed
under fresh GCC Release in 99.70 seconds and fresh Clang Debug with
AddressSanitizer, UndefinedBehaviorSanitizer and leak detection in 204.99 seconds.
Both compiler manifests contain the same 251 source files.

The later benchmark instrumentation was qualified at
40916c19b984c8654da11f1278bba14a51fc35f1. Its fresh GCC and Clang builds each
passed the observer CTest entry, standalone VFS self-check and signed 16-block
record/off/collect smoke. The observer CTest totals were 0.03 and 0.05 seconds.
Both manifests contain the same 252 source files. Relative to the core
qualification, the only source-manifest differences are CMakeLists.txt, the
benchmark source and its new VFS header. Files under src, include and tests are
unchanged.

Two earlier failures are retained under provenance. The first GCC launcher used
a nonexistent OpenSSL lib64 path and exited before configuration or compilation;
the successful run used lib/libcrypto.a. The initial development observer fixture
compiled but failed to open a raw VFS handle. Its corrected development run and
the later frozen benchmark qualifications passed. Historical observer source
hashes are retained as recorded provenance; no matching old source snapshot is
claimed. [validation-summary.json](validation-summary.json) links these outcomes
to the raw evidence.

## Whitepaper build and review

The [47-page whitepaper](../../../whitepaper.pdf) was built twice with cached
Tectonic 0.17.0 resources and SOURCE_DATE_EPOCH=1796256000. Both outputs are
295,562 bytes and byte-identical; the published PDF matches the first build.
The TeX source hash is unchanged from the pre-build record. The fixed epoch is
2026-12-03 00:00:00 UTC and sets reproducible metadata; it is not the execution
time of these builds.

| Artifact | SHA-256 |
| --- | --- |
| TeX source | b9f9761a77785d6008a7d1aa7f187a482965b1aecbbfde85ddf71964a768e3fb |
| Both compiled PDFs and published PDF | 46cd0f3f672ddab3423891a454daa065976d8cf67a572657a9e09983706e82de |

Both compile-output and final TeX logs are retained under paper/final-a and
paper/final-b, with their pdfinfo output. They contain no reported warnings,
errors, undefined references or citations, missing glyphs, or overfull/underfull
boxes. Tectonic's auxiliary-file reruns and microtype's generic protrusion
settings for two font families are informational messages.

The render report compares the new 47-page PDF with the previous 45-page PDF
and identifies 37 changed pages. The development agents inspected all of those
pages in contact sheets, with additional full-page views recorded in
[paper/provenance.json](paper/provenance.json). The combined coverage was pages
6, 8, 10, 11, 13, 14 and 17–47. No blocking visual defect or further change was
reported. This is an internal visual and evidence-consistency review, not an
independent professional security review.

The archive includes the exact build and rendering scripts, version record,
source/PDF hash catalogs and render report. It does not duplicate PDFs or PNG
pages. The render script originally ran before the new PDF replaced the
repository's previous PDF; its baseline comparison records that sequence.
Byte reproducibility was demonstrated twice in the same cached environment.
Cross-platform PDF reproducibility was not established.

## Files and completion evidence

The retained cases are 256 and 1,024 blocks:

| Path | Contents |
| --- | --- |
| fixtures/256.bin.gz, fixtures/1024.bin.gz | Exact recorded signed inputs, compressed with gzip. |
| runs/CASE-record.jsonl | One completed recording result, including the final public-state identity. |
| runs/CASE-off.jsonl | Replay with private-index collection disabled. |
| runs/CASE-collect.jsonl | Replay with explicit collection at the recorded checkpoints, followed by an unchanged repeat collection. |
| runs/CASE-VARIANT.exit.txt | Process exit status; verification requires zero. |
| runs/CASE-VARIANT.stderr.txt | Process stderr; verification requires an empty file. |
| runs/vfs-self-check.jsonl, .exit.txt, .stderr.txt | Completed observer checks and process status, required by final metric verification. |
| SHA256SUMS | Hashes of every retained archive file except the manifest itself; required for final verification. |
| fixture-manifest.json | Signed and compressed fixture byte counts and hashes; required for final verification. |
| comparison.json, environment.json, validation-summary.json | Derived observations, recorded environment and qualification outcomes. |
| core-gcc-*, core-clang-*, bench-gcc-*, bench-clang-* | Raw qualification logs, JUnit XML, LastTest logs, configurations and normalized hash catalogs. |
| provenance/ | Original absolute-path catalogs, smoke inputs/results and the earlier failed/corrected attempts. |
| paper/ | Whitepaper compile/TeX logs, pdfinfo, version, render report and recorded visual-review coverage. |
| commands/ | Exact qualification, measurement and archive-assembly scripts. |
| verification-roots.json | Explicit source and binary directories used for local full-manifest verification. |
| Other SHA-256 manifests, when supplied | Fixture, source, executable or dependency identities. |

CASE is the block count. VARIANT is record, off or collect. Each replay's start
row records its interval; the verifier derives the required checkpoint sequence
from that value. It does not assume that an interval is 64 or 128. Both modes must
use identical intervals, checkpoint heights, compiler/build/dependency context,
VFS observer context, page sizes, cache settings and auto-vacuum modes. Index
settings must also remain fixed throughout each replay.

A replay is complete only when its exit status is zero and its final complete row
confirms the entire input, final state and reopened state. Checkpoint rows emitted
before a later failure remain partial evidence. The verifier requires the exact
row sequence, rejects duplicate JSON keys, and checks every shared checkpoint
identity across the two modes.

## Verify the retained evidence

Python 3.10 or later and its standard library are sufficient:

    python3 -B docs/research/data/private-index-collection-2026-12-03/verify.py --self-test
    python3 -B docs/research/data/private-index-collection-2026-12-03/verify.py --require-observed-metrics

Final evidence uses --require-observed-metrics. It requires the enabled VFS
observer, all checkpoint extents, non-null temporary-file and journal aliases,
all three SQLite status-counter triples, and a successful VFS self-check.
Omitting an entire measurement family cannot turn a final-evidence failure into
success. The default metric
mode also accepts earlier logs that explicitly leave these measurements
unavailable. SHA256SUMS and fixture-manifest.json are required unless
--allow-incomplete-manifests is explicitly supplied for early local evidence;
that exception is not final archive qualification.

The self-test uses small synthetic frames and logs. It does not mine blocks, sign
transactions or operate a node. Its frames are not claimed to be a valid chain.
The negative controls damage completion, identities, consumed-frame commitments,
digests, collection counts, SQL page accounting, allocation counters and fixture
framing. A rejected control must raise the verifier's own evidence error.
The separate benchmark self-check uses actual VFS operations and a synthetic
backend for reached failure cases. Its retained result must show overlapping
file extents, a reset baseline, distinct simultaneous and summed maxima,
unlink/recreation, size hints, chunk rounding, closed PERSIST journals, and
preserved return codes for all seven observation failures. It also checks that
the raw observer operations allocate no C++ storage and that SQLite's memory
counter sees and releases a known allocation.

The archive verifier independently checks the decompressed SHA-256, header and
transaction-frame boundaries, sequential block-header identities, and the
SHA3-384 commitment to every consumed block prefix. It compares every checkpoint
between modes and both final identities with the recording. It also checks:

- The fixture's one-then-two live-coin shape and growing history.
- Exactly 2n−1 retained owner nodes and 6N−1 metadata nodes after collection,
  where n is the live coin count and N is the accepted block count in this
  straight-chain workload.
- One verified owner root and three distinct current metadata root descriptors.
- Zero removals by the unchanged repeat collection.
- Collection reports against the separately observed node, page and free-page
  counts, including exact byte products and reported differences.
- Allocation-counter relationships and nondecreasing process-lifetime peak RSS.
  This implementation allocates a fixed metadata traversal buffer on each
  collection; an all-zero allocation record is therefore rejected.
- VFS endpoint and simultaneous-peak relationships when those observations are
  present. An unobserved temporary-file or journal peak remains null.
- SQLite heap, page-cache overflow and page-cache usage peaks against their
  before/after values when the enhanced observer is enabled. The verifier does
  not add independent peaks together.

The Python verifier does not verify ML-DSA signatures or reexecute consensus.
Those checks occur in the benchmark's recording and replay processes. Matching
hashes establish agreement with the retained bytes and supplied manifests; they
do not authenticate who produced an archive.

An alternate results directory can be supplied as the first argument. Use
--cases only when checking a deliberately smaller reproduction or smoke fixture:

    python3 -B path/to/verify.py /absolute/results --cases 256 1024

Source and binary manifests are checked against explicitly supplied directories.
The core qualification and later benchmark instrumentation may have different
source revisions. Map each manifest to its own matching checkout or build:

    python3 -B path/to/verify.py /absolute/archive \
      --source-root core-source-sha256.txt=/absolute/core-checkout \
      --source-root benchmark-source-sha256.txt=/absolute/benchmark-checkout \
      --binary-root gcc-binary-sha256.txt=/absolute/gcc-build

These manifest names are examples; use the names retained in the archive.
Manifests use the standard SHA-256 line format with relative file paths.
A plain directory is accepted when exactly one manifest of that kind exists.
Without a matching directory, the verifier reports that it parsed the catalog
but did not check its files. It does not silently count those files as verified.
The optional --check-dependencies switch also hashes recorded dependency paths,
which can be absolute paths from the qualifying environment.

The source-archive catalogs use relative tar filenames and separate source-root
mappings to the directory containing those tar files. Their raw absolute-path
catalogs are retained under provenance. The two source tar files are not
duplicated in this archive. The measurement binary catalog is normalized to the
qualified GCC executable name after checking that its digest matches. The
signed fixtures use gzip level nine, zero modification time and no embedded
filename; both raw and compressed hashes and byte counts are recorded.

## Reproduce the comparison

Use the source revision and dependency identities retained with the archive.
Build the benchmark with the same intended configuration before collecting
performance evidence. A typical Linux configuration is:

    cmake -S "$CUPID_COLLECTION_SOURCE" -B "$CUPID_COLLECTION_BUILD" -G Ninja \
      -DCMAKE_BUILD_TYPE=Release -DCUPID_BENCHMARKS=ON \
      -DCUPID_QT_WALLET=OFF -DCUPID_SANITIZERS=OFF \
      -DOPENSSL_ROOT_DIR="$CUPID_COLLECTION_OPENSSL" -DOPENSSL_USE_STATIC_LIBS=TRUE \
      -DCMAKE_PREFIX_PATH="$CUPID_COLLECTION_SQLITE"
    cmake --build "$CUPID_COLLECTION_BUILD" -j2 --target private_index_collection_bench

Set the variables to explicit local paths. The benchmark needs Linux facilities
used by the existing node and measurement code. Build logs, executable hashes,
compiler versions, dependency hashes and the exact source manifest belong with
the reproduction. A differently configured executable can produce different
performance measurements even when it reaches identical protocol state.

To compare against the archived signed inputs, decompress them rather than
recording replacements. Fixed test seeds do not make randomized signatures
byte-identical. The following Bash recipe preserves process status and runs each
replay serially; it assumes CUPID_COLLECTION_ARCHIVE, CUPID_COLLECTION_BUILD and
a new CUPID_COLLECTION_OUTPUT directory have been chosen:

    set -euo pipefail
    test ! -e "$CUPID_COLLECTION_OUTPUT"
    mkdir -p "$CUPID_COLLECTION_OUTPUT/fixtures" "$CUPID_COLLECTION_OUTPUT/runs"
    cp "$CUPID_COLLECTION_ARCHIVE/fixture-manifest.json" "$CUPID_COLLECTION_OUTPUT/"
    set +e
    "$CUPID_COLLECTION_BUILD/private_index_collection_bench" vfs-self-check \
      > "$CUPID_COLLECTION_OUTPUT/runs/vfs-self-check.jsonl" \
      2> "$CUPID_COLLECTION_OUTPUT/runs/vfs-self-check.stderr.txt"
    status=$?
    set -e
    printf '%s\n' "$status" > "$CUPID_COLLECTION_OUTPUT/runs/vfs-self-check.exit.txt"
    test "$status" -eq 0
    for case_id in 256 1024; do
      cp "$CUPID_COLLECTION_ARCHIVE/fixtures/$case_id.bin.gz" \
        "$CUPID_COLLECTION_OUTPUT/fixtures/$case_id.bin.gz"
      gzip -dc "$CUPID_COLLECTION_ARCHIVE/fixtures/$case_id.bin.gz" \
        > "$CUPID_COLLECTION_OUTPUT/fixtures/$case_id.bin"
      for suffix in jsonl exit.txt stderr.txt; do
        cp "$CUPID_COLLECTION_ARCHIVE/runs/$case_id-record.$suffix" \
          "$CUPID_COLLECTION_OUTPUT/runs/$case_id-record.$suffix"
      done
      for mode in off collect; do
        interval=$(python3 -c 'import json,sys; print(json.loads(open(sys.argv[1]).readline())["interval"])' \
          "$CUPID_COLLECTION_ARCHIVE/runs/$case_id-$mode.jsonl")
        set +e
        "$CUPID_COLLECTION_BUILD/private_index_collection_bench" replay \
          "$CUPID_COLLECTION_OUTPUT/fixtures/$case_id.bin" "$mode" "$interval" \
          > "$CUPID_COLLECTION_OUTPUT/runs/$case_id-$mode.jsonl" \
          2> "$CUPID_COLLECTION_OUTPUT/runs/$case_id-$mode.stderr.txt"
        status=$?
        set -e
        printf '%s\n' "$status" > "$CUPID_COLLECTION_OUTPUT/runs/$case_id-$mode.exit.txt"
        test "$status" -eq 0
      done
    done
    (
      cd "$CUPID_COLLECTION_OUTPUT"
      sha256sum fixture-manifest.json fixtures/* runs/*
    ) > "$CUPID_COLLECTION_OUTPUT/SHA256SUMS"
    python3 -B "$CUPID_COLLECTION_ARCHIVE/verify.py" "$CUPID_COLLECTION_OUTPUT" \
      --require-observed-metrics

The copied record row identifies the original recording process; it is not a
claim that the reproduction recorded a new fixture. To create a separate new
dataset, use the benchmark's record FILE BLOCKS command, retain its JSONL,
stderr and exit status, then replay that one file in both modes. The record
command refuses an existing destination.

## Measurement limits

Collection runs synchronously on the node owner. The combined pause times the
public maintenance call, including allocation and VFS hooks reached within it.
Observer setup, SQLite counter resets and final counter reads are outside that
pause. Parsing, block validation, the resident reference Chain, manual
reconciliation, SQL observation queries and output formatting are also outside
it. Full reconciliation and read-only queries warm the indexes before collection;
no OS cache eviction is performed.

The [allocation counter](../../../../benchmarks/private_index_collection_alloc.hpp)
measures successful ordinary and aligned C++ requests made during that call.
It excludes previously retained objects, allocation headers, alignment padding,
stack storage, and C allocations in SQLite and OpenSSL. Its peak is not total
heap usage. The workload uses one thread; it does not measure cross-thread
ownership.

RSS is the Linux process-lifetime high-water value. It includes the Node,
resident oracle, manual ledger, fixture buffers, allocator retention and reopen
work. It is not isolated Node RSS, and it cannot identify which component caused
a peak. SQLite cache observations describe current connection caches and
cumulative pager writes; they are not cache peaks or physical device-write
counts.

SQLite heap bytes, page-cache overflow bytes and configured page-cache usage
are separate process-global current/high-water counters. Their measurement
windows bracket the maintenance call and include the current baseline.
Their peaks cannot be added together. These observations cover all SQLite
connections in the process and do not measure the complete process heap.

Page count multiplied by page size describes the logical main-file extent.
Freelist pages are available for reuse. Their presence does not prove that the
filesystem released allocated blocks or that the file shrank. When a run includes
VFS observations, those values describe tracked logical file extents and their
simultaneous peaks. RAM journals, shared-memory files, filesystem allocation and
device writes are outside that measure.

Accepted block metadata and transaction history remain live and continue to
grow. Only the current public Node roots are retained in this workload; copied
historical Chains and speculative forks have separate correctness tests. These
runs do not measure automatic scheduling, concurrent access, physical
compaction, pruning, or arbitrary retained-snapshot workloads. No automatic
collection or file-shrink behavior is established by this archive.
