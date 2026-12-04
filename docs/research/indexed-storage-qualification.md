# Indexed storage qualification, December 3, 2026

The combined storage implementation removes several history-sized resident
containers when its experimental options are enabled. It does not yet bound
the memory or disk use of a long-running node. This record describes source
`54c1806a825b1dfee720cfc791dc0f9e469525a8`, the local validation of that source,
and the startup costs observed on two signed regtest fixtures.

## Implemented behavior

`--disk-selected-state` opens an existing activated schema-v3 store without
retaining the selected UTXO map or historical transaction-ID set. Independently
verified roots authorize point lookups and streamed state checks. The separate
`--indexed-chain-metadata` option moves block entries, arrival order and active
height bindings into authenticated temporary indexes. Each Chain snapshot
retains its three roots and cardinalities. A copied snapshot remains immutable,
and a stale writer cannot publish after a losing import that changed arrival
history without changing the selected tip.

The owner index authenticates a complete owner range, including absence. A
wallet query compares that range with the SQL owner stream and checks both
streams end together. An early stop authenticates only its consumed prefix.
For an owner with M coins, the traversal bound is at most 384 owner-prefix
ancestors plus 2M - 1 subtree nodes. An absent owner takes at most 385 reads;
an empty tree takes none. Existing request budgets still apply.

Scratch preparation finishes before the primary commit. Ordinary policy and
preflight failures leave the old publication usable; corruption, scratch
failures and uncertain primary commit outcomes require reopening. Publication
after an acknowledged primary commit assigns already prepared state without
allocation or metadata SQL reads. The durable schema, consensus rules, default
startup mode and retained-history policy are unchanged.

The detailed invariants are in [disk-selected state](disk-selected-state.md),
[indexed metadata](indexed-chain-metadata.md), its
[CLI integration](indexed-chain-metadata-cli.md),
[owner queries](authenticated-owner-index.md), and
[verified root authority](disk-root-authority.md).

## Local qualification

Fresh GCC and Clang builds tested the same 234 source inputs on x86-64 Ubuntu
under WSL2. Each source manifest was checked again after its test run. OpenSSL
3.5.10 and SQLite 3.54.1 were linked from the pinned dependency builds. Builds
and CTest used two jobs. The selected suites cover consensus, node behavior,
storage, synchronization, wallet queries and recovery, local RPC, fee
selection and mining interfaces.

| Build | Selected CTest suites | Wall time |
| --- | ---: | ---: |
| GCC 13.3.0, Release | 40/40 passed | 82.77 s |
| Clang 18.1.3, Debug with ASan and UBSan | 40/40 passed | 131.05 s |

Clang ran with `ASAN_OPTIONS=detect_leaks=1:halt_on_error=1` and
`UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1`. No sanitizer failure was
reported. The dependencies themselves were not sanitizer-instrumented. These
are selected integration suites, not every configured project test. Qt,
independent cryptographic interoperability and fuzz targets were disabled in
these local builds; hosted checks qualify their own exact revision separately.

Both runs reported 38,548 indexed-metadata checks, 209 owner-index checks,
759 disk-selected checks and 181 indexed CLI checks. These are assertion
counts, not independent attack classes. The live owner failure and publication
fixtures run with both resident and indexed metadata. They include clean
precommit retry, commit refusal, lost WAL acknowledgement, reconstruction on
reopen, and denied C++ allocations after acknowledgement. The metadata suite
separately denies metadata SQL reads after acknowledgement and exercises
copied snapshots, domain and ordinal substitution, missing nodes, forward and
reverse reorganizations, and a shorter branch with greater cumulative work.

The owner review found and corrected a retry defect before these combined
builds: a fallible primary-root check could run after owner preparation had
committed. The preflight checks now finish first. A negative control restored
the old order in an isolated source copy and failed on that prohibited late
read. The corrected candidate and both fresh combined builds passed.

Published evidence includes the [JUnit and check summaries](data/indexed-storage-2026-12-03/validation-summary.json),
[GCC JUnit](data/indexed-storage-2026-12-03/gcc-ctest.xml),
[Clang JUnit](data/indexed-storage-2026-12-03/clang-ctest.xml),
[source hashes](data/indexed-storage-2026-12-03/source-sha256.txt), and
[reproduction commands](data/indexed-storage-2026-12-03/commands.sh).
The published JUnit omits the hostname; binary paths in the summary use
filenames. Test output, measurements and hashes are unchanged.

The reproduction recipe requires Python 3.11 or newer, CMake, Ninja, GCC and
Clang on Linux. Run it from a checkout of the recorded source revision; the
recipe and its adjacent manifest can remain in a later checkout. It verifies
that source manifest before building and accepts dependency prefixes through
`CUPID_OPENSSL_PREFIX` and `CUPID_SQLITE_PREFIX`.

## Startup measurements

The ordinary Release `block_body_bench` executable ran without sanitizers or
the C++ allocation observer. The host was an Intel Core i7-13700H, with 20
logical CPUs exposed to WSL2. Fixtures lived on guest ext4. Each fixture has
two setup blocks followed by 256 or 1,024 regular blocks, with eight signed
spends per regular block. Each spend retains another live output, producing
2,049 and 8,193 UTXOs respectively. The checkpointed primary databases occupied
21,450,752 and 94,539,776 bytes.

