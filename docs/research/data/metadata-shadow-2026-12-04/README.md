# Metadata shadow experiment: retained evidence

This package records the internal export/import experiment at implementation
revision `ec5117a4d357bffe94ae7b7906f75f7c60425722`. The
[format and measurement report](../../restart-metadata-shadow.md) explains its
contract. These files supply evidence for that experiment; they are not node
release binaries or a supported recovery interface.

Every measured open uses the ordinary unanchored schema-v3 indexed path. That
path validates all retained block transactions, including input signatures on
losing branches. Export and comparison happen afterward. An imported artifact
never supplies startup authority, establishes freshness or replaces selected
state. The additional work cannot demonstrate a saving from skipped startup
verification or reconstruction.

## Check the published package

The checker uses Python's standard library and SQLite interface. It was run
with Python 3.12.3 on Linux under WSL2. Give it a new output directory whose
existing parent is on ext4; the package itself may be stored elsewhere.

From this directory:

```sh
sha256sum -c SHA256SUMS
python3 -I -B verify-package.py --package "$PWD" \
  --output /path/to/fresh/ext4/metadata-shadow-check --require-published
```

The second command refuses an existing output. It checks the complete outer
manifest, archive inventory, gzip stream, tar members, hardlink destinations,
extracted bytes and both inner manifests. It then independently reconciles the
52 retained commands, two seed exports, 36 ordinary observations and 12
allocation observations. Its fixed read-only SQL queries recompute the restart
transcripts and compare retained state. It checks every artifact's framing,
reachable tree, semantic contents and generation binding, and derives the
timing ranges again from the raw reports. No archived executable or helper is
run.

The `publication-check` directory preserves the initial check of the four-file
archive package and its detailed measurement reconciliation. The final
`--require-published` invocation also covers the installed README, verifier,
installation helper, those receipts and the complete outer manifest.

## Retained contents

| Archive path | Contents |
| --- | --- |
| `measurements/` | Complete command records, signed fixtures, closed clones, artifacts, before/after catalogs, copied provenance, environment and derived comparisons |
| `qualification/` | Complete local qualification records, including both failed GCC attempts and the successful attempt-03 GCC/Clang runs, plus copied startup smoke trees |
| `metadata-observers/` | Complete metadata observer trees reached by those four compiler attempts |
| `development/` | Initial targeted checks, the original failed observer assertion, its corrected 39-command run, and the checked retention copies |
| `paper/` | Frozen LaTeX source, both cached builds, prior PDF, rendered pages, page comparisons and actual visual-review/publication receipts |
| `sources/` | Source archive and creation receipt, helper sources, reconciliations, selected source/build records and dependency notices |
| `external/` | The two measured GCC executables at their original absolute paths with the leading slash removed |

The archive's root `SHA256SUMS` covers every logical file except itself.
`measurements/SHA256SUMS` covers every logical measurement file except that
manifest. `inventory.json` distinguishes regular payloads from byte-identical
hardlinks and records all original source mappings. `packaging.json` records
the archive's exact length and digest, input checks and full-stream
verification. Timestamps and modes are normalized; original filesystem
ownership and crash durability are not reproduced.

**Copy any extracted fixture or clone to a fresh directory before running a
Node on it.** Tar hardlinks preserve identical inputs economically, but writing
one extracted name can change another. Verification opens these databases
read-only and never starts a Node.

## What the records establish

The finite measurement matrix has two signed fixtures: 64 regular blocks, and
256 regular blocks with two inactive branches of depth 32. Both add two initial
blocks, spend twice per regular block and retain one live UTXO. Each ordinary
configuration has three observations; allocation instrumentation has one
separate observation per configuration. Fresh processes use equal-length
clone and artifact basenames. Constructor, complete shadow call and Node close
are observed separately. Native clock intervals divide the shadow call into
capture, the full operation, and final checks plus snapshot/session release.

The two early GCC qualifications failed on Unix socket pathname limits: 52 of
56 suites passed in the first, and 55 of 56 in the second. A shorter owned
temporary root and an explicit byte-budget check corrected the harness
environment. Their failed statuses remain in the records. The earlier
development observer failed because one expected error substring did not match
the actual content-hash rejection; the corrected assertion preserves that
rejection and used the same compiled binaries.

The first qualification-record reconciliation stopped while formatting an
integer checkpoint key in a Python diagnostic label. The second tried to
decode binary `blocks.log` fixture data as text. Both sources and failed
receipts are retained. The corrected checker selects captured process streams
by their role and continues to hash all fixture bytes. These corrections did
not change the test results or require another build or test run.

The first publication-check command stopped before archive access because two
Python list expressions lacked closing brackets. The original helper and
terminal failure are retained with the corrected helper and subsequent checks.
No implementation, measurement or qualification result changed.

The corrected verifier also passed five positive controls and 40 expected
rejections. The retained control source and report cover in-memory artifact
framing and tree semantics, altered command records, native timing and gzip
boundaries. They complement the complete package check and do not test
consensus, signatures, filesystem extraction or crash durability.

The source archive is an explicitly listed tracked subset, excluding `docs`;
it is not a full repository export. Paper sources and raw publication records
are retained separately. Both measured executables are included as provenance.
Other qualification executables and the complete compiler/system environment
are not archived. Clang instruments project code with AddressSanitizer and
UndefinedBehaviorSanitizer and enables leak detection; reused OpenSSL and
SQLite static libraries are not themselves instrumented. Local qualification
excludes Qt, optional independent cryptographic interoperability and fuzzing.

The checks establish retained-byte identity and consistency of the recorded
observations. They do not independently attest compilation ancestry or
reimplement consensus or ML-DSA. Three ordinary observations are descriptive,
OS caches are uncontrolled, and allocation instrumentation changes execution.
Whole-process memory, SQLite allocations and process-attributed I/O do not
identify a spool-only memory bound or device write amplification. These local
fixtures are not sustained public-network validation, physical power-loss
qualification or independent cryptographic/security review.
