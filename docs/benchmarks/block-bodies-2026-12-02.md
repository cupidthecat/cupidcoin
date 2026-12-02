# Block-body memory measurements, December 2, 2026

The measured cached-open, full-verification and reindex paths held at most eight
1,952-byte requests, eight 3,309-byte requests and one 43,605-byte request at once.
All three classes returned to zero live allocations after each operation. These
results were identical for histories containing 256 and 1,024 regular blocks.
The positive control detected the expected accumulation when it deliberately
retained every regular block and a canonical byte copy, then detected their
release. Together with the source review, this supports the intended removal of
permanently retained bodies and of an all-body startup vector in these paths.

Total memory still grew with history. The observed executable retained 628,321
C++ requested bytes after opening the smaller fixture and 2,502,248 after the
larger fixture. Headers, work, body digests, undo data and transaction history
remain resident. These measurements do not establish a total node-memory bound.

[Complete raw results](block-bodies-2026-12-02.json) contain every stdout/stderr
capture, parsed result, command, timestamp, fixture identity, artifact hash and
environment record. All 42 invocations exited successfully with empty stderr.
Collection ran from `2026-12-02T05:28:06.110225Z` through
`2026-12-02T05:29:33.068839Z` against source revision
`bd4327d0530b7484c6251b829176254a4b4020a6`.
This revision precedes the owning `CoinView` interface in commit
`423354d0a6d8bf0561e7ba260c3b15c0ec467545`; the measurements describe the
recorded source and binaries, not later revisions.

## Workload and method

The [benchmark](../../benchmarks/block_body_bench.cpp) prepares a new disposable
regtest directory. Block 1 funds one output; block 2 has an empty coinbase and
allows that output to mature under the fixture's two-block maturity setting.
Every later block has an empty coinbase and eight chained one-input/one-output
self-payments signed with ML-DSA-65. Each payment pays a 1,000-unit fee.
The fixture leaves subsequent subsidy and fees unclaimed, which the current
consensus permits. These choices are synthetic test parameters.

Only the last output survives each block. The live UTXO count stays at one, and
each regular block has one spent parent coin and one surviving created coin in
its net delta. Intermediate transaction identifiers remain in history and in
the block's delta. This keeps UTXO growth from obscuring the body measurement
while preserving real signing, validation and disk storage.

| Fixture quantity | 256 regular blocks | 1,024 regular blocks |
| --- | ---: | ---: |
| Stored blocks, excluding genesis | 258 | 1,026 |
| Signed payments and input signatures | 2,048 | 8,192 |
| Live UTXOs | 1 | 1 |
| Transaction-history identifiers | 2,306 | 9,218 |
| Bytes per regular canonical block | 43,605 | 43,605 |
| Witness payload bytes per regular block | 42,088 | 42,088 |
| All canonical block bytes, excluding genesis | 11,163,300 | 44,651,940 |
| Closed SQLite file bytes before sampling | 11,722,752 | 46,768,128 |
| Closed SQLite file bytes after sampling | 11,722,752 | 46,792,704 |

Each profile used one prepared public fixture shared by both executables.
Every invocation was a fresh process. There were three samples each for `open`,
`verify` and `reindex`, for both executables, plus one `retain-control` invocation
per executable/profile: 36 operation invocations, four controls and two fixture
preparations. The ordinary and observed executable order was reversed for the
second sample. All samples ran sequentially.

The generator uses a fresh disposable key and writes no private-key file.
Every measured operation checks the prepared tip, cumulative work, single final
UTXO, transaction-history digest and ordered body-commitment digest. These
checks do not retain a comparison ledger. Cached opens must report zero replayed
blocks; reindex must report full replay. The fixture manifest and logical state
were unchanged across all modes. Reindex rewrites derived SQLite records, so the
physical database hashes changed; the larger file grew by 24,576 bytes. Both
physical versions' sizes and hashes are retained in the raw results.

## Request-size observations

`block_body_alloc_bench` replaces global C++ `new`/`delete` only in that
executable. Its [observer](../../benchmarks/block_body_alloc.hpp) records each
successful request's size and lifetime. Peak resets preserve outstanding
allocations across phases. The observer has allocation/alignment self-checks;
the retained-body control checks its response to the actual benchmark objects.

The classes below match the decoder's fixed public-key and signature buffers
and the fixture's canonical body-buffer length. A requested size is not a type
identity: another allocation of the same size would be included. C `malloc`
allocations, including the linked OpenSSL and SQLite allocators, bypass these
C++ replacements. Observer headers, alignment padding and underlying allocator
overhead are excluded from the requested-byte counts.

