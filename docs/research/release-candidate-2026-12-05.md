# Release candidate evidence, December 5, 2026

The candidate is `4d3ed9ecc194ddd6a1c82a69c311ee5115038c70`, with source tree
`45e4a8c8895d73c83bd3d3b5f252b36053575333`. Its final Core validation and both
Linux package workflows passed. Four downloaded packages passed provenance
verification against that exact revision. The downloaded x86 node package also
passed a local history recovery check and separate fresh synchronizations from
both public IPv4 testnet seeds. These are testnet qualification results. They do
not approve release, mainnet genesis, activation, mining or payment.

The observations occurred on December 5 in America/New_York; retained timestamps
use UTC on December 6. Later documentation commits do not change this candidate
identity. [Source identities](release-candidate-2026-12-05/source-identities.json)
record the Git tree, relevant script and workflow hashes, and comparisons with
the earlier tested revisions.

## Hosted validation

| Workflow | Tested revision | Result |
| --- | --- | --- |
| [Core validation](https://github.com/cupidthecat/cupidcoin/actions/runs/47598459676) | `4d3ed9ecc194` | GCC, GCC ARM64 and Clang sanitizers passed, 3/3 jobs |
| [Linux testnet packages](https://github.com/cupidthecat/cupidcoin/actions/runs/47598498159) | `4d3ed9ecc194` | Native x86-64 and ARM64 builds, package qualification and attestation passed, 3/3 jobs |
| [Ubuntu testnet wallet packages](https://github.com/cupidthecat/cupidcoin/actions/runs/47598501023) | `4d3ed9ecc194` | Native amd64 and arm64 builds, installation/launch checks and attestation passed, 5/5 jobs |
| [Windows wallet storage](https://github.com/cupidthecat/cupidcoin/actions/runs/47598203273) | `3c3df9dfc4ae` | Windows x64 storage job passed, 1/1 |
| [macOS wallet storage](https://github.com/cupidthecat/cupidcoin/actions/runs/47598203230) | `3c3df9dfc4ae` | macOS x86-64 and arm64 storage jobs passed, 2/2 |

[Package workflow records](release-candidate-2026-12-05/package-workflows.json)
and the retained [Core](release-candidate-2026-12-05/workflows/core.json),
[Windows](release-candidate-2026-12-05/workflows/windows-wallet.json) and
[macOS](release-candidate-2026-12-05/workflows/macos-wallet.json) results give
the exact revisions, job conclusions and step outcomes. Core's successful
steps include native IPv4/IPv6 namespace checks, cryptographic interoperability,
benchmark checks and Clang's codec and chainstate fuzz smoke. The GCC x86 job
includes Qt. These are the workflow's finite checks, not an independent audit.

Windows and macOS tested the full revision
`3c3df9dfc4aee1f981278a643dd8a3fcf9360441`. Its comparison with the candidate
changes only seven files under `docs/`; all other tracked paths, including the
source, tests and workflow definitions, are identical. The same holds for the
local Debug qualification source `3cf29bc06e1158c141eae8ae3cc827ce6578c298`.
These comparisons do not turn earlier runs into runs of the candidate commit.

## Package identities and provenance

The [verification receipt](release-candidate-2026-12-05/verified-packages.json)
contains the complete filenames and expected signing workflows. The node
archives use suffix `4d3ed9ecc194`; both wallet packages have version
`0.1.0~testnet.1796524149+git4d3ed9ecc194`.

| Package | SHA-256 |
| --- | --- |
| Linux node x86-64 | `5049e65b4f23f24bd86895b7e19b1df07f9a74de7212de5f26faf6d9d09773cb` |
| Linux node ARM64 | `bc7264640baafb2f4c10f4132323c536619b6b4eeb3239d9e8c90fd957a6972e` |
| Ubuntu wallet amd64 | `9ef59c63cead1e7627169f44f9e87d0f1bcdba2603bc068ec569fc12d694d741` |
| Ubuntu wallet arm64 | `27aedef8565f432006292909b62d125be17135b6818f9cb6dd83e8d67be41b2b` |

`contrib/verify-testnet-release.py` checked each downloaded manifest and invoked
`gh attestation verify` with the repository, expected signer workflow,
`refs/heads/main`, the full candidate revision and
`--deny-self-hosted-runners`. It required the exact basename and SHA-256 in the
same verified statement subject, four distinct digests, and unchanged package
bytes after verification. The [verification environment](release-candidate-2026-12-05/verification-environment.json)
records GitHub CLI 2.100.0, Python 3.14.3 and the verifier's hash.

The four downloaded [attestation bundles](release-candidate-2026-12-05/attestations/)
are retained byte-for-byte. Each workflow signs one statement containing its
two package subjects, so the two saved bundles within each package family are
identical. Their statements bind the workflow, source revision, main branch,
GitHub-hosted runner environment and workflow invocation. A second verification
used these saved bundles against all four downloaded packages with the same
constraints and exact subject checks; its [receipt](release-candidate-2026-12-05/retained-bundle-verification.json)
records the bundle hashes. The package receipts, workflow JSON, qualification
reports and this document are unsigned evidence; they are not additional
attested subjects.

Each package workflow rebuilt its release at two paths, including pinned
dependency rebuilds, and compared the resulting bytes before attestation.
This establishes repeatability within those project-operated workflows. No
independently operated rebuild was performed. Package binaries are kept out of
this evidence directory; obtain them from the linked workflow artifacts or an
archive that preserves the exact filenames and digests.

## Downloaded-package execution

Local checks used Linux x86-64 under WSL2, kernel
`5.15.153.1-microsoft-standard-WSL2`, with Python 3.12.3. Inspection verified
every inventoried member of both node archives against `BUILD-INFO.json`, and
checked the Debian package name, version and architecture for both wallet
packages. [Internal identities](release-candidate-2026-12-05/package-internal-identities.json)
retain those inventories, linked static library hashes, build toolchains and
ELF runtime requirements. Local execution used the x86 node archive; ARM64
execution and wallet installation/launch are covered by the native hosted jobs.

The [local node qualification](release-candidate-2026-12-05/local-x86-package-qualification.json)
verified the existing regtest, private-test and testnet-v1 genesis identities.
Its three-record regtest archive passed memory and disk verification, correct
commitment acceptance, wrong commitment rejection, restoration/full node
verification, disk scratch cleanup, body lookup, wrong body checksum rejection
and recovery of the expected source body. The downloaded hosted reports are
retained for [x86-64](release-candidate-2026-12-05/node/linux-x86_64/qualification.json),
[ARM64](release-candidate-2026-12-05/node/linux-aarch64/qualification.json),
[wallet amd64](release-candidate-2026-12-05/wallet/wallet-install-amd64/qualification.json)
and [wallet arm64](release-candidate-2026-12-05/wallet/wallet-install-arm64/qualification.json).
Wallet reports include the observed testnet window and installed Qt source;
their `rpc_status: unknown` is not evidence of a connected wallet session.

The extracted node executable SHA-256 was
`ea1ae705cfb3677d851359844f21e2f3e2fdd4673c61ccd5b80879832c1e8924`.
Between 02:40:49 and 02:40:56 UTC, a
[bounded pull-only probe](release-candidate-2026-12-05/public-peer-probe.json)
used separate empty local databases for `45.56.117.237:39454` and
`3.144.252.148:39454`. Each accepted 4, 4, 4 and 2 blocks in successive passes,
then full verification returned height 14, work `0x329dd` and tip
`00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e`.
The ancestry comparison was identical. The [execution record](release-candidate-2026-12-05/local-execution.json)
reports exit 0; stderr was empty. The two endpoints and observer have the same
operator. This short sequential IPv4 observation adds no evidence of independent
operators, public IPv6 reachability, sustained mining or network-wide agreement.

## Reproducing the checks

Use a clean checkout of the full candidate revision and keep this evidence
directory separately. In the commands below, `source_dir` is that checkout,
`evidence_dir` is this report's adjacent data directory, and `download_dir` is a
new empty directory. The package workflows retain artifacts for 14 days; after
expiry an exact-byte archive is needed. Rebuilding later does not reproduce the
historical workflow identities or peer observations.

```sh
git -C "$source_dir" rev-parse HEAD
# Must print 4d3ed9ecc194ddd6a1c82a69c311ee5115038c70.
gh run download 47598498159 --repo cupidthecat/cupidcoin --dir "$download_dir/node"
gh run download 47598501023 --repo cupidthecat/cupidcoin --dir "$download_dir/wallet"
python3 "$source_dir/contrib/verify-testnet-release.py" \
  --revision 4d3ed9ecc194ddd6a1c82a69c311ee5115038c70 \
  --node-dir "$download_dir/node" --wallet-dir "$download_dir/wallet" \
  > "$download_dir/verified-packages.json"
python3 "$evidence_dir/verify-evidence.py" --source-dir "$source_dir"
```

To check a saved bundle against the x86 node archive:

```sh
gh attestation verify \
  "$download_dir/node/linux-x86_64/cupidcoin-testnet-v1-linux-x86_64-4d3ed9ecc194.tar.gz" \
  --bundle "$evidence_dir/attestations/sha256-5049e65b4f23f24bd86895b7e19b1df07f9a74de7212de5f26faf6d9d09773cb.jsonl" \
  --repo cupidthecat/cupidcoin \
  --signer-workflow cupidthecat/cupidcoin/.github/workflows/testnet-packages.yml \
  --source-ref refs/heads/main \
  --source-digest 4d3ed9ecc194ddd6a1c82a69c311ee5115038c70 \
  --deny-self-hosted-runners --format json
```

Repeat for the other three packages, using each package's bundle and signer
workflow from the receipt. Require its exact basename and digest in the same
verified statement subject, as `check_verified_subject` in the source verifier
does. Checking a manifest alone is insufficient.

On Linux x86-64 with `dpkg-deb` and the node runtime libraries available, repeat
the local checks with a new output directory:

```sh
python3 "$evidence_dir/exercise-downloaded-candidate.py" \
  --source-dir "$source_dir" --packages-dir "$download_dir" \
  --output-dir "$rerun_dir"
```

This retains the original workload and probe limits: eight passes per peer,
four blocks, 1 MiB and 5 seconds per pass, a minimum height of 14, ancestry
comparison and a 180-second outer timeout. The portable driver changes only
input/output path handling. A later peer run can legitimately observe a
different tip. Use the recorded hashes and states to assess this historical run.

[Provenance](release-candidate-2026-12-05/provenance.json) records original and
published hashes, newline normalization and the portable driver's changes.
[SHA256SUMS](release-candidate-2026-12-05/SHA256SUMS) covers the published data.
The evidence checker checks retained-file integrity and consistency; it neither
verifies cryptographic signatures nor executes package binaries. Use GitHub CLI
for the signature checks.

Independent security reviews, independently operated rebuilds and deferred
sustained trials with independent nodes and miners remain open. Small regtest
recovery fixtures and successful hosted jobs do not establish long-duration
behavior, large-state performance or physical power-loss recovery. The
[external review brief](../production-review.md) identifies the exact candidate
and trust boundaries; the separate [launch approvals](../launch-readiness.md)
still apply.
