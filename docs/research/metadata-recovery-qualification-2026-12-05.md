# Metadata startup and local recovery qualification

The candidate `3cf29bc06e1158c141eae8ae3cc827ce6578c298` passed 98 local
CTest tests with the Qt wallet enabled. A separate bounded regtest diagnostic
completed twelve live historical branch repairs and passed its fixed criteria.
Both runs took place on December 5, 2026, America/New_York. This report records
those measured results; it does not establish release-scale performance or
complete the remaining qualification in [issue #164](https://github.com/cupidthecat/cupidcoin/issues/164).

## Source and build

The test snapshot contained all 892 tracked files, including documentation and
test data. Every file matched its committed Git blob before and after testing.
The [binding](metadata-recovery-qualification-2026-12-05/startup/commit-binding.json)
and compressed [source manifest](metadata-recovery-qualification-2026-12-05/startup/source-manifest.json.gz)
identify the exact inputs. The content manifest SHA-256 is
`75639c84002684705f092f22a6c383a939e84a5630c223808eeddc9924555018`.

The host was an Intel Core i7-13700H with 20 visible logical CPUs under x86_64
WSL2 Linux 5.15.153.1. The build used GCC 13.3.0, CMake 3.28.3, Qt 6.4.2,
OpenSSL 3.5.10 and SQLite 3.54.1. Debug builds and CTest used at most two parallel
jobs. The [environment record](metadata-recovery-qualification-2026-12-05/environment.json)
and [configure log](metadata-recovery-qualification-2026-12-05/startup/configure.log.gz)
retain the relevant settings.

## Local test suite

All 98 selected tests passed in 361.17 seconds, with no failed or skipped tests.
The configuration registered 100 tests; `endpoint_namespace` and
`runtime_namespace` were explicitly excluded because they require the separate
privileged network setup used by hosted validation. All nine Qt wallet groups
ran, including interrupted submissions, snapshot binding, pending replacement,
testnet, offline signing and large wallets. See the
[JUnit result](metadata-recovery-qualification-2026-12-05/startup/full-ctest.xml),
[CTest output](metadata-recovery-qualification-2026-12-05/startup/full-ctest.log)
and [summary](metadata-recovery-qualification-2026-12-05/startup/qualification-summary.json).

The focused runs passed `verified_metadata_restart_cli`,
`restart_metadata_shadow`, `restart_metadata_shadow_integration`, `source_sbom`,
`fee_variability` and `verify_testnet_release`. The complete source export
included the archived data required by the latter fixture checks. The full run
also covered consensus, storage, history archives, branches and reorganizations,
regtest/private-test/testnet wallet paths, networking and mining.

The metadata tests check the
[exact-generation import contract](restart-cache-descriptor.md#verified-metadata-startup-import),
including ordinary startup validation and failed-import rejection. This run
does not measure a startup speedup. Root-authority and owner workspaces still
rebuild, and full history validation remains required. Sanitizers, fuzzing,
independent ML-DSA implementation interoperability and benchmark targets were
disabled in this local configuration; their hosted checks are separate evidence.

## Bounded live branch recovery

The [plan](metadata-recovery-qualification-2026-12-05/recovery/PLAN.md) was fixed
before execution. It used separate 256- and 1,024-block coinbase-only histories,
retained every 32nd historical branch tree and the most recent 32 heights, and
ran two omit/recover/stop/reopen cycles per size. Each cycle offered three new
losing side blocks whose omitted parents were H-65, H-129 and H-193. Each parent
was 31 blocks after a retained ancestor. A loopback archival peer supplied the
missing bodies through the production recovery scheduler.

This diagnostic used indexed metadata, disk-selected state, and the existing
restart-anchor/omitted-body options. It did not enable verified metadata
artifact import during these service cycles. Supported CLI operations performed
all state changes; SQLite queries only observed the state.

Each of the twelve repairs restored 31 bodies and 31 branch trees: 372 of each
across the repeated cycles. Each offered block was accepted and the selected
tip stayed unchanged. Before any full reindex, every cycle compared accepted
records, branch root commitments, selected coins, transaction IDs and retained
body bytes with a separately populated complete reference store. The supported
authenticated collector checked every promised tree before deleting unreachable
garbage, and the remaining materialized nodes matched the reference. Reopen
checks passed; final restoration and full replay reproduced the complete archive
bytes and restart anchors at both sizes. The reference and receiver used the
same implementation.

Measurements come from the [result](metadata-recovery-qualification-2026-12-05/recovery/result.json)
and compressed [raw events](metadata-recovery-qualification-2026-12-05/recovery/events.jsonl.gz).

| History / cycle | Live cycle (s) | Maximum RPC (ms) | Maximum header probe (ms) | Peak RSS (MiB) | RPC / header / resource observations |
| --- | ---: | ---: | ---: | ---: | ---: |
| 256 / 1 | 19.182 | 21.684 | 60.128 | 14.152 | 359 / 124 / 189 |
| 256 / 2 | 19.191 | 14.660 | 60.468 | 14.191 | 359 / 123 / 189 |
| 1,024 / 1 | 19.825 | 25.090 | 60.197 | 19.910 | 359 / 125 / 189 |
| 1,024 / 2 | 19.795 | 56.934 | 119.575 | 19.930 | 345 / 125 / 190 |

All 1,422 authenticated `rpc-info` probes and 497 peer greeting/empty-header-page
probes succeeded. The 757 resource samples covered baseline, repair and idle
phases, with a maximum gap of 104.820 ms. All six service processes exited
cleanly; the slowest receiver stop took 15.744 ms. The
[summary](metadata-recovery-qualification-2026-12-05/recovery/summary.json)
records the binary and final archive hashes, counts and per-cycle measurements.

The criteria remained unchanged throughout the run:

- Every post-ready probe must succeed within 2 seconds, with a 5-second hard
  deadline for the complete request. Failures cannot be erased by later success.
- Each live cycle must finish within 120 seconds; receiver shutdown must finish
  cleanly within 10 seconds.
- Receiver peak RSS must stay within 512 MiB. At each history size, cycle two
  may exceed the first cycle's peak by at most 32 MiB.
- Accepted bytes, live state, root commitments, reopen checks, complete replay
  and final archive agreement must all match.
- The whole diagnostic, including evidence collection, must finish within
  1,200 seconds.

The same-size RSS increases were 40 KiB and 20 KiB. The complete run exited
successfully with a recorded monotonic duration of 104.820 seconds. Its UTC
timestamps span 114.198 seconds. Both final timing fields were refreshed after
evidence collection; the retained evidence does not explain the 9.378-second
clock difference. Both measurements fall below the fixed whole-run bound.

Disk observations had no pass threshold. The largest sampled named receiver
directory was 11.273 MiB; the largest open unlinked regular-file total was
1.481 MiB. These are separate maxima, not a simultaneous total. Receiver process
I/O counters recorded zero physical read bytes in all four cycles. Start load
averages were 0.550/1.125/1.550 and end values were 6.244/2.341/1.906; filesystem
caches and other host activity were uncontrolled.

This small, short, coinbase-only run does not measure signature-heavy repair,
a winning deep fork, sustained selected-tip growth, cold storage, large header
pages, adversarial or slow peers, or independently operated nodes. Probe delays
begin after each request finishes, so this is not a fixed-arrival-rate load test.
Sampling can miss brief file-size peaks. Agreement between two stores using the
same implementation does not provide independent consensus validation or an
external security review. Larger signed histories and longer repeated recovery
remain necessary before judging resource behavior at release scale.

## Reproduction and retained evidence

Run from a checkout containing this report. Use a Linux environment with Qt 6.4
or newer and the pinned libraries built by the measured revision's dependency
scripts. Set `deps` to the directory containing their `openssl` and `sqlite`
installations. The commands export the entire measured tree into a fresh directory.

```sh
candidate=3cf29bc06e1158c141eae8ae3cc827ce6578c298
evidence="$PWD/docs/research/metadata-recovery-qualification-2026-12-05"
qual=$(mktemp -d "${TMPDIR:-/tmp}/cupid-qualification.XXXXXXXX")
deps=/path/to/pinned-dependencies
mkdir "$qual/source"
git archive "$candidate" | tar -x -C "$qual/source"

python3 "$evidence/verify-evidence.py" --source-dir "$qual/source"
cmake -S "$qual/source" -B "$qual/build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_COMPILER=g++ \
  -DOPENSSL_ROOT_DIR="$deps/openssl" -DOPENSSL_USE_STATIC_LIBS=ON \
  -DCMAKE_PREFIX_PATH="$deps/sqlite" -DBUILD_TESTING=ON \
  -DCUPID_QT_WALLET=ON -DCUPID_SANITIZERS=OFF -DCUPID_CRYPTO_INTEROP=OFF \
  -DCUPID_BENCHMARKS=OFF -DCUPID_FUZZING=OFF
cmake --build "$qual/build" --parallel 2
ctest --test-dir "$qual/build" --parallel 2 --output-on-failure \
  -E '^(endpoint|runtime)_namespace$' --output-junit "$qual/ctest.xml"

python3 "$evidence/recovery/qualify_branch_recovery.py" \
  --build-dir "$qual/build" --output-dir "$qual/recovery-evidence" \
  --work-root "$qual"
```

The [standalone recovery harness](metadata-recovery-qualification-2026-12-05/recovery/qualify_branch_recovery.py)
uses explicit regtest and loopback endpoints. Its published version replaces
fixed workstation paths with arguments and omits hostname collection; workload,
monitor checks and thresholds are unchanged. The pre-run monitor and
pre-reindex checks are described in
[REVIEW_NOTES.md](metadata-recovery-qualification-2026-12-05/recovery/REVIEW_NOTES.md).
New timings and generated block hashes need not equal the recorded run.

The original executed plan SHA-256 is
`e10e229ccd85747a47c9bf1d99da17724f8d67e6fe4bd07060bd6dcd609416be`, and the
executed harness SHA-256 is
`502051e9ab3a4affc29ecb2ca3cdafc58986387acb3a1ad77e0f7bc90991b16d`.
[Provenance](metadata-recovery-qualification-2026-12-05/provenance.json) records
original and published hashes. Published text replaces workstation paths and
hostname with named tokens; measurements, timestamps, IDs, commitments and
outcomes are preserved. The 214 command/service stdout and stderr files are in
[command-logs.tar.gz](metadata-recovery-qualification-2026-12-05/recovery/command-logs.tar.gz).
Gzip and tar metadata are deterministic. Original local evidence is preserved.

`verify-evidence.py` checks published hashes, JUnit counts, source binding and raw
recovery events without starting nodes. The optional source argument also checks
all measured files against their SHA-256 and Git blob hashes. The two excluded
namespace tests, platform validation, independently operated trials and external
security review remain outside this local record.
