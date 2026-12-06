# Public signed-history fixture export

Prepared on December 5, 2026 (America/New_York). This plan and its scripts are
for review. They do not authorize execution.

Produce one canonical archive of the existing 3,000-record old selected
regtest history. The original measured input was a stopped six-file snapshot;
an archive restore reproduces its accepted history, not its SQLite pages or
policy-file bytes. This export does not repeat a profile or establish a new
performance result.

## Frozen inputs

- Input manifest:
  `extended-recovery-worker/corrected-profile/input-manifest.json`,
  SHA-256 `fd3d303c98fa35b69201bf544d9b0ab54be38740aae840ec89f05d0b34b914b1`.
- Source snapshot:
  `/home/LOCAL_USER/cupid-extended-recovery-release-domvfz5t/prefix-old-selected-3000`.
  Require exactly the manifest's six regular files, their exact sizes and
  SHA-256 hashes, no symlinks or extra entries, and no WAL.
- Archive helper:
  `/home/LOCAL_USER/cupid-attested-release-binaries-xuf64x5b/cupidcoin-history`,
  9,152,112 bytes, SHA-256
  `c0c6c9e86b2ded965686d69e7d4a676a52da32f2e6cce89a4258d5aa152f0e69`.
- Also recheck the manifest-bound complete provider archive and preserve it.
  No command targets that original archive.

## One bounded operation

1. Verify the manifest, helper and original inventory. Read the original SQLite
   database with immutable/read-only access. Verify 3,000 accepted records,
   the frozen tip and work, and a 3,000-block canonical parent path to the
   frozen regtest genesis.
2. Create a new disposable Linux directory. Copy only those six files into its
   `snapshot` child and recheck every clone byte before invoking the helper.
3. Run `cupidcoin-history export regtest CLONE ARCHIVE`, with a 120-second
   command bound. Require 3,000 records, the frozen genesis, parameter identity,
   selected tip and work, a source-bound report, and a valid commitment.
4. Run `cupidcoin-history verify regtest ARCHIVE EXPORTED-COMMITMENT`, with
   a 60-second command bound. Require its complete report to equal the export
   report. Require the reported archive size to equal the actual regular file.
5. Recheck the original six files and complete provider archive. Copy only the
   verified new archive into this evidence folder with exclusive creation,
   compare the copied hash, and retain the disposable clone. Recheck originals
   in the final evidence path, including on an ordinary failure.

The supervisor imposes one 180-second monotonic deadline over preparation,
both helper commands, final input checks, evidence copying and worker cleanup.
Each command also rejects success after its own deadline. Five seconds of
termination grace is allowed only after a timeout; a timed-out run cannot pass.

For reliable outer cleanup, the worker and both ordinary helper children
inherit one fresh process group created by the supervisor. This is a deliberate
implementation clarification from the earlier proposal for a separate group
per command: the independent 120/60-second command limits are retained, and
the outer supervisor can terminate every descendant together. No service,
peer, wallet, mining command or network listener starts.

Require both inner and supervisor success, no leftover group, successful
command exits, exact original-input equality, and matching archive verification.
Keep every failure and the first attempt; no automatic retry. A nonempty WAL,
changed file, unexpected inventory or late completion fails closed.

## Retained output

Retain command stdout/stderr, JSON events, both result records, the frozen
control hashes, all before/after input identities, the clone path, selected
history proof, archive commitment and SHA-256. Retain paired UTC and monotonic
times without inferring the cause of any difference.

Only the canonical new archive is a public fixture candidate. The cloned
database and policy files remain local. Publication must identify archive
reconstruction as distinct from the original six-file snapshot and re-establish
the full initial prefix, anchor, pruning identities and expected recovered body
set before a future measured replay. Export and offline verification use the
same archive implementation; this is not an external security assessment.