| Requested size, bytes | Live count before operation | Peak live count | Peak live requested bytes | Live count/bytes after operation |
| --- | ---: | ---: | ---: | ---: |
| 1,952 | 0 | 8 | 15,616 | 0 / 0 |
| 3,309 | 0 | 8 | 26,472 | 0 / 0 |
| 43,605 | 0 | 1 | 43,605 | 0 / 0 |

Every entry was the same in all 18 primary operation samples in the observed
executable: three modes, three samples and two profiles. The peaks are reported
per class. The benchmark allows up to four records' matching allocations during
an operation and requires no net retained allocations in these classes. A
whole-history decoded or canonical-buffer vector would exceed that allowance
for either measured profile. This is a regression diagnostic for the controlled
fixture, not a general proof about every possible allocation or workload.

## Total C++ and SQLite memory

The following values include every observed C++ request, not only the three size
classes. They are absolute live requested bytes at the phase boundaries and the
maximum during the phase. Each row was identical across its three samples.

| Regular blocks | Operation | Before, bytes | Peak, bytes | After, bytes |
| --- | --- | ---: | ---: | ---: |
| 256 | Cached constructor | 423 | 813,490 | 628,321 |
| 1,024 | Cached constructor | 425 | 3,240,377 | 2,502,248 |
| 256 | Full verification | 628,321 | 1,411,914 | 628,321 |
| 1,024 | Full verification | 2,502,248 | 5,159,761 | 2,502,248 |
| 256 | Reindex constructor | 423 | 789,843 | 628,321 |
| 1,024 | Reindex constructor | 425 | 2,683,640 | 2,502,248 |

The retained increase comes from structures that this change leaves resident,
including both copies of transaction identifiers in ledger history and per-block
deltas. Full verification temporarily builds a second chain's metadata and
ledger for comparison. Cached restoration also reconstructs expected ledger
state. None of those structures is covered by a claim that historical bodies
are discarded.

SQLite statistics were enabled before initialization. Its
[memory-used/high-water interfaces][sqlite-memory] count SQLite allocator use,
including SQLite's own overhead but excluding underlying allocator overhead.
The high-water mark was reset immediately before each measured phase. All three
samples, in both executables, produced these values:

| Regular blocks | Operation | Before, bytes | Peak, bytes | After, bytes |
| --- | --- | ---: | ---: | ---: |
| 256 and 1,024 | Cached constructor | 0 | 8,789,064 | 8,745,360 |
| 256 and 1,024 | Full verification | 8,745,360 | 8,789,072 | 8,745,368 |
| 256 | Reindex constructor | 0 | 8,827,744 | 8,749,496 |
| 1,024 | Reindex constructor | 0 | 8,829,280 | 8,749,496 |

These observed SQLite values are not a hard cache or node-memory limit. Its
[statistics configuration][sqlite-config] also matters when repeating the
measurement with a different build.

## Process memory and elapsed time

The ordinary executable has no replacement allocation functions. Its Linux
`smaps_rollup` RSS observations below are in MiB, where one MiB is 1,048,576
bytes. Values are medians with minimum and maximum in parentheses, from three
fresh processes for each row. The high-water column is the separately reported
`VmHWM` from `/proc/self/status`; it is a process-lifetime value, not an isolated
phase peak.

| Regular blocks | Operation | RSS before, MiB | RSS after, MiB | Reported VmHWM after, MiB |
| --- | --- | --- | --- | --- |
| 256 | Cached constructor | 7.609 (7.578..7.809) | 17.867 (17.840..18.062) | 17.852 (17.824..18.047) |
| 1,024 | Cached constructor | 7.680 (7.586..7.781) | 20.555 (20.520..20.762) | 20.391 (20.355..20.598) |
| 256 | Full verification | 18.172 (18.012..18.184) | 18.895 (18.734..18.906) | 18.957 (18.797..18.969) |
| 1,024 | Full verification | 20.746 (20.648..20.789) | 22.773 (22.688..22.785) | 22.879 (22.793..22.891) |
| 256 | Reindex constructor | 7.781 (7.770..7.820) | 18.105 (18.105..18.125) | 18.023 (18.023..18.043) |
| 1,024 | Reindex constructor | 7.691 (7.594..7.691) | 20.152 (20.137..20.164) | 20.035 (20.020..20.047) |

