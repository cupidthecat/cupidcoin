# Synthetic chainstate measurements, December 1, 2026

These runs measure complete node operations on two disposable regtest histories.
They provide a first check of cached restart and recovery costs after adding the
SQLite store. They do not establish long-history capacity, cold-start latency,
isolated database throughput, or a bound on node memory.

Raw outputs are retained for [1,000 blocks](chainstate-1000-2026-12-01.json) and
[5,000 blocks](chainstate-5000-2026-12-01.json). Each history uses the normal
regtest parameters except that coinbase maturity is two blocks. It submits one
self-payment of one coin, with a 1,000-unit fee, every fourth block after height
100. Regtest's 150-block subsidy-halving interval remains enabled. A fixed
synthetic clock begins at the regtest genesis timestamp plus 100,000 seconds.
These choices do not set public-network monetary or timing parameters.

| Observed workload | 1,000 blocks | 5,000 blocks |
| --- | ---: | ---: |
| Confirmed normal transactions | 225 | 1,225 |
| Input signatures in those transactions | 280 | 3,600 |
| Final UTXOs | 1,170 | 3,812 |
| Serialized block bytes, excluding genesis | 1,766,225 | 20,560,021 |
| Closed SQLite database bytes | 3,043,328 | 27,090,944 |

The program generates a fresh disposable key for each run. Map-ordered coin
selection and changing subsidy amounts can produce several inputs per payment.
The measured input counts therefore differ, and the larger run is not simply
five repetitions of the smaller workload. The program counts transactions and
signatures from mined blocks and requires every submitted payment to be
confirmed. It stores no private key in its report.

| Operation | 1,000 blocks | 5,000 blocks |
| --- | ---: | ---: |
| Initial ingestion, ms | 9,337.872 | 63,568.896 |
| Cached constructor, first sample, ms | 44.578 | 304.564 |
| Cached constructor, second sample, ms | 36.517 | 312.687 |
| Cached constructor, third sample, ms | 37.678 | 316.859 |
| Full verification, ms | 177.594 | 3,556.618 |
| Reindex, ms | 240.691 | 4,331.553 |

Cached startup checks database integrity, records, headers, work and restored
state while avoiding historical ML-DSA verification. Full verification and
reindex repeat transaction validation. Every cached open must report zero
replayed blocks and reproduce the exact tip, cumulative work and ledger.
Reindex must report the requested number of replayed blocks, must not report a
cached load, and must reproduce those same values. Both runs passed these
checks and exited successfully.

The timer boundaries matter:

- Initial ingestion includes database initialization, payment construction and
  signing, mining, consensus validation, mempool writes, durable block updates,
  the final comparison-ledger copy, and node destruction/checkpointing. Key
  generation occurs before this timer.
- Cached-open samples time the Node constructor only. The OS cache is not
  evicted. The first sample follows ingestion; later samples follow earlier
  reads, and full verification occurs after the first sample.
- Full verification runs with the current Node and a comparison ledger still
  resident. It validates all retained blocks in this single-branch history.
- Reindex includes construction, final state-equality checks and node
  destruction/checkpointing.
- The database size is the closed `chainstate.sqlite` file only. It excludes
  the migration marker, legacy prologue, policy files, transient WAL files and
  filesystem metadata.

`/usr/bin/time -v` reported maximum process resident sets of 19,740 KiB and
76,452 KiB respectively, with no swaps. Those maxima include ingestion,
comparison-ledger copies, full verification and reindex; they do not measure a
steady-state cache or prove a memory limit. SQLite's configured page-cache
target does not bound the application's block, undo, transaction-history or
ledger structures. The current implementation retains those structures in
memory and still performs block-level ledger copies.

The observed environment was an Intel Core i7-13700H with 20 logical CPUs
visible to x86-64 WSL2, Linux 5.15.153.1-microsoft-standard-WSL2. Temporary data
directories were created under `/tmp` on the guest's ext4 filesystem. Source
and build files resided on the Windows-mounted filesystem. GCC 13.3.0 compiled
the Release configuration; OpenSSL 3.5.10 and SQLite 3.54.1 were linked
statically. The benchmark process was sequential, without CPU pinning,
frequency control, cache eviction or an isolated host. Reproduction means
repeating the method and validation checks, not obtaining identical timings or
random-key-dependent input counts.

The measured implementation is commit
`8c89f0af96268728e8e6d5a2997eacc258c55cbc`. Exact SHA-256 identities are:

| File | SHA-256 |
| --- | --- |
| `benchmarks/chainstate_bench.cpp` | `17ca151ba6b3aa0c5878ad2309303a550c2829850d9cb002a5ae31f656969fe8` |
| `.deps/openssl/lib/libcrypto.a` | `35beb56bfdbae155eb98368f3ac1cce79fc29a269ee36027c18d36057fc6bd87` |
| `.deps/sqlite/lib/libsqlite3.a` | `231a901ebb8d1005a4ea582fbf19cf77e6416ea2c60d9dbc58f2ce099fa48b43` |

To reproduce after building the pinned dependencies:

```sh
cmake -S . -B build-gcc -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR="$PWD/.deps/openssl" -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DCMAKE_PREFIX_PATH="$PWD/.deps/sqlite" -DCUPID_BENCHMARKS=ON
cmake --build build-gcc --target chainstate_bench -j4
/usr/bin/time -v ./build-gcc/chainstate_bench 1000 > chainstate-1000.json
/usr/bin/time -v ./build-gcc/chainstate_bench 5000 > chainstate-5000.json
```

The [validation record](../validation.md) separately covers competing branches,
reorganizations and injected storage failures. These timed runs do not include
adversarial forks, disk pressure, network synchronization or real mining
difficulty. Large-history tests, bounded application caches, pruning, broader
hardware and filesystem coverage, and comparative database measurements remain
outstanding.