Preparation ran separately. Each startup sample used a fresh process; the
same fixture was opened three times in each of seven modes. All 42 opens
passed their independent state checks. The fixture commitment, selected tip,
cumulative work and database size agreed across every mode at each size.
The post-open state comparisons and node close are outside the constructor
timing and constructor-end RSS snapshot.

The growing fixtures use one owner. Startup checks enumerate selected state,
not wallet owner queries; they do not show that a complete balance query for
8,193 coins fits the separate 8,192-node request budget. The owner component
tests measure a fixed small owner range as unrelated state grows.

The table gives medians. RSS is `/proc/self/smaps_rollup` at the end of the
constructor, in MiB (1,048,576 bytes). Modes with `indexed-metadata` enable both
indexed metadata and disk-selected state. `open-anchored` uses the complete
independently retained local prefix; `open-half-anchor` retains half of it.

| Mode | 256 blocks, ms | RSS, MiB | 1,024 blocks, ms | RSS, MiB |
| --- | ---: | ---: | ---: | ---: |
| `open` | 720.692 | 18.949 | 3591.597 | 21.211 |
| `open-half-anchor` | 423.284 | 18.754 | 2058.038 | 21.148 |
| `open-anchored` | 42.730 | 18.828 | 221.833 | 20.875 |
| `open-disk-selected` | 792.492 | 19.543 | 3949.042 | 19.973 |
| `open-disk-selected-anchor` | 100.478 | 19.281 | 580.656 | 19.914 |
| `open-indexed-metadata` | 858.462 | 19.836 | 4453.568 | 20.477 |
| `open-indexed-metadata-anchor` | 159.194 | 19.656 | 909.166 | 20.551 |

The combined indexed mode reduced constructor-end RSS slightly on the larger
fixture and increased it on the smaller fixture. It took longer at both sizes.
Building the derived indexes adds work and temporary writes. These small
fixtures do not establish a whole-node memory bound, a general speedup, or the
scale at which the representation is beneficial.

At 1,024 blocks, constructor `write_bytes` was 32,768 for resident modes,
74,887,168 for disk-selected modes and 83,689,472 for combined indexed modes.
The corresponding `cancelled_write_bytes` values were 0, 70,201,344 and
77,447,168. Every constructor recorded zero `read_bytes`. The OS caches were
uncontrolled and modes ran in fixed order. These are process-attributed Linux
I/O counters, not physical device writes, write amplification or a cold-cache
comparison. Linux accounts writes when pages become dirty and separately
records cancelled page-cache writes; subtracting the counters does not create
a device measurement. See the [kernel I/O definitions](https://www.kernel.org/doc/html/v5.15/filesystems/proc.html#proc-pid-io-display-the-io-accounting-fields).

The raw report also retains `VmHWM` as
`process_lifetime_peak_rss_bytes`. This separate, approximate accounting counter
was 40-320 KiB below the `smaps_rollup` snapshot in the individual opens.
It is not a measured upper bound. The
[Linux status documentation](https://man7.org/linux/man-pages/man5/proc_pid_status.5.html)
explicitly marks `VmHWM` as inaccurate. Neither field measures only C++ objects;
both include other process memory and allocator retention. SQLite allocator
peaks are a separate measurement again.

The [raw samples](data/indexed-storage-2026-12-03/growing-startup.json),
[all medians and ranges](data/indexed-storage-2026-12-03/summary.json), and
[environment](data/indexed-storage-2026-12-03/environment.json) are retained.
The raw sample file has SHA-256
`c97a3b9fa14562ff8b0efa74e9fcf04a9a51f4d87d1c74ac096d246ddbc103f7`.
The measured executable has SHA-256
`0ce3d55f8368019422faa4d0eb13a2fbfa5eae44c4b6c8f7a3c61aeae0545c35`.
Later edits correct a wallet comment and the benchmark's explanation of
`VmHWM`; the measurements remain attributed to the source and binary above.

## Remaining storage work

Winning reorganizations still materialize complete disconnect/connect paths
and distinct touched-key maps. The pending pool itself is bounded, and node
reconsideration already streams disconnected bodies. The remaining path and
overlay allocations need a separate bounded-storage implementation without a
consensus fork-depth limit.

Temporary owner and metadata indexes retain obsolete live-update paths until
reopen. Their page-cache targets do not bound accumulated scratch disk use.
The indexes are rebuilt on every open, so the options do not provide durable
cross-restart authority or a bounded ordinary startup scan. Full verification,
reindex and history export still construct independent resident reference
state. Existing branch garbage collection removes unreferenced nodes; it does
not prune accepted historical bodies or validated branch roots.

Historical pruning needs explicit data-availability states and a path to
recover missing bodies and undo records before deletion can be safe. Larger
histories, long-duration scratch growth, adversarial forks, storage faults,
concurrent peers and independent platform measurements remain necessary.
Internal source review and these automated tests do not replace independent
cryptographic, consensus or operational security review.
