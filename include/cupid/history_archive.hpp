// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/node.hpp"

namespace cupid {
/** Identity and measured payload volume of one complete retained block history.
 * The commitment covers parameters, genesis, selected tip/work, and every
 * canonical body in acceptance order, including losing branches. It is not
 * a signature or a network checkpoint. Retain it independently of the archive.
 */
struct HistoryArchiveReport {
    Hash genesis{};
    Hash parameter_hash{};
    Hash tip{};
    Work work{};
    Hash commitment{};
    std::uint64_t block_records = 0;
    std::uint64_t body_bytes = 0;
    std::uint64_t largest_body_bytes = 0;
    std::uint64_t archive_bytes = 0;
    bool operator==(const HistoryArchiveReport&) const = default;
};

/** Export a locked, caller-serialized Node. Re-read the staged archive, fully
 * validate every block and compare work, undo and ledger to the source before
 * exclusive publication. No chain, wallet or pending state is modified.
 * Publication requires an existing owner-controlled parent directory.
 */
HistoryArchiveReport export_history_archive(const Node& source,
                                            const std::filesystem::path& archive);
/** Offline variant. Requires an initialized source, takes its directory lock
 * and opens the cached chainstate normally (including SQLite recovery/schema
 * upgrade when necessary). Does not open or rewrite pending or wallet files.
 */
HistoryArchiveReport export_history_archive(const std::filesystem::path& source,
                                            const ConsensusParams& params,
                                            const std::filesystem::path& archive);
/** Export a stopped, already activated v3-or-later source using authenticated
 * indexed metadata and disk-selected state. Independently replay staged bytes
 * in a disposable store under workspace_parent; publish only after comparing
 * the complete derived state and branch commitments. Requires all history.
 * Neither wallet nor pending files are opened. */
HistoryArchiveReport export_history_archive_disk(const std::filesystem::path& source,
    const ConsensusParams& params, const std::filesystem::path& archive,
    const std::filesystem::path& workspace_parent);
/** Independently replay the complete archive, with no trust in cached state.
 * An expected commitment binds verification to an independently retained
 * export identity. Without it, validity alone cannot prove completeness
 * relative to a particular source node.
 */
HistoryArchiveReport verify_history_archive(const std::filesystem::path& archive,
                                            const ConsensusParams& params,
                                            std::optional<Hash> expected = std::nullopt);
/** Independently replay using a fresh authenticated v3 disk-selected store and
 * indexed metadata. The existing owner-controlled workspace parent receives a
 * private disposable directory. No source state is imported or published.
 * Normal completion checks workspace removal. On exceptions cleanup is best
 * effort; a process crash can leave an unpublished staging directory. Disk
 * use grows with archive history, and SQLite may use additional temp files.
 * The operator must keep the scratch parent and its ancestors stable during
 * replay and must not modify the disposable directory.
 */
HistoryArchiveReport verify_history_archive_disk(const std::filesystem::path& archive,
    const ConsensusParams& params, const std::filesystem::path& workspace_parent,
    std::optional<Hash> expected = std::nullopt);

struct HistorySupplyAudit {
    HistoryArchiveReport history;
    std::uint64_t selected_height = 0;
    std::uint64_t utxos = 0;
    Amount scheduled_subsidy = 0;
    Amount unclaimed_reward = 0;
    Amount utxo_value = 0;
};

/** Replay the bound archive, reconcile scheduled subsidy and unclaimed
 * rewards from selected-block deltas, and compare the resulting supply with
 * the selected UTXO set. A scratch parent selects disk-backed replay. */
HistorySupplyAudit audit_history_supply(const std::filesystem::path& archive,
    const ConsensusParams& params, const Hash& expected,
    const std::optional<std::filesystem::path>& workspace_parent = std::nullopt);

/** Location of a canonical body in a version 1 archive. The offset addresses
 * the record prefix, including its length and checksum, rather than the body.
 * A location is only a lookup hint and cannot establish block validity. */
struct HistoryArchiveLocation {
    std::uint64_t offset = 0;
    Hash id{};
    Hash body_hash{};
};

/** Replay and verify the entire source-bound archive while streaming locations
 * in arrival order. Stage any index built by the visitor until this call returns
 * successfully: a later record, commitment or selected-state check can fail.
 * The visitor must not modify the archive. Its references expire on return.
 */
HistoryArchiveReport verify_history_archive_locations(const std::filesystem::path& archive,
    const ConsensusParams& params, const Hash& expected,
    const std::function<void(const HistoryArchiveLocation&)>& visit);
/** Disk-selected variant with the same provisional visitor contract. The
 * visitor must also leave the workspace and its parent paths unchanged. */
HistoryArchiveReport verify_history_archive_locations_disk(const std::filesystem::path& archive,
    const ConsensusParams& params, const std::filesystem::path& workspace_parent,
    const Hash& expected, const std::function<void(const HistoryArchiveLocation&)>& visit);

/** Recover one canonical body at an untrusted offset, using the ID and body
 * checksum obtained independently from an already validated block index.
 * Reads only the header and requested record; does not establish archive
 * completeness, membership, freshness, or consensus validity. A caller that
 * has not validated the block must still run ordinary consensus validation.
 * Never changes the archive or publishes recovered state.
 */
Block read_history_archive_body(const std::filesystem::path& archive,
    const ConsensusParams& params, std::uint64_t offset,
    const Hash& expected_id, const Hash& expected_body_hash);
/** Recover the same independently identified body to a new canonical binary
 * file, with verified bytes, file sync and exclusive publication. Returns its
 * byte length. This does not restore the block into a chainstate. */
std::uint64_t recover_history_archive_body(const std::filesystem::path& archive,
    const ConsensusParams& params, std::uint64_t offset, const Hash& expected_id,
    const Hash& expected_body_hash, const std::filesystem::path& destination);
/** Replace only the requested canonical bodies in a stopped detached store.
 * Each body must match the locally anchored history and the source archive
 * must match the operator's independently retained export commitment. */
std::size_t omit_history_archive_bodies(const std::filesystem::path& archive,
    const std::filesystem::path& directory, const ConsensusParams& params, const Hash& expected,
    const RestartAnchor& anchor, std::span<const Hash> blocks);
/** Prune old bodies and undo from a stopped v6 store after checking archive
 * coverage and replaying each removal against its authenticated parent. */
HistoryPruneReport prune_history_archive(const std::filesystem::path& archive,
    const std::filesystem::path& directory, const ConsensusParams& params, const Hash& expected,
    const RestartAnchor& anchor, std::uint64_t keep_recent);
/** Recover missing nodes along one accepted branch using a bound archive. */
BranchRestoreReport restore_history_branch_nodes(const std::filesystem::path& archive,
    const std::filesystem::path& directory, const ConsensusParams& params, const Hash& expected,
    const RestartAnchor& anchor, const Hash& ancestor, const Hash& target);
/** Apply a branch tree retention window using bodies from a bound archive. */
BranchPruneReport prune_history_branch_state(const std::filesystem::path& archive,
    const std::filesystem::path& directory, const ConsensusParams& params, const Hash& expected,
    const RestartAnchor& anchor, std::uint64_t keep_recent, std::uint64_t interval);
/** Restore all omitted bodies of a stopped v5 or v6 node from a bound archive.
 * The archive supplies bytes by ID. Its transcript must match an independently
 * retained export commitment. The node checks its own header and body
 * commitments and revalidates its full history before committing any body.
 * Reindex mode also rebuilds derived state from that replay. */
std::uint64_t restore_history_archive_omissions(const std::filesystem::path& archive,
    const std::filesystem::path& directory, const ConsensusParams& params, const Hash& expected,
    HistoryRecoveryMode mode = HistoryRecoveryMode::verify);
/** Rebuild a new authoritative chainstate from canonical bodies, never overwrite
 * any existing destination, and publish only after full verification, commitment
 * comparison and cached reopen/readback. Source archives are read-only.
 * A crash can leave an unpublished hidden staging directory. No pruning is
 * performed or authorized. Wallets, mempool, peers and configuration are absent.
 */
HistoryArchiveReport restore_history_archive(const std::filesystem::path& archive,
                                             const std::filesystem::path& destination,
                                             const ConsensusParams& params,
                                             const Hash& expected);
/** Restore into a fresh v3 authenticated disk-selected store with indexed
 * metadata. Independently replay and reopen before publishing, streaming the
 * derived-state comparison without retaining a complete resident ledger or
 * history index. All bodies and undo remain available. No anchor is used. */
HistoryArchiveReport restore_history_archive_disk(const std::filesystem::path& archive,
    const std::filesystem::path& destination, const ConsensusParams& params, const Hash& expected);
} // namespace cupid
