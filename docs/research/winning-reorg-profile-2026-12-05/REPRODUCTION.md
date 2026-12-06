# Artifact and reproduction notes

The current data directory is an inspection bundle prepared from closed
evidence. It contains no executable, full source archive, wallet directory,
private wallet material or retained live database.

The three datasets preserve the failed baseline, accepted corrected focused
diagnostic and subsequently verified public fixture export:

| Dataset | Original catalog checked | Retained command streams | Purpose |
| --- | ---: | ---: | --- |
| data | 919 files | 902 | Failed baseline profile and derived lineages |
| corrected-data | 934 files | 914 | Corrected focused profile, source composition and separate regression |
| fixture-data | 14 files | Export/verify streams | Closed clone-only export plus two public history archives |

The normalization helpers checked each complete original catalog before
copying selected evidence, and checked the recorded build, summary, control
and lineage identities. Command streams use deterministic tar/gzip containers.
Original artifacts remain unchanged.

The provenance file records original and public SHA-256/size for each copy
and command-log member. Local home prefixes and the workstation hostname are
replaced with placeholders. The imported historical helper's fixed,
disposable test-password literal is replaced with a public placeholder.
No timing, count, outcome, block identity, source hash or criterion is
changed. Gzip timestamps are zero and tar member metadata is fixed. Each
dataset has its own manifest and original/public provenance. The corrected
password-literal transformation and prior public hashes are recorded in
normalization-correction.json; this correction did not modify raw evidence.

The copied Python controls are normalized historical inspection sources.
Their embedded hashes describe the originals, so they are not a portable
runner that can be launched unchanged. A future adapter must record its own
hash and explicitly rebind paths/identities without relaxing the workload,
state checks, recorder checks, response thresholds or supervision.

## Minimum public evidence

| Purpose | Artifacts |
| --- | --- |
| Establish measured code | Exact base commits, full tested production patch, instrumentation patches, source hash manifests, build records, compiler/dependency identities and configuration/build commands |
| Inspect observation | Inner result, supervisor result, full event stream, raw receiver profiler stderr, parsed profile records, service output and command logs |
| Audit reconstruction | Frozen plan, input manifest, execution specification, original controls/helper and their original hashes |
| Audit derived lineages | Full lineage analysis, compact summary and analysis source; distinguish derived IDs from recorded counts |
| Reproduce public history | Both compressed public archives, their decoded byte hashes, archive commitments and the verified clone-only export record |
| Bind transformed publication | Original/public provenance, public file inventory and an offline verifier |

The [3,511-record provider archive](fixture-data/before-cycle-1.archive.gz)
decodes to 2,201,471 bytes, SHA-256
218419304c427897f415049639f9afce76d43709736684260495beacd0a8ba3e.
Its archive commitment is
7ffb931e5173ca69407bd72491c9b1702c87bd138515ff16d53bfffa365b33e45b080dabb6d8a0931759159aa5513605.

The old-selected input used in the baseline was a six-file stopped snapshot,
not an archive. Its complete file inventory is in the input manifest; the
SQLite file is 4,771,840 bytes, SHA-256
4751369e31c986ee00479916eb4053f4f8e289d832d8afaa9bcbaa9a3bda19a8.
The subsequent [old-selected archive](fixture-data/old-selected-3000.archive.gz)
decodes to 1,871,732 bytes, SHA-256
2f8105884a2ddce5a4774a9e5065d3a36962f38f55a6e79400628351d5ddccca.
Its archive commitment is
524efd5f9039876981d33302b284d2b51edf13221de1a63c0db7716fe2f670c04ed38d690bfd44bcc4c3a5d381803bcf.

## Completed fixture export

The [closed export record](fixture-data/evidence/export-result.json) used the
already verified archive executable c0c6c9e8…0e69 and a new clone of the stopped
snapshot. It verified all six original files and the clone, exported the clone,
then verified the archive's exact commitment. Both helper commands returned
zero. The inner result and fresh-process-group supervisor passed; the outer
bound was 180 seconds and the two command bounds were 120 and 60 seconds.
No peer, mining or wallet command was part of this export.

All original snapshot files and the complete provider archive had unchanged
hashes afterward. The old-selected archive contains 3,000 records and the
expected selected tip
071c748c71f8fedb987aff6ea86a97b06c77d10de86a7643a9ce7a66880a8f6e466e084a7359016518f03a99c5d57323.
Height 3,000 was established separately by a read-only canonical-parent walk
through the stopped SQL history. The archive report does not contain a
height field, and is not cited as its source.

