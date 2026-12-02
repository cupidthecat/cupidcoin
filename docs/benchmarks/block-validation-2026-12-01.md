# Sparse block validation measurements

Measured on December 1, 2026, from [source revision a0eccc2a8a0b717482639167f56315062212f427](https://github.com/cupidthecat/cupidcoin/commit/a0eccc2a8a0b717482639167f56315062212f427). The [raw JSON](block-validation-2026-12-01.json) retains every timing and allocation sample, block identifiers, source labels and machine details. This compares the current sparse and materialized APIs, which share one validator. It is not a measurement of two historical node versions.

## Environment and workload

The run used GCC 13.3.0 in Release mode, C++20, OpenSSL 3.5.10, and an Intel Core i7-13700H under x86-64 WSL2 (Linux 5.15.153.1-microsoft-standard-WSL2). The guest reported 20 hardware threads. CPU affinity, frequency, scheduling, background work and cache state were not controlled. Sanitizers were disabled for timing. A separate Clang 18.1 ASan/UBSan run passed six small benchmark cases.

Two fixed blocks are validated against six synthetic parent states. Coin counts are 1,000, 10,000 and 100,000; each is paired with every equal or larger history-ID count. Parent coins have positive bounded amounts, valid owners and matching history identifiers. A fixed eleven-header ancestry window ends at height 1,000. These containers are generated directly, rather than reconstructed by replaying historical transactions.

The coinbase-only block is 239 bytes and produces one coin and one history identifier. The 11,095-byte signed block contains a coinbase and two chained, single-input ML-DSA-65 spends. Its net delta removes one parent coin, retains two new outputs, and introduces three history identifiers. The intermediate output is spent within the block and appears in neither net coin map. Keys, signatures and proof of work are generated before measurement.

Each case has three warmup pairs followed by fifteen timing samples per API. The first API alternates between samples. Timing covers the validation call and allocation of its returned value; it excludes setup, signing, mining, correctness comparisons and destruction of the returned result. Every result is checked against an independently assembled expected delta or complete ledger outside the timed interval. A reference ledger remains resident during both variants.

Allocation measurements use fifteen separate untimed calls per variant. Benchmark-local `new`/`delete` replacements count successful C++ allocation requests on the calling thread, with counters disabled during timed calls. They use `malloc`, `posix_memalign` and `free`. The figures exclude direct C allocations, OpenSSL's C allocations, allocator overhead, frees, live bytes and resident-set size. A scalar, array and aligned-allocation self-check runs before measurement.

## Observed results

The run produced 360 timing samples and 360 separate allocation samples across twelve cases. All returned deltas and ledgers matched their expected values.

| Parent coins | History IDs | Block | Sparse median, µs | Materialized median, µs |
| ---: | ---: | --- | ---: | ---: |
| 1,000 | 1,000 | Coinbase only | 13.626 | 80.066 |
| 1,000 | 1,000 | Two signed spends | 693.672 | 756.559 |
| 1,000 | 10,000 | Coinbase only | 25.142 | 1,078.040 |
| 1,000 | 10,000 | Two signed spends | 453.596 | 918.855 |
| 1,000 | 100,000 | Coinbase only | 37.223 | 11,877.526 |
| 1,000 | 100,000 | Two signed spends | 472.052 | 9,497.642 |
| 10,000 | 10,000 | Coinbase only | 19.342 | 727.718 |
| 10,000 | 10,000 | Two signed spends | 871.615 | 1,495.141 |
| 10,000 | 100,000 | Coinbase only | 37.832 | 8,995.490 |
| 10,000 | 100,000 | Two signed spends | 484.476 | 10,511.745 |
| 100,000 | 100,000 | Coinbase only | 41.813 | 19,328.980 |
| 100,000 | 100,000 | Two signed spends | 480.715 | 21,613.511 |

Timings vary with host load, allocation behavior and lookup/cache effects; the sparse medians are not monotonic. They do not demonstrate constant-time execution. The controlled structural difference is that materialization copies the full parent containers after validation, while the sparse API returns only the block's changes.

| Block | Sparse requests | Sparse requested bytes | Materialized requests at 100k / 100k | Materialized requested bytes at 100k / 100k |
| --- | ---: | ---: | ---: | ---: |
| Coinbase only | 62 | 2,660 | 200,062 | 24,802,660 |
| Two signed spends | 223 | 84,550 | 200,223 | 24,884,550 |

Sparse allocation counts and requested bytes were identical across all measured parent sizes for each fixed block. In this build, materialization added exactly one C++ allocation per parent coin and history identifier. The observed additional requested bytes were 168 per coin and 80 per history identifier. Those sizes are properties of the measured implementation and standard library, not protocol constants.

The result supports removing full-ledger copies from ordinary block validation and active-tip acceptance. It does not measure the complete `Node::accept_block` path, database commits, network relay or mining throughput. At the measured revision, side-branch reconstruction and `Node::mine` template selection still copied ledgers. Accepted history, the active ledger and undo records remained resident, so these results do not establish bounded total node memory. Later mining and persistent-validation changes have their own revision-specific evidence.

## Reproduction and integrity

From the recorded revision, build the pinned dependencies using `contrib/build-openssl.sh` and `contrib/build-sqlite.sh`, then run:

```sh
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=g++ -DCUPID_BENCHMARKS=ON \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite"
cmake --build build-bench --target block_validation_bench -j4
./build-bench/block_validation_bench \
  --sizes 1000,10000,100000 --samples 15 --warmup 3 \
  --source-revision a0eccc2a8a0b717482639167f56315062212f427 \
  --source-sha256 1a928ff2fdf2ebef25c49cc2d95e7c56c6fda24d9c8993aaea880eb4db326276 \
  > block-validation.json
```

The source labels above were checked against the actual integration commit and benchmark file. A rerun generates a fresh key, signatures and block IDs, and its measurements will differ. The benchmark enforces its expected delta/ledger checks independently of those identities.

- Benchmark source SHA-256: `1a928ff2fdf2ebef25c49cc2d95e7c56c6fda24d9c8993aaea880eb4db326276`.
- Committed raw report SHA-256: `ed501953a32d0692ef5f9be24e121a2c97bc5ee00d5e7c4aab50b7e5de6f07c3`.
- Raw start time: `2026-12-02T04:40:42Z` (December 1, 23:40:42 in New York).

CI enables the benchmark's CMake option and runs a small correctness case set under both compiler configurations. This is a regression check; hosted-runner timing is not used for performance claims.