The raw kernel values are preserved even where `VmHWM` is below the adjacent
`smaps_rollup` RSS reading. These are separate reads and accounting interfaces;
the [kernel documentation][linux-proc] describes asynchronous RSS accounting in
the status information and the page-table-based `smaps` view. The high-water
figures therefore cannot substitute for the allocation observer's phase peaks.
RSS also includes mappings, stacks, allocator retention and library memory.
Instrumented-process RSS appears in the raw JSON but includes the observer's
extra headers and padding.

The ordinary executable's phase timings were:

| Operation | 256 regular blocks, ms | 1,024 regular blocks, ms |
| --- | --- | --- |
| Cached constructor | 177.022 (148.882..178.317) | 575.463 (557.852..584.455) |
| Full verification | 595.237 (587.577..647.998) | 2,393.916 (2,339.652..2,465.735) |
| Reindex constructor | 646.257 (626.398..742.046) | 2,442.252 (2,316.495..2,537.854) |

Cached-constructor timing includes node construction, database/cache checks and
the full historical body scan. Full verification starts after a cached open and
includes complete validation of the stored history. Reindex timing covers the
reindex constructor, including validation and durable derived-state rebuilding.
Post-operation identity/state checks, process-memory reads, JSON reporting and
node destruction are outside those timers. Destruction has its own raw phase.
The positive-control timer includes its body-shape checks.

Preparation was a separate process per profile. Its externally measured wall
time was 4,978.369 ms for 256 blocks and 19,466.143 ms for 1,024 blocks. That
scope includes process/library initialization, key generation, signing, mining,
validation, durable writes, final checks, node close/checkpoint, manifest writing
and reporting. It is not an isolated mining or database-throughput measurement.

The benchmark uses `steady_clock` for phase timing; the collector uses Python's
monotonic `perf_counter_ns` for process duration. UTC interval lengths differ
from those monotonic durations by about 1.765 seconds in records 22 and 31.
The UTC timestamps are retained unchanged, and no elapsed-time table uses UTC
subtraction.

## Positive controls and allocator retention

One control per executable/profile retained all regular decoded blocks and one
exact-length canonical byte copy per block. The observed executable measured:

| Regular blocks | 1,952-byte live requests while held | 3,309-byte live requests while held | 43,605-byte live requests while held | All three classes after release |
| --- | ---: | ---: | ---: | ---: |
| 256 | 2,048 | 2,048 | 256 | 0 |
| 1,024 | 8,192 | 8,192 | 1,024 | 0 |

Total observed C++ live requested bytes rose from 628,321 to 23,159,649 in the
smaller control and from 2,502,248 to 92,627,560 in the larger control. Releasing
the retained vector returned each total exactly to its pre-control value.
Both controls passed the count and release checks.

Ordinary-executable control RSS, from one invocation per profile, was:

| Regular blocks | Before holding copies, MiB | While held, MiB | After release, MiB |
| --- | ---: | ---: | ---: |
| 256 | 17.980 | 39.453 | 39.445 |
| 1,024 | 20.398 | 106.012 | 106.012 |

The observed executable showed the same distinction within its own process:
in the larger control, live C++ requested bytes returned to 2,502,248 while RSS
changed only from 114,397,184 to 114,384,896 bytes after release. Freed C++
objects do not require the underlying allocator to return resident pages
immediately. This is why the report separates allocation lifetimes from RSS.

## Provenance and reproduction

The host exposed 20 logical CPUs from an Intel Core i7-13700H to x86-64 WSL2,
Linux `5.15.153.1-microsoft-standard-WSL2`, with glibc 2.39. GCC 13.3.0 compiled
the Release configuration (`-O3 -DNDEBUG`) without sanitizers. OpenSSL 3.5.10
and SQLite 3.54.1 were linked statically. Fixtures resided under `/tmp` on guest
ext4; source and executables were on the Windows-mounted filesystem. The full
integration and small smoke gates had passed before collection.

The closed database was read completely for SHA-256 before each profile's
samples. OS caches were not evicted, and there was no CPU affinity, frequency
control or isolated host. Three samples on one machine describe these runs;
they are not population estimates. The source, binaries and dependency archives
below were unchanged between the beginning and end of collection. Concurrent
working-tree changes were documentation edits, recorded in the raw JSON.

