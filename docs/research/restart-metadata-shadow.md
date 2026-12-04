# Exact-generation metadata shadow files

Status: implemented and locally qualified at `ec5117a4d357bffe94ae7b7906f75f7c60425722` for [issue #158](https://github.com/cupidthecat/cupidcoin/issues/158). This reversible experiment sits under [issue #155](https://github.com/cupidthecat/cupidcoin/issues/155) and the [proposed restart-authority decision](restart-cache-authority.md). A shadow file is compared with an index rebuilt by ordinary startup. It supplies no authority to skip that startup or establish freshness. The measurements and qualification records are retained in the [evidence package](data/metadata-shadow-2026-12-04/README.md).

## Contract and capture

First complete the existing unanchored v3 open with `ChainstateMode::indexed_metadata`, no supplied anchor, and either resident or disk-selected state. Preserve every history, root, selected-SQL and structural check, including input-signature verification in every retained block and losing branch. Record the successful open's provenance internally: a zero anchored-record count does not distinguish an unanchored open from a supplied zero-record anchor. Only afterward may an internal test/benchmark operation export or compare a shadow file. Missing or rejected shadow input never substitutes for normal startup.

Capture from the idle owning Node: require loaded activated v3 state, matching parameters, the store's undo source and metadata-index identity, and the current published metadata lease. Reject a superseded Chain, active operation, preparation, borrowed reader or collection before opening an output or changing scratch storage. Hold an owning index pointer, existing lease and explicit non-reentrant shadow-session guard throughout; an ordinary Reader alone permits nested readers. Do not register another live generation.

Use one primary `read_snapshot` for the captured descriptor. Retain `restart_anchor()`'s branch-table and root-count checks. Obtain the selected root through `require_root`, selected counts from the checked Chain, and tip/height/work from that same Chain. Compute the existing `RestartCommitment` from all arrivals and their checked roots, requiring its count to equal `Chain::arrival_count()`. Extract a snapshot-scoped helper; calling public `restart_anchor()` inside another read scope would attempt a nested transaction.

The accepted-arrival count `N` excludes genesis and includes losing imports. The active height is `H`; the active tree contains `H+1` leaves, including genesis. Require checked conversions to/from `size_t`, `H < UINT64_MAX`, and `H <= N`. A matching tip alone is insufficient. Compare the complete expected descriptor after a second normal open, including the anchor digest, all three metadata roots and selected bindings. A newer losing arrival must reject an older file even when tip and selected root stay unchanged.

The recomputed anchor is a comparison value, never an input authorizing startup. Matching an old valid database and its old shadow cannot prove freshness. The file exports no reusable `RootAuthority`, MAC key, block-to-root map, owner authority, body, undo or selected-tree nodes.

## Canonical version-one file

Use a fixed 520-byte header, followed by exactly the declared node frames and EOF. All header integers are unsigned little-endian; hashes and work retain their existing byte order. No native structs, padding, `size_t`, optional fields or unknown versions are accepted.

| Offset | Bytes | Field |
| ---: | ---: | --- |
| 0 | 8 | ASCII `CPMDSH01` |
| 8 | 4 | Format version, exactly 1 |
| 12 | 4 | Header length, exactly 520 |
| 16 | 4 | Network |
| 20 | 4 | Primary schema, exactly 3 |
| 24 | 48 | Existing `CupidCoin/chainstate-parameters/v1` hash of `chainstate_codec::parameters` |
| 72 | 48 | Genesis block ID |
| 120 | 8 | `N`, also the implicit `RestartAnchor::blocks` |
| 128 | 48 | Existing restart-prefix digest for exactly `N` arrivals |
| 176 | 48 | Selected tip |
| 224 | 8 | Selected height `H` |
| 232 | 64 | Selected cumulative `Work` |
| 296 | 48 | Selected primary branch-tree root |
| 344 | 8 + 8 | Selected coin and transaction-history counts |
| 360 | 48 + 48 + 48 | Entry, arrival and active metadata roots, in that order |
| 504 | 8 | Unique node-frame count |
| 512 | 8 | Total frame bytes, excluding header |

Each frame is `node_hash[48] || length_u32le || canonical_node[length]`. Frames are strictly increasing by raw hash bytes. Allowed node lengths are exactly 57, 147 and 349; each frame is therefore 109–401 bytes. Check every count/product/addition and actual file size before reading payloads. Bound the advertised count by the trusted snapshot's maximum reachable nodes, `2*f(N)+f(H+1)`, where `f(0)=0`, otherwise `f(x)=2*x-1`; reject overflow and caller resource-limit exhaustion. Stream, never allocate from the advertised total.

Keep the existing node domain `CupidCoin/entry-index-node/v1` and encodings:

- Entry, kind 0, 349 bytes: kind; block ID 48; canonical header 132; body hash 48; work 64; undo hash 48; undo-item count 8 little-endian. Genesis has no entry leaf.
- Branch, kind 1, 147 bytes: kind; prefix-bit length 2 little-endian; canonical prefix 48; left/right hashes 48 each.
- Arrival/active, kinds 2/3, 57 bytes: kind; ordinal 8 **big-endian**; block ID 48. The search key is kind plus ordinal plus 39 zero bytes.

The three traversal descriptors reuse the existing 105-byte descriptor encoding: kind, root 48, leaf count 8 big-endian, genesis 48. They are derived rather than separately serialized: `(0, entries, N, zero)`, `(2, arrivals, N, zero)`, `(3, active, H+1, genesis)`.

No new signature, MAC, hash primitive or file-level authority is needed. Existing node hashes plus exact trusted roots, closure and EOF checks bind the imported bytes. An optional external artifact checksum is only an evidence checksum.

## Export and isolated import

Reuse `decode_node`, `child_bound`, `TreeDescriptor` and the collector's bounded traversal: at most 385 pending frames for 384-bit keys and one 349-byte node buffer. Extract shared private tree code rather than copying a weaker decoder.

Export walks each of the three roots completely into a separate disposable SQLite spool, keyed by node hash. A repeated reachability hit must match existing bytes; it never skips validation of a different incoming prefix. The live `metadata_nodes` table can contain obsolete, prepared or copied-generation nodes, which are excluded unless reachable from the captured roots. Spool rows are read in hash order for deterministic output. A move-only `MetadataShadowSession` holds the existing lease and owning index, increments the reader count and sets an explicit shadow guard. Ordinary reads, preparation and collection refuse reentry while the session is held; its own bounded source reads remain available. The existing scalar `published()` accessor stays nonthrowing and performs no SQL. Consumer and allocation failures stay outside live-node corruption catches.

Import first compares all semantic header fields with the independently captured descriptor. It then loads frames into a fresh disposable backend in batches of at most the existing 256-node build batch. Use strict insert, not conflict-ignore: duplicate hashes, including identical duplicates, reject the file. Out-of-order frames, zero IDs, unknown kinds/lengths, hash mismatches, short reads and trailing bytes reject it. References may point to later frames; completeness is decided by traversal, never by SQL absence.

After loading, walk all three expected roots using the shared decoder. Check every incoming prefix, branch children, block/header identity, leaf domain, contiguous ordinals, genesis binding and exact leaf/node cardinality. Mark the reachable union in file-backed storage; require it to equal the entire imported node table, with no missing dependencies or extra unreachable rows, even if extra rows are individually valid. Rewalk independently before reporting success; do not allow marks to suppress prefix/domain validation. Cycles and shared-child aliases must fail bounds, prefixes or exact traversal counts.

Stream entry records and both ordered binding sequences against the normally rebuilt index, checking exact values and exhaustion on both sides. Check active height zero against genesis and height `H` against selected tip. Use scalar counters and owned individual records, not vectors of history. Empty genesis state has two zero roots, one active leaf, `N=H=0`, and zero selected counts/root.

The imported backend has its own identity and no live lease registration. Never assign it to `Chain::metadata_index_`, `metadata_`, `metadata_build_`, `Chainstate::metadata_index`, or `RootAuthority`; never call live `Preparation::publish`. Close/discard it after comparison. Each disposable connection requests the existing 1 MiB cache, file-backed temporary storage, spill enabled and mmap disabled. Its file grows with imported live metadata; this is not a total-memory or disk bound.

## Failure and lifetime rules

Use fresh exclusive output files; this slice does not replace an earlier export or claim durable independent retention. Report export completion only after checked writes, flush and close; incomplete files remain invalid inputs. File sync, atomic replacement and external-retention guarantees belong to a separate contract.

Malformed input, short reads, output failure, resource exhaustion and isolated scratch SQL/commit/cleanup failures reject only the shadow attempt. The live lease, readiness, roots, tip, counts and primary logical rows remain available for a retry with fresh scratch. A failure while reading the live primary or authenticated metadata retains that component's existing behavior. In particular, a primary read failure followed by clean rollback can permit retry; a failed live metadata read, detected mutation or unresolved primary cleanup requires reopening. An imported node's decoding exception must not latch the live store merely because it shares an exception type with a live-node failure.

The owning read snapshot must remain pinned until capture/comparison finishes, then close successfully before returning success. Require unchanged primary `total_changes` and live published descriptor. Refuse acceptance, maintenance and reentry during this synchronous operation; copied Chains keep their leases. No work is added to the primary COMMIT acknowledgement path, and no shadow failure can undo an accepted block.

## Implementation and validation boundaries

The private codec and bounded cursor live in `src/chain_metadata_tree.{hpp,cpp}`. Both the live metadata collector and the isolated import use them. `src/restart_metadata_shadow.{hpp,cpp}` implements framing and the disposable spool. `src/restart_metadata_shadow_access.{hpp,cpp}` provides the internal owning-Node bridge; `src/chainstate_snapshot.hpp` shares the existing primary read scope and restart transcript. No constructor option, node CLI, RPC or network message accepts these files.

`tests/restart_metadata_shadow_tests.cpp` lays out the literal header and genesis file independently of the writer. It exercises framing, resource limits, tree closure, incoming prefixes, domains, ordinals, leases and failures after acknowledged 256-node batches. It observes checked file and scratch close. The wrapped `fread` test returns zero with `errno=EIO` but does not set the stream error indicator: it covers short-read rejection, not the `ferror` branch or a physical device error.

`tests/restart_metadata_shadow_integration_tests.cpp` covers both selected-state modes, export followed by ordinary reopen, forward/reverse and shorter higher-work reorganizations, unchanged-tip losing generations, equal-count conflicting histories, foreign and copied Chains, reentry, primary read retry, live metadata failure and unresolved cleanup. Separate connections exercise a pinned WAL snapshot and a committed block that remains outside the checkpointed main file. These are deterministic local fault fixtures, not power-loss or long-duration network qualification.

The Linux CTest `metadata_shadow_observer` runs `contrib/check-metadata-shadow-bench.py` against both benchmark executables. It requires identical export bytes across both selected-state modes, parses literal framing and timing arithmetic, compares primary logical rows, and performs a normal reopen after each rejected artifact. Its stale input comes from a normally validated earlier prefix of the same signed history, with the same selected tip and fewer losing arrivals. Raw commands, clones and failure output are retained in the reported temporary directory.

## Benchmark boundaries

`block_body_bench` and `block_body_alloc_bench` accept `--mode shadow-open|shadow-export|shadow-compare` with an explicit `--selected-state resident|disk-selected`. Export and comparison also require `--shadow-file`, `--shadow-max-nodes` and `--shadow-max-bytes`; the artifact must be outside the node directory. These are internal benchmark arguments, not a node recovery interface.

Each invocation measures normal unanchored indexed construction first. Export and comparison then measure one complete owning call. Native steady-clock boundaries divide that call into capture, the full callback operation, and final checks plus snapshot/session release. Capture includes the complete restart transcript and selected binding; the operation includes checked artifact and scratch close. The last interval includes more than primary rollback. The three integer intervals must sum exactly to the whole call. Complete fixture checks run afterward, followed by a separately observed Node close.

C++ allocation requests, SQLite allocator use, process memory and process-attributed I/O describe the whole call. They do not identify scratch-owned pages, a spool-only cache peak or device write amplification. The allocation executable changes allocation layout and timing; its samples are reported separately. OS caches are uncontrolled. Added shadow cost cannot establish avoided reconstruction, faster restart or an authoritative-cache performance threshold. Those questions remain in issue #155.

## Measured costs

The GCC 13.3 Release capture uses OpenSSL 3.5.10 and SQLite 3.54.1 on WSL2 x86-64. Two signed fixtures contain 64 or 256 regular blocks, two spends per regular block and two initial blocks. The larger fixture adds two inactive branches of depth 32. They therefore retain 66 and 322 accepted arrivals at selected heights 66 and 258. Both retain one live UTXO; their selected transaction histories contain 194 and 770 identifiers. This is a small fixed-UTXO experiment, not long-history or large-state qualification.

Each command uses a fresh process and a complete, byte-identical closed clone. Clone and artifact basenames have equal length. Three ordinary rounds rotate the six combinations of selected-state mode and operation; one separate allocation round follows. The complete capture has two preparations, two seed exports, 36 ordinary samples and 12 allocation samples: 52 commands. All 34 artifact operations, including the seeds, succeed. Exported artifacts are byte-identical for each fixture across both executables, both selected-state modes and every repetition; comparison calls consume those existing files.

| Accepted arrivals / selected height | Selected state | Open-only constructor ms | Added export call ms | Added comparison call ms |
| --- | --- | ---: | ---: | ---: |
| 66 / 66 | Resident | 54.361 [54.220, 57.698] | 8.619 [6.442, 11.463] | 4.701 [4.535, 4.731] |
| 66 / 66 | Disk-selected | 56.502 [48.973, 56.681] | 7.182 [6.405, 8.849] | 5.780 [5.746, 6.828] |
| 322 / 258 | Resident | 312.010 [297.153, 323.334] | 34.605 [31.877, 38.198] | 25.932 [25.252, 26.833] |
| 322 / 258 | Disk-selected | 331.295 [279.486, 338.203] | 34.606 [29.282, 39.431] | 26.940 [23.791, 27.005] |

Values are median [minimum, maximum] from three ordinary observations, rounded to three decimals. The constructor column uses `shadow-open` controls. Export and comparison have their own preceding ordinary constructors; the raw records retain those times too. Adding medians from different processes would not reconstruct a measured end-to-end sample. Fixture preparation, copying, hashing and post-call checks are outside the observed intervals and warm caches.

The smaller artifact contains 395 nodes in 80,487 bytes; the larger contains 1,803 nodes in 372,071 bytes. Both include the 520-byte header. The native clock period is one nanosecond. Every call's three intervals sum exactly to its whole-call duration. For example, the third large disk-selected comparison spends 6,356,214 ns in capture, 20,576,811 ns in the operation and 7,265 ns in final checks and release, totaling 26,940,290 ns. The final interval is not a measurement of SQL rollback alone.

The cumulative C++ allocation request counts and requested bytes match across resident and disk-selected modes for each fixture and operation:

| Arrivals | Operation | Cumulative C++ allocation requests | Cumulative requested bytes |
| ---: | --- | ---: | ---: |
| 66 | Export | 930 | 362,257 |
| 66 | Compare | 926 | 241,057 |
| 322 | Export | 4,004 | 482,871 |
| 322 | Compare | 4,000 | 361,671 |

In these eight observations, peak live C++ bytes exceed the call's initial live bytes by 80,856, and the endpoint live bytes and call counts return to their initial values. This measures the instrumented allocation class, not total memory or a proven bound. Global SQLite peaks during the ordinary shadow calls range from 1,982,072 to 7,937,240 bytes and include the already-open Node. Every ordinary constructor and shadow call reports zero kernel-attributed read bytes. Write and cancelled-write counters vary; they do not establish physical device write amplification or cold-cache cost.

The [package checker](data/metadata-shadow-2026-12-04/verify-package.py) separately reconstructs the measurement schedule, retained SQL identities and restart transcripts, metadata trees and complete generation bindings, native timing arithmetic and all 24 comparison groups. It hashes the two measured executables as data and never executes archived code. These checks establish the consistency of retained evidence; they do not provide an independent consensus implementation or compilation attestation.

## Local qualification

Fresh builds of the frozen source passed all 56 selected CTest suites under GCC 13.3 Release in 102.25 seconds and Clang 18.1.3 Debug in 212.73 seconds. Clang enabled AddressSanitizer, UndefinedBehaviorSanitizer and runtime leak detection. Each compiler also completed the 58-command startup smoke and the signed 16-block collection record plus four replays. Its metadata observer completed 39 commands: 27 successes, 12 expected artifact rejections and a normal reopen after each rejection. The qualification reconciler checked 4,330 input files, including 266 catalogued source files per build, 51 binary artifacts per build and 328 captured diagnostic streams per compiler.

Both earlier GCC attempts remain failed: the first passed 52 of 56 suites, and the second 55 of 56, before Unix socket pathname limits stopped CLI fixtures. The final attempt uses a shorter owned temporary root and an explicit byte budget. No production code or test assertion changed for that correction. The earlier development observer expected the wrong substring for a content-hash rejection; its corrected assertion passed with the same compiled binaries. Two record-reconciliation attempts are also retained: one failed while formatting an integer checkpoint label, and one misclassified binary ledger files as diagnostic text. Their fixes did not rerun or alter qualification. The first publication-check command stopped at Python parsing because two list expressions lacked closing brackets. Its source and terminal failure remain recorded; the corrected checker passed the complete initial archive without rerunning its programs.

The local builds exclude Qt, optional independent cryptographic interoperability and fuzzing. The pinned OpenSSL and SQLite archives are not themselves sanitizer-instrumented. Compiler/system dependencies are recorded but not completely archived or independently attested. Deterministic local faults, finite measurements and internal review do not establish physical power-loss behavior, sustained public-network operation, an authoritative restart cache or production readiness.