An archive restore will reproduce canonical accepted history but need not
reproduce the original SQLite pages or fee/policy file bytes. Any portable
reconstruction using the exported archive must state that difference. It
must re-establish the same 3,200 accepted records, selected tip, restart anchor,
pruned body/tree identities and expected restored-body set before measurement.
Do not label a new archive-based fixture byte-identical to the original
six-file snapshot. The supplied archives make canonical reconstruction
available; no archive-based timing rerun is claimed here.

## Offline inspection

From this directory, run the combined verifier. It checks the complete
public inventory, byte-preserving Git attributes, report links and all
three underlying evidence verifiers. It reads and decompresses local
artifacts without executing historical controls, restoring a database or
contacting a service. Use normal Python without optimization:

~~~bash
python3 -B verify_all.py
~~~

To make the public inputs available to a separately reviewed reproduction,
decompress them in a fresh output directory and check their decoded hashes:

~~~bash
gzip -dc fixture-data/old-selected-3000.archive.gz > "$PROFILE_INPUTS/old-selected-3000.archive"
gzip -dc fixture-data/before-cycle-1.archive.gz > "$PROFILE_INPUTS/before-cycle-1.archive"
sha256sum "$PROFILE_INPUTS/old-selected-3000.archive" "$PROFILE_INPUTS/before-cycle-1.archive"
~~~

Set PROFILE_INPUTS to that new directory first. Use the complete hashes and
commitments above when verifying the files with the history helper. These
inputs contain public regtest accepted history, not wallets or database pages.

## Source reconstruction

Full source archives are unnecessary. For the failed baseline, obtain commit
4d3ed9ecc194ddd6a1c82a69c311ee5115038c70, apply the instrumentation patch,
and compare the changed source identities with the build record. The
original build used:

~~~bash
cmake -S "$PROFILE_SOURCE" -B "$PROFILE_BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON -DBUILD_TESTING=OFF \
  -DCUPID_QT_WALLET=OFF -DCUPID_BENCHMARKS=ON \
  -DCUPID_SANITIZERS=OFF -DCUPID_FUZZING=OFF \
  -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DOPENSSL_ROOT_DIR="$PROFILE_DEPS/openssl" \
  -DOPENSSL_CRYPTO_LIBRARY="$PROFILE_DEPS/openssl/lib/libcrypto.a" \
  -DOPENSSL_INCLUDE_DIR="$PROFILE_DEPS/openssl/include" \
  -DCMAKE_PREFIX_PATH="$PROFILE_DEPS/sqlite" \
  -DSQLite3_LIBRARY="$PROFILE_DEPS/sqlite/lib/libsqlite3.a" \
  -DSQLite3_INCLUDE_DIR="$PROFILE_DEPS/sqlite/include"
cmake --build "$PROFILE_BUILD" --target cupidcoin-reorg-profile --parallel 2
~~~

Use the retained compiler, dependency and environment identities when making
an exact build comparison; otherwise report the changed configuration.
The recorded environment used LC_ALL=C and SOURCE_DATE_EPOCH=1796524149.
For the corrected diagnostic, obtain
f1a4983f96113b57d0b82e8432c7c398ff03e9cf, apply the complete
corrected-data/build/production.patch, then its instrumentation.patch. The
complete production diff is bound to commit
c7028f4114b79f53c7c928833fd28e002ffa65d8. Alternatively start at that committed
equivalent and apply only the corrected instrumentation patch. Do not apply
the separately labeled runtime-only subset in place of the complete tested
patch. Compare the resulting source identities and build inputs with the
corrected build record before measuring.

Only the receiver process receives CUPID_REORG_PROFILE_HEIGHT=3001.
Preserve the plan's 900-second whole-run supervisor, 300-second preparation
and recovery bounds, two-second completed-probe threshold, five-second
exchange timeout, 512 MiB process limit and 4 GiB disposable-file limit.

Portable replay requires its own reviewed adapter and fresh execution
specification for the archive-based fixture. The two historical focused
measurements and public fixture export are complete. The ordinary shipping
package passed a [separate sustained qualification](../sustained-recovery-3e321eb98998-2026-12-05.md)
with fresh signed history and all original sustained-workload limits.
