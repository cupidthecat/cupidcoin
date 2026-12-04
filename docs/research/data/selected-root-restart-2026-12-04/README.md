# Selected-root restart evidence

This archive compares ordinary unanchored version-3 restoration through the
already verified selected root with the previous selected-undo reconstruction.
The candidate removes repeated undo decoding and uses fewer cumulative C++
allocations in these five workloads. Constructor timings are mixed. The
[method note](../../selected-root-restart.md) explains the query trade-off and
the guarantees that remain on startup.

## Source and qualification

The candidate source is `595a52580b2cf8ba5e5c076fd0971fe1eafa530b`.
The baseline uses the ordinary core archive qualified at
`79ae68aba52f55627a6b0408ea1fb8f3ff667e2b`, linked to the candidate's unchanged
benchmark objects. The shared benchmark source was committed at
`8770428955f0e096f97e09bf1e7788ca93639c33`. Before substituting the old core,
both benchmark objects were relinked to the candidate core and reproduced the
qualified executables byte for byte. Source catalogs, normalized compiler
commands, exact link arguments and dependency hashes are retained. This is a
composition of separately qualified components, not a fresh baseline build.

| Local gate | Result | CTest elapsed |
| --- | --- | ---: |
| GCC 13.3.0 Release | 53/53 selected suites passed | 98.93 s |
| Clang 18.1.3 Debug, ASan/UBSan and leak checks | 53/53 selected suites passed | 195.89 s |

Both configurations use identical 256-file source catalogs. Each passes a
58-command startup smoke: three signed fixture preparations, 48 opens across
eight storage/anchor modes and seven expected rejections. Each also
records a signed 16-block collection fixture and passes four collection replays.
The complete command output, CTest XML, test logs, flags and before/after guards
remain in the package. Qt, optional independent cryptographic interoperability
and fuzz targets were disabled for these local qualifications. Reused OpenSSL
3.5.10 and SQLite 3.54.1 static libraries were not sanitizer-instrumented.

## Measured result

Five preparations and 90 opens completed successfully. Each workload has three
paired baseline/candidate repetitions in each of three separate series: plain
timing, SQL observation, and C++ allocation plus SQL observation. Every open uses
a fresh process and a byte-identical closed clone. Pair order alternates; workload
order is fixed. File copies and catalog/hash reads warm caches outside the timed
constructor. These are not cold-start measurements.

| Regular blocks / spends | Shape | Live coins / history IDs | Old median ms | New median ms | Old/new C++ allocation calls |
| --- | --- | ---: | ---: | ---: | ---: |
| 64 / 2 | Fixed coins | 1 / 194 | 34.756 | 36.470 | 40,632 / 38,619 |
| 256 / 2 | Fixed coins | 1 / 770 | 151.385 | 152.309 | 166,833 / 158,868 |
| 256 / 2 | Growing coins | 513 / 770 | 190.104 | 187.083 | 213,848 / 201,531 |
| 256 / 8 | Fixed coins | 1 / 2,306 | 624.669 | 592.926 | 456,059 / 449,374 |
| 256 / 2 | Two inactive forks | 1 / 770 | 200.323 | 202.688 | 202,915 / 194,950 |

Every fixture also has two initial selected blocks. The fork fixture appends
two losing branches of depth 32. Times above come from the plain series;
allocation calls come from the separate instrumented series and agree across
its three repetitions. Cumulative requested bytes also fall in all five cases.
Peak live storage stays close and is not evidence of a lower whole-node memory
requirement. Baseline/candidate path strings differ; their small observed
allocation footprint is retained without subtraction.

All timing ranges overlap. All 90 constructor observations report zero
kernel-attributed read bytes. The new walk replaces one undo query per selected
non-genesis block with one root query and `2 * (U + T) - 1` node queries for a
nonempty tree containing `U` coins and `T` history IDs. Larger selected state
and cache pressure remain unresolved. No general speedup, physical-read latency
improvement or production-scale memory bound follows from these samples.

The SQL observer attaches only to the primary connection and distinguishes
statements before and after the ordered history statement. Its profile event
marks observed statement completion, not independent proof of row exhaustion.
Separate state/count checks and regression fixtures establish complete
consumption. Callback and allocation-observer overhead stays in the instrumented
series; it is not subtracted from timings or combined with the plain samples.

## Package layout

`raw-evidence.tar.gz` retains every logical file from the selected raw trees.
Equal size, SHA-256 and normalized permission mode permit an ordinary tar
hardlink to an earlier regular member. Identical content with different modes
is stored separately. No duplicate logical path or fixture clone is discarded.
`inventory.json` records every source and archive member, including hardlink
targets, byte counts and hashes. `packaging-input.json` lists the complete inputs;
`packaging.json` records output hashes, full-stream verification and source
rechecks. Its counts distinguish logical bytes, unique content and stored payload.

The compressed archive is 65,537,194 bytes, SHA-256
`2a80735c87acc1db15dc5f0569a4f9273ea220ff9c9c9ae42963d0e93820d52c`.
Its 4,264 logical files, including the two generated manifests, represent
873,713,052 bytes. It stores 1,655 regular payloads and 2,609 hardlinks, plus
733 directories. The producer verified all 4,997 members and the complete gzip
stream, then observed unchanged source catalogs. These are preservation counts,
not measures of implementation completeness or performance.

