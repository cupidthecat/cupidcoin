# Independent review preparation

Review candidate `3e321eb98998db10019da058881cd97ea0348ef8` from a clean
checkout, with source tree `81e6b08b5eceb6ff1939cbd2c691c710f8669598` and
`SOURCE_DATE_EPOCH=1796533493`. The exact-source
[node packages](https://github.com/cupidthecat/cupidcoin/actions/runs/47611337325),
[wallet packages](https://github.com/cupidthecat/cupidcoin/actions/runs/47611340253),
[core validation](https://github.com/cupidthecat/cupidcoin/actions/runs/47611299687),
[Windows wallet storage](https://github.com/cupidthecat/cupidcoin/actions/runs/47611299667)
and [macOS wallet storage](https://github.com/cupidthecat/cupidcoin/actions/runs/47611299727)
completed all 14 applicable jobs successfully. All four package subjects and
their saved attestation bundles were verified against this source, the expected
workflow, `refs/heads/main` and hosted-runner policy. Package signatures bind
the package subjects; local qualification reports are separate, unsigned
evidence. Project-operated repeat builds have not satisfied the independent
rebuild gate.

Record the full commit, dependency and binary digests, host, commands, outputs
and exceptions. Existing developer tests, internal reviews and this checklist
are not an external security audit or release approval. The earlier
[candidate report](research/release-candidate-2026-12-05.md) describes
`4d3ed9ecc194ddd6a1c82a69c311ee5115038c70`; its package identities must not be
substituted for this candidate's.

## Review evidence and acceptance

| Area | Entry points and existing evidence | Required independent assessment |
| --- | --- | --- |
| Authorization | `src/crypto.cpp`, `src/consensus.cpp`, `src/wallet_payment.cpp`; official ML-DSA vectors, Wycheproof and separate implementation tests in [validation](validation.md) | Transcript separation, canonical encodings, previous-output binding, provider error handling, mutation and side-channel review |
| Consensus | `src/chain.cpp`, `src/pow.cpp`, `src/consensus.cpp`; branch, target, monetary and invalid-block fixtures | Independent rule implementation or vectors, cumulative work, tie behavior, timestamp and difficulty edges, cross-profile rejection, overflow and adversarial sequences |
| Storage | `src/chainstate.cpp`, `src/branch_state.cpp`, `src/persistent_undo.cpp`; [startup scan accounting](research/startup-storage-report.md), [persistent forks](research/persistent-forks.md) | Corrupted records, rollback and ambiguous commit acknowledgements, restart, full replay and reindex, resident-state growth, deep forks, physical power loss and disk-full recovery |
| Retained undo during branch repair | `src/chainstate.cpp`, `src/persistent_undo.cpp`, `src/history_archive_main.cpp`, `include/cupid/chainstate.hpp`; [PR #234](https://github.com/cupidthecat/cupidcoin/pull/234), [archived branch recovery](research/archived-branch-recovery.md), [branch retention](research/branch-state-retention.md); storage, runtime and archive CLI regression fixtures | Full replay before retention, current-row and omission-marker authentication, exact conditional updates and write accounting, atomic undo/tree rollback, 256 KiB allowance and fallback, per-read commitment checks, pruning/restart-anchor invariants and service response bounds |
| Metadata restart import | `src/restart_metadata_shadow.cpp`, `src/restart_metadata_shadow_access.cpp`, `src/restart_cache_descriptor.cpp`, `src/restart_metadata_cli.cpp`, `src/main.cpp`, `include/cupid/chainstate.hpp`; [restart descriptor](research/restart-cache-descriptor.md) | Exact-generation descriptor and retained-digest authority, artifact closure and resource limits, pinned-snapshot rechecks, independent full replay and selected-state validation, corrupt/stale/missing input rejection, partial export and cleanup failures |
| Wallet | `src/hd_wallet.cpp`, `src/wallet_file.cpp`, `src/wallet_derivation.cpp`, `src/wallet_payment.cpp`, `src/local_rpc.cpp`; [offline payment](research/offline-payment.md) and [Qt wallet](qt-wallet.md) | Independent format and cryptographic review, entropy, recovery bounds, change authorization, authenticated previous outputs, multiple issuing copies, local credential boundary, interrupted publication, exact signed-byte recovery |
| Peer operation | `src/network_*.cpp`, `src/peer_cache.cpp`, `src/peer_discovery.cpp`; [peer probe](research/testnet-peer-probe.md), [listener qualification](research/testnet-dual-stack-2026-12-03.md) | Distinct operator and route independence, protocol parser and resource exhaustion, stale or poisoned discovery, partition and reconnect, invalid or conflicting branches, sustained throughput, WAN IPv6 |
| Economics and release | [whitepaper](whitepaper.pdf), [roadmap](roadmap.md), [Linux deployment](deployment/testnet-v1-linux.md) | Independent review of issuance proposals, hashpower economics, operational limits, release provenance and reproducibility; no permanent launch parameters without owner approval |

On schemas v6 and v7, existing bounded branch recovery may retain canonical
undo that it has already derived through full block validation. Review the
canonical body checksum, undo digest and item count, branch lineage and
resulting root before publication. The current row's arrival, work, state
commitment and undo representation must still match the accepted history.
A malformed omission marker or differing retained undo must fail even when
the row would exceed the byte allowance; recovery must not overwrite damage
introduced after open.

New undo payload is limited to `MAX_BRANCH_RESTORED_UNDO_BYTES`, 256 KiB per
repair transaction. A valid record that does not fit stays omitted; a later
smaller record may fit, and tree repair continues. This bounds added canonical
payload, not total database size, SQLite overhead, replay memory or runtime.
Encoding is per block, under the existing 16 MiB format limit. Retained reads
still verify their commitments and decode fresh values. Ordinary demand replay
does not write undo.

Review exact conditional updates, scoped-writer ownership and total SQL change
accounting, including triggers, ignored or denied updates and faults after
earlier successful writes. Undo and tree changes must commit or roll back
together; an undo-only retry must commit its reported bytes. Check
`restored_undos` and `restored_undo_bytes` against exact durable canonical bytes,
not just a final successful reopen. Live repair of an already materialized
target remains a no-op. Later history pruning may omit the retained undo again;
history-before-tree pruning and authenticated parent-state prerequisites still
apply. Neither retention nor a retry changes accepted commitments, the selected
ledger or the independently retained restart anchor.

Metadata import is explicit and limited to unanchored, disk-selected indexed
v3 startup. The caller must retain the exact-generation descriptor digest
independently of the primary database and artifact. A digest supplied alongside
an old database and old artifact cannot establish freshness; correct retention
and generation selection remain caller responsibilities. Review unchanged-tip
losing arrivals as well as selected-tip changes. Every canonical block and
selected-state dependency still requires independent full validation before
startup completes. A missing, corrupt or stale supplied artifact must reject
the open rather than silently selecting another trust path.

## Reproduction and reporting

Follow [the test-node guide](test-node-guide.md) to build with the pinned
OpenSSL and SQLite dependencies. Run the full GCC and Clang sanitizer suites,
the codec and chainstate fuzz targets, wallet storage tests on each supported
platform, and the IPv4/IPv6 namespace tests. Record skipped tests and causes;
do not treat a skipped namespace or cancelled hosted job as passing evidence.
Use disposable test profiles, with mainnet disabled, throughout.

For branch repair, cover live and offline paths, exact byte/count reporting,
multiple large signed deltas that exhaust the allowance, a later smaller
record, undo-only retries, repeat pruning and materialized-target no-ops.
Include typed missing bodies and corruption of a later replayed row or root
after open, so success on earlier rows cannot conceal a partial write.
The [shipping-package qualification](research/sustained-recovery-3e321eb98998-2026-12-05.md)
passed three 300-second active windows, sixty signed growth payments, nine
repairs and 27,033 probes under the unchanged two-second gate. It is finite
local evidence from one operator. The [focused diagnostic](research/winning-reorg-profile-2026-12-05.md)
and earlier failed shipping baseline retain their separate configurations
and outcomes; neither substitutes for independent operational assessment.

The downloaded x86 node has passed local test-profile and disk-history checks.
Fresh pull-only synchronizations against each public IPv4 seed agreed at
height 14. These short checks involved one operator. For independent peer
assessment, select endpoints operated separately and record who controls each,
the observed route family, test window, binary revision and whether
synchronization and local full verification finished. Record divergent valid
views separately from connection failures. Do not infer independence from
addresses alone, or advertise IPv6 before successful external verification.

Recovering a deterministic ML-DSA vault from a seed or encrypted backup is not
equivalent to recovering all issued addresses from chain activity. Include
issued but unused addresses, explicitly bounded scans, changed selected tips,
old backups and more than one issuing copy in the wallet review. Require a
conservative independently established issuance bound before resuming issuance.

For each finding, include severity, affected revision, reproducible steps,
observed and expected behavior, exploit prerequisites, a minimal fix or design
requirement and a regression test. Retest the patched revision independently.
Unresolved consensus or custody risks block launch. Independent security
reviews and independent rebuilds remain unmet release gates despite successful
project-operated builds and signature verification. Sustained testnet trials
with independent operators are deferred by the owner and remain open.
Release qualification does not authorize genesis creation, activation,
inaugural mining or payment; those follow the separate approvals in the
[launch requirements](launch-readiness.md).
