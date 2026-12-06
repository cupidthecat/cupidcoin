# Independent review preparation

December 5, 2026. Review candidate
`4d3ed9ecc194ddd6a1c82a69c311ee5115038c70` from a clean checkout. The
[candidate evidence](research/release-candidate-2026-12-05.md) identifies its
signed testnet packages, hosted checks and local observations. Record the full
commit, dependency and binary digests, host, commands, outputs and exceptions.
The existing developer tests and this checklist are not an external security
audit or release approval.

## Review evidence and acceptance

| Area | Entry points and existing evidence | Required independent assessment |
| --- | --- | --- |
| Authorization | `src/crypto.cpp`, `src/consensus.cpp`, `src/wallet_payment.cpp`; official ML-DSA vectors, Wycheproof and separate implementation tests in [validation](validation.md) | Transcript separation, canonical encodings, previous-output binding, provider error handling, mutation and side-channel review |
| Consensus | `src/chain.cpp`, `src/pow.cpp`, `src/consensus.cpp`; branch, target, monetary and invalid-block fixtures | Independent rule implementation or vectors, cumulative work, tie behavior, timestamp and difficulty edges, cross-profile rejection, overflow and adversarial sequences |
| Storage | `src/chainstate.cpp`, `src/branch_state.cpp`; [startup scan accounting](research/startup-storage-report.md), [persistent forks](research/persistent-forks.md) | Corrupted records, rollback and ambiguous commit acknowledgements, restart, full replay and reindex, resident-state growth, deep forks, physical power loss and disk-full recovery |
| Metadata restart import | `src/restart_metadata_shadow.cpp`, `src/restart_metadata_shadow_access.cpp`, `src/restart_cache_descriptor.cpp`, `src/restart_metadata_cli.cpp`, `src/main.cpp`, `include/cupid/chainstate.hpp`; [restart descriptor](research/restart-cache-descriptor.md) | Exact-generation descriptor and retained-digest authority, artifact closure and resource limits, pinned-snapshot rechecks, independent full replay and selected-state validation, corrupt/stale/missing input rejection, partial export and cleanup failures |
| Wallet | `src/hd_wallet.cpp`, `src/wallet_file.cpp`, `src/wallet_derivation.cpp`, `src/wallet_payment.cpp`, `src/local_rpc.cpp`; [offline payment](research/offline-payment.md) and [Qt wallet](qt-wallet.md) | Independent format and cryptographic review, entropy, recovery bounds, change authorization, authenticated previous outputs, multiple issuing copies, local credential boundary, interrupted publication, exact signed-byte recovery |
| Peer operation | `src/network_*.cpp`, `src/peer_cache.cpp`, `src/peer_discovery.cpp`; [peer probe](research/testnet-peer-probe.md), [listener qualification](research/testnet-dual-stack-2026-12-03.md) | Distinct operator and route independence, protocol parser and resource exhaustion, stale or poisoned discovery, partition and reconnect, invalid or conflicting branches, sustained throughput, WAN IPv6 |
| Economics and release | [whitepaper](whitepaper.pdf), [roadmap](roadmap.md), [Linux deployment](deployment/testnet-v1-linux.md) | Independent review of issuance proposals, hashpower economics, operational limits, release provenance and reproducibility; no permanent launch parameters without owner approval |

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
Use disposable test profiles, not the disabled mainnet profile, throughout.

The peer comparison tool should be run against endpoints selected by separate
operators. Record who controls each endpoint, the observed route family, test
window, binary revision and whether synchronization and local full verification
finished. Record divergent valid views separately from connection failures.
Do not infer independence from addresses alone, or advertise IPv6 before
successful external verification. The current public evidence uses one operator.

Recovering a deterministic ML-DSA vault from a seed or encrypted backup is not
equivalent to recovering all issued addresses from chain activity. Include
issued but unused addresses, explicitly bounded scans, changed selected tips,
old backups and more than one issuing copy in the wallet review. Require a
conservative independently established issuance bound before resuming issuance.

For each finding, include severity, affected revision, reproducible steps,
observed and expected behavior, exploit prerequisites, a minimal fix or design
requirement and a regression test. Retest the patched revision independently.
Unresolved consensus or custody risks block launch. Independent security
reviews and signed, reproducible release verification are required during
release qualification. Sustained testnet trials with independent operators
are deferred and remain open. Release, genesis, activation,
inaugural mining and payment follow the separate approvals in the
[launch requirements](launch-readiness.md).