| Extracted path | Contents |
| --- | --- |
| `measurements/` | All five signed fixtures, 90 post-open clones, input catalogs, 95 raw command bundles, samples, summaries and copied provenance. |
| `qualification/gcc/`, `qualification/clang/` | Complete local qualification logs, 58-command startup smokes, collection smokes, source/binary/dependency catalogs and guards. |
| `development/` | Early regression builds, the old-core sensitivity control, the failed Windows-mounted smoke and the passing ext4 paired smoke. |
| `baseline-links/` | Exact baseline composition commands, before/after input hashes, core comparison and candidate relink controls. |
| `external/` | Every one of the 47 artifacts checked by the measurement verifier, under its original absolute path with the leading slash removed. |
| `verification/measurement-01/`, `verification/measurement-02/` | Both independent verifier versions, raw commands, output, status and focused controls. |
| `verification/current/` | The corrected measurement verifier used by publication checks. |
| `verification/qualification-reconciliation-*.json` | Original and corrected derivations of qualification results and their input hashes. |
| `preservation/` | Byte-exact measurement-copy catalogs and package-selection receipts. |
| `paper/` | Failed pre-compilation helper attempt, both successful PDF builds, frozen source, all page renders and the recorded visual review. |
| `helpers/` | Reviewed drivers, qualification scripts, packaging and publication-verification helpers. |
| `licenses/` | CupidCoin and OpenSSL licenses, the SQLite header's public-domain notice, and source dependency metadata. |

Qualified Git source archives are reconstructible from their recorded revisions.
Their hashes and complete maintained-code catalogs are retained; the tarball
does not recursively embed earlier documentation archives. Compiler commands
and component hashes do not attest every compiler component, system library or
dependency header. Stored benchmark executables and libraries are provenance
evidence, not release artifacts. Verification hashes them without executing them.

## Verify after download or checkout

Use the publication checker on Linux with Python and its SQLite module; this
publication used Python 3.12.3. The
checker requires a fresh output directory on ext4, outside this archive, so it
can verify Unix permissions and hardlink identity. It never runs Node, mines blocks or sends a
transaction.

```sh
restart_archive=/absolute/path/to/cupidcoin/docs/research/data/selected-root-restart-2026-12-04
python3 -B "$restart_archive/verify-package.py" \
  --package "$restart_archive" \
  --output /absolute/path/to/fresh-selected-root-verification
```

The checker verifies the complete outer manifest, package receipts, gzip stream, all tar members and
normalized modes, then extracts into `raw/`. It checks both complete SHA-256
manifests and runs the frozen measurement verifier twice. The first run maps
`/home` and `/mnt` references into the packaged `external/` files and requires
all 47 external receipts. The second explicitly selects recorded-only mode,
which checks retained evidence without checking those external artifacts.
Their raw commands, outputs and exit status remain under `verification/` in
the fresh output directory. A failed check retains partial output for inspection.

The corrected measurement verifier has SHA-256
`2bf89465dd525bdf73265c2ce0e31331eb300ea60af1df2498627972ee57b64a`.
It reconciles five fixtures, 95 commands, 90 opens and 45 paired comparisons.
Eight positive controls and 37 rejections passed. Review corrected a link-proof
gap: checking the declared object hash alone did not require the recorded link
command to use it. The final grammar binds that object and the pinned core and
dependencies, rejecting substitutions, extra objects, response files and linker
scripts. The measurements were unchanged during this correction.

The root `SHA256SUMS` inside the tar covers every logical raw file except itself,
including `measurements/SHA256SUMS`. The latter covers every measurement file
except itself. The separate manifest alongside this README covers all published
package files except itself. Hashes establish consistency, not independent proof
of when an experiment ran or a professional security audit. The Python verifier
checks canonical framing, checksums and accounting; the invoked C++ nodes
performed signature and consensus validation during the recorded runs.

Extracted clones can share inodes because of tar hardlinks. Before any new Node
run, copy the chosen fixture to a new directory with an ordinary byte-copy
operation, such as Python `shutil.copytree` with its default `copy2` function.
Do not run a mutating benchmark on an archived clone or use a hardlink copy.
The original measurement driver already creates separate byte copies.

## Retained corrections and paper

The first development startup smoke failed the chainstate ownership/permissions
check on WSL's Windows-mounted filesystem. A fresh ext4 run passed. The first
paper helper stopped before compilation because PyMuPDF was unavailable; the
replacement uses installed Poppler. Qualification summary processing initially
counted two Bash xtrace lines as checksum results. Its corrected derivation
reads the same unchanged qualification evidence. These failures and corrections
are retained without relabeling them as passing runs.

Both final Tectonic 0.17.0 builds used cached resources and
`SOURCE_DATE_EPOCH=1796342400`, with no reported warnings. They produced an
identical 50-page, 307,826-byte PDF, SHA-256
`db84bf9978e83e95f01124eb2c5e882654756d2870e9be2d1e5e5313e5e197b5`.
The source SHA-256 is
`6d4fb67b93272f56e1a8448f56a9f69f70f6aac81b6f12173ba3e12044b00538`.
All pages were rendered at 90 dpi; 36 changed pages were checked on contact
sheets, with full-page review of the changed description, experiment and table.
These are internal validation and review results. Production security review,
sustained public testing and mainnet approval remain separate requirements.
