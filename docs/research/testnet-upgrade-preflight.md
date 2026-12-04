# Testnet upgrade preflight evidence

Observed on December 3, 2026, between 19:20 and 19:23 America/New_York.

The [Linux upgrade procedure](../deployment/testnet-v1-linux.md#upgrade-an-existing-seed-and-retain-a-rollback-point)
requires passing Core validation and an attested package from the same source
revision. It preserves the complete stopped data directory, installed package
and systemd configuration before comparing old and new verification clones.

## Package and compiler results

The [package dispatch for `be07ec83cfd855d92c74da1b5823388a52729e05`](https://github.com/cupidthecat/cupidcoin/actions/runs/47231202370)
passed both native Linux builds and the default-branch attestation job. Local
verification of its x86-64 archive checked the repository, signer workflow,
main branch, full source digest and GitHub-hosted runner constraint. The
archive's SHA-256 was
`439e0fa60e041e65440303b736bc9572787c5f44070d848edd1258ba1bce5cd2`.
Its exact nine-member layout, file digests, permissions, architecture and ELF
runtime requirements matched the build inventory. Both executables started
successfully under WSL.

That source's [Core run](https://github.com/cupidthecat/cupidcoin/actions/runs/47230884596)
failed: GCC passed 69 of 70 suites, and the combined Qt wallet fixture reached
its 179.99-second timeout. The package therefore does not qualify for the
documented upgrade. [PR #145](https://github.com/cupidthecat/cupidcoin/pull/145)
divided the independent Qt fixtures into separately timed tests while retaining
their assertions and per-test deadline.

The guide's Core predicate was evaluated with `jq -e` against retained GitHub
run records:

| Source revision | Core run | Predicate result |
| --- | --- | --- |
| `be07ec83cfd855d92c74da1b5823388a52729e05` | [47230884596](https://github.com/cupidthecat/cupidcoin/actions/runs/47230884596) | False; exit 1 |
| `366e795d27638320f619d86d1d01636870dc4051` | [47235420924](https://github.com/cupidthecat/cupidcoin/actions/runs/47235420924) | True; exit 0 |

This checks the source identity, event, branch, completed result and all three
required compiler jobs. Seven Bash examples in the revised procedure passed
`bash -n`. The schema checks on verification clones run as the data owner so
SQLite sidecars do not acquire root ownership.

## Public service observation

The server still ran
`901127c416ee22abb315bbe182f0ba4dbe08dff9`. The running executable's digest
matched its installed inventory. The service was active with zero reported
restarts, and the same process owned its IPv4 and IPv6 listeners. The installed
base unit matched the candidate's packaged unit; its public endpoint overrides
were separate.

A fresh, bounded probe of `45.56.117.237:39454` downloaded and independently
verified 14 blocks in 2.849 seconds, with 12,526 charged protocol bytes. It
selected height 14 and tip
`00022698ad5379c692e265189b438731abefd73c380916be2b8be305a4b46aead1e9599c222f9808c6d5671ff396060e`.

The IPv6 attempt failed with `Network is unreachable`; the local WSL route
check confirmed that no route was available. The overall probe returned exit
2, so the external IPv6 and cross-address ancestry checks remain incomplete.
Two addresses on this server represent one operator.

The service was not stopped or upgraded during this observation. The complete
copy, clone verification, package switch, restart and rollback sequence still
needs a maintenance rehearsal. The live database was not opened, so the
procedure's schema-v2 precondition remains a check for the stopped clones.
These results do not establish sustained uptime, independent public operators
or production readiness.
