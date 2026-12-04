# Verified startup by phase

The profiling build measures what the existing version-3 indexed startup
does before it publishes a node. It separates required validation from
the creation of the private metadata, root-authority and owner workspaces.
These measurements inform the [restart-cache design](restart-cache-authority.md).

## What the probes measure

The normal core and benchmark binary compile without the probes. The
`block_body_startup_bench` target links a separate core with a fixed-storage,
nonthrowing recorder. The recorder reconciles the constructor, chainstate
load, and time outside the load using native steady-clock ticks. Clock or
scope errors invalidate the observation.

| Phase | Measured work |
| --- | --- |
| Primary checks | Structural and schema checks, `quick_check(1)`, and branch-root count checks |
| History verification | Ordered prefix and suffix reads, anchor and cached block checks, consensus verification and branch-tree derivation |
| Root-authority build | Create the process workspace, insert authenticated bindings, and commit |
| Metadata records and active heights | Build the private entry and arrival index, walk the selected ancestry, and publish private roots |
| Selected state | Authenticate and compare the selected tree and materialized SQL state |
| Owner build | Create the workspace and insert verified owner entries in disk-selected mode |
| Residual | Work within chainstate loading outside the named scopes |

The owner build calls selected-state verification, which calls back into
owner insertion. The root binding insert runs under history verification.
The report keeps inclusive time for inspection and uses exclusive time for
addition. The index subtotal adds its four exclusive phases within each
sample before taking the median. Every load interval reconciles exactly.

After the constructor, the benchmark samples idle private SQLite
connections. It records logical page allocation, free pages and dirty
cache writes. The logical extent is page count times page size. SQLite's
64-bit connection counters count pager activity, and the write counter
excludes recovery and rollback writes. Inspector reads left the counters
unchanged. These observations measure neither device writes nor process
memory. SQLite structure checks still run. [Connection counters](https://www.sqlite.org/c3ref/db_status.html) ·
[Pager counters](https://www.sqlite.org/c3ref/c_dbstatus_options.html) ·
[Structure checks](https://www.sqlite.org/pragma.html#pragma_quick_check)

## Matched measurements

GCC 13.3 Release, OpenSSL 3.5.10 and SQLite 3.54.1 under WSL2 x86-64.
Four signed regtest histories vary separate sources of growth. Each
has a funding block and a maturity block, followed by blocks with two
signed spends.
The growing-UTXO case adds a retained output per spend, so it also
changes body size and state-transition work.

| Workload | Accepted records | Live UTXOs | Signatures | Canonical body bytes |
| --- | ---: | ---: | ---: | ---: |
| Short history | 66 | 1 | 128 | 706,788 |
| Long history | 514 | 1 | 1,024 | 5,651,364 |
| Growing UTXOs | 514 | 1,025 | 1,024 | 5,710,756 |
| Four inactive branches | 770 | 1 | 1,536 | 8,476,836 |

Each case ran three matched pairs on fresh copies of the same fixture. The
collector alternated executable order, kept primary SQL tracing disabled,
and made no attempt to evict file caches. It independently checked the
retained rows, fixture hashes, work, tip and anchor coverage. The smoke
checker also exercised traced opens, rejected anchors and malformed
observations. Its original forked workload checks still apply. The first
two scale attempts stopped at fixture-format checks before collecting
startup timing samples. The collector and checker now handle all three fixture
formats.

Selected disk-backed results in milliseconds, shown as medians of three.
History and index subtotals refer to the profiled constructor. The raw
report also contains resident and half-anchor observations.

| Workload | Anchor | Ordinary open | Profiled open | History | Private indexes |
| --- | --- | ---: | ---: | ---: | ---: |
| Short history | None | 70.113 | 71.033 | 59.909 | 8.105 |
| Short history | Full | 22.070 | 24.973 | 14.005 | 8.310 |
| Long history | None | 689.472 | 685.975 | 578.013 | 86.947 |
| Long history | Full | 238.817 | 241.232 | 136.803 | 82.045 |
| Growing UTXOs | None | 849.987 | 850.384 | 693.516 | 120.915 |
| Growing UTXOs | Full | 292.842 | 290.856 | 138.737 | 115.241 |
| Four inactive branches | None | 1,010.834 | 1,002.047 | 857.364 | 121.082 |
| Four inactive branches | Full | 361.191 | 364.411 | 220.145 | 117.154 |

On the long-history disk-selected workload with a full anchor, rebuilding
metadata records and active heights accounted for 47.211 and 30.541 ms.
The process root-authority workspace accounted for 4.541 ms. On the
growing-UTXO workload the owner build accounted for 33.268 ms. These
measurements give metadata reuse priority over root-map reuse alone when
evaluating potential time savings. The remaining history and selected-state
checks still matter. Native timing perturbation and machine variation are
both present. Across the 24 groups, the median of paired constructor
differences ranged from −9.866 to 30.426 ms. No speedup or worst-case
operating bound follows from these samples.

## Reproduce

Use the [test node guide](../test-node-guide.md) to install the pinned
dependencies. Configure an ordinary Release build with
`-DCUPID_BENCHMARKS=ON`, then run these commands from the source root.

```sh
cmake --build build --target block_body_bench block_body_startup_bench
python3 contrib/measure-startup-attribution.py build \
  --source-revision "$(git rev-parse HEAD)" --output ./startup-measurements --samples 3
```

The [raw samples](data/startup-attribution-2026-12-04/measurements.json.gz)
retain 148 process reports, including four fixture preparations and 144
opens. They identify the exact C++ source revision
`ae75105546e252ef69fbbddbc25f5ca1f44d4ca9`, both executable hashes,
the verifier sources, and every fixture's file and logical-row digests.
Signed fixture files remain in the collector output directory for a replay
on the original inputs.

The [qualification record](data/startup-attribution-2026-12-04/qualification.json.gz)
retains both compilers' acceptance and rejection commands, output hashes,
the observed errors, and the two earlier fixture-checker rejections.

A separate compatibility rehearsal used a standard-regtest schema-v6
copy with 3,000 accepted blocks. The profiled core opened both indexed
layouts under a full anchor before and after 2,700 bodies and undo records
were omitted. Archive restoration and reindex reproduced the original
archive bytes. The attribution figures above come from schema v3.