| Artifact | SHA-256 |
| --- | --- |
| `benchmarks/block_body_bench.cpp` | `98c49f80542fc3a310194999da9438a9d41645d8965badc7560fc51311c000f5` |
| `benchmarks/block_body_alloc.hpp` | `8b8ea86cc2e2728beca4ea0f487267c037e555c5ad5773088f0ea36e831bd12c` |
| `contrib/check-block-body-bench.py` | `44b5b0dd06719b633e17eca4e22ade1acec94443e1b080ce0d60b0d2445b707b` |
| `CMakeLists.txt` | `5b653f60499b510a70dfd1427fbee89bb9a2109c99272dd8fa2f38aa0984b058` |
| `build-gcc/block_body_bench` | `caa3c96a45029c0018fd057cdee041eee3176fdf0188bcaae0c2228488a2790a` |
| `build-gcc/block_body_alloc_bench` | `8668fb344c186987424842b0d95ac5a9279c70b107c3c8847bc1a987493b7c1a` |
| Linked `libcrypto.a` | `35beb56bfdbae155eb98368f3ac1cce79fc29a269ee36027c18d36057fc6bd87` |
| Linked `libsqlite3.a` | `231a901ebb8d1005a4ea582fbf19cf77e6416ea2c60d9dbc58f2ce099fa48b43` |
| 256-block fixture manifest | `8260679cd5116f20f8c4223c735cfa0b7f5a33b0fbafb8bfd2b2c66fba777686` |
| 1,024-block fixture manifest | `71ae60cb575a19a43897c6e0272d23db379b1f92d022d3b2eb7c7cefb370a6de` |
| Raw results JSON | `84383fa9ef49ef8cac812e907e08adcbb8919f2c4b36ef1c1fca28fffc4dfcda` |

The manifest text, tagged SHA3-384 commitment, tip, work, logical-state digests,
file sizes and before/after database hashes are included in the raw JSON.
Regenerating a fixture uses a fresh key and randomized signatures, so its byte
hashes will differ while its shape and checks remain reproducible.

In a checkout of the recorded revision, build both targets with the pinned
dependencies. The example assumes they are installed under `.deps`; the exact
paths used in this run are in the raw JSON's build flags.

```sh
cmake -S . -B build-gcc -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++ \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite" -DCUPID_BENCHMARKS=ON
cmake --build build-gcc --target block_body_bench block_body_alloc_bench -j4
python3 contrib/check-block-body-bench.py \
  build-gcc/block_body_bench build-gcc/block_body_alloc_bench

body_fixture_root=$(mktemp -d /tmp/cupid-body-repeat-XXXXXX)
body_revision=bd4327d0530b7484c6251b829176254a4b4020a6
body_source_sha=98c49f80542fc3a310194999da9438a9d41645d8965badc7560fc51311c000f5
for body_blocks in 256 1024; do
  body_fixture="$body_fixture_root/blocks-$body_blocks"
  ./build-gcc/block_body_bench --mode prepare --directory "$body_fixture" \
    --blocks "$body_blocks" --spends 8 --source-revision "$body_revision" \
    --source-sha256 "$body_source_sha" > "prepare-$body_blocks.json"
  sha256sum "$body_fixture/chainstate.sqlite" "$body_fixture/block-body-bench.txt" \
    > "fixture-$body_blocks.sha256"
  for body_sample in 1 2 3; do
    body_order=(block_body_bench block_body_alloc_bench)
    if [ "$body_sample" = 2 ]; then
      body_order=(block_body_alloc_bench block_body_bench)
    fi
    for body_mode in open verify reindex; do
      for body_exe in "${body_order[@]}"; do
        ./build-gcc/"$body_exe" --mode "$body_mode" --directory "$body_fixture" \
          --source-revision "$body_revision" --source-sha256 "$body_source_sha" \
          > "$body_blocks-$body_exe-$body_mode-$body_sample.json"
      done
    done
  done
  for body_exe in block_body_bench block_body_alloc_bench; do
    ./build-gcc/"$body_exe" --mode retain-control --directory "$body_fixture" \
      --source-revision "$body_revision" --source-sha256 "$body_source_sha" \
      > "$body_blocks-$body_exe-control.json"
  done
done
```

The loop is Bash syntax. The original collector additionally captured UTC
timestamps, monotonic process durations, stderr, environment and before/after
artifact hashes; all of those records are preserved in the linked JSON.

Startup still scans every historical body. Ledger history, headers and undo
records remain resident, full verification constructs comparison state, and a
deep reorganization can still collect a large transaction-candidate vector.
Maximum-sized blocks, large UTXO sets, nonempty mempools, competing branches,
network traffic, crash recovery and production mining difficulty were outside
this workload. No historical before/after speedup, release reproducibility,
long-duration capacity or total-memory bound is established here.

[sqlite-memory]: https://www.sqlite.org/c3ref/memory_highwater.html
[sqlite-config]: https://www.sqlite.org/c3ref/c_config_covering_index_scan.html#sqliteconfigmemstatus
[linux-proc]: https://docs.kernel.org/filesystems/proc.html
