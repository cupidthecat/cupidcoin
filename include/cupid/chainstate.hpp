// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/index_maintenance.hpp"
#include "cupid/storage.hpp"
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace cupid {
namespace detail {
class RestartMetadataShadow;
class MetadataShadowSession;
struct MetadataShadowBinding;
struct RestartCacheDescriptor;
}
/** Explicit persistent_branches activation upgrades the database once, after
 * validating all canonical history. Subsequent normal opens use the new format.
 */
/** indexed_metadata is an opt-in open of an existing activated v3 store.
 * It uses authenticated temporary entry, arrival and active-height indexes.
 * The selected ledger can use the independent disk_selected option on the same open.
 */
/** block_metadata upgrades an activated v3 database to v4. separate_bodies
 * moves canonical bodies into a dedicated table in v5. undo_omissions enables
 * checked undo omissions in v6. All upgrades require full validation. */
enum class ChainstateMode {
    normal, reindex, persistent_branches, indexed_metadata, block_metadata, separate_bodies, undo_omissions
};

enum class OmittedBodyPolicy { require_all, allow_anchored };
enum class HistoryRecoveryMode { verify, reindex };

/** The operator must retain this commitment independently of the database.
 * It identifies a previously validated prefix of local block arrival order,
 * including accepted inactive branches. It is not a network checkpoint. */
struct RestartAnchor {
    std::uint64_t blocks = 0;
    Hash digest{};
    bool operator==(const RestartAnchor&) const = default;
};
RestartAnchor parse_restart_anchor(std::string_view text);

/** Explicit exact-generation metadata-cache reuse. The caller must retain
 * the descriptor digest independently of both the primary database and
 * the artifact. Only unanchored disk-selected indexed v3 opens qualify.
 * Every canonical block and selected-state dependency is still checked
 * before startup; missing, stale or invalid supplied input rejects the open.
 */
struct VerifiedMetadataRestart {
    std::filesystem::path artifact;
    Bytes descriptor;
    Hash retained_digest{};
    std::uint64_t max_nodes = 0, max_file_bytes = 0;
};

struct BranchGcReport {
    std::uint64_t roots_verified = 0;
    std::uint64_t nodes_retained = 0;
    std::uint64_t nodes_removed = 0;
    std::uint64_t roots_anchored = 0;
    std::uint64_t roots_omitted = 0;
    std::uint64_t unreachable_remaining = 0;
};

/** Explicit per-transaction deletion budget. Verification still covers every root. */
inline constexpr std::uint64_t MAX_BRANCH_GC_REMOVALS = 100'000;

/** Limit newly retained canonical undo bytes in one historical branch repair. */
inline constexpr std::size_t MAX_BRANCH_RESTORED_UNDO_BYTES = 256 * 1024;

struct BranchRestoreReport {
    std::size_t replayed_blocks = 0;
    std::uint64_t body_bytes = 0;
    std::size_t restored_nodes = 0;
    std::size_t restored_roots = 0;
    std::size_t restored_undos = 0;
    std::size_t restored_undo_bytes = 0;
};

struct BranchPruneReport {
    std::uint64_t through_height = 0;
    std::uint64_t omitted_roots = 0;
    std::uint64_t nodes_retained = 0;
    std::uint64_t nodes_removed = 0;
};

/** Logical volume of the first cached startup scan, excluding genesis.
 * Counts include inactive branches. Byte totals cover canonical body and undo
 * BLOB payloads only; they are not disk I/O or allocated memory measurements.
 * The report describes startup, even after subsequent chain changes.
 */
struct StartupStorageReport {
    Hash tip{};
    std::uint64_t block_records = 0;
    std::uint64_t body_bytes = 0;
    std::uint64_t undo_bytes = 0;
    std::uint64_t largest_record_payload_bytes = 0;
    std::uint64_t selected_coins = 0;
    std::uint64_t selected_transaction_ids = 0;
    /** Canonical block/root records fully revalidated to establish branch
     * authority on this open; excludes a prefix authenticated by a restart anchor. */
    std::uint64_t branch_roots_verified = 0;
    /** Prefix records authenticated against an externally supplied local anchor. */
    std::uint64_t anchored_blocks = 0;
    /** Number of authenticated artifact nodes directly imported into the
     * live metadata index instead of rebuilding it. Zero on ordinary opens. */
    std::uint64_t metadata_nodes_imported = 0;
    bool operator==(const StartupStorageReport&) const = default;
};

struct BlockBodyIdentity {
    Hash id{};
    Hash body_hash{};
};

using OmittedBodyIdentity = BlockBodyIdentity;

struct HistoryPruneReport {
    std::uint64_t through_height = 0;
    std::size_t omitted_bodies = 0;
    std::size_t omitted_undo = 0;
};

/** Durable local validation cache. Blocks and every selected-state change share
 * one SQLite transaction. The caller serializes operations and holds the BlockLog
 * directory lock.
 * Cache checksums detect accidental damage; they do not authenticate an attacker
 * who can rewrite the database. Explicit reindex revalidates canonical blocks.
 */
class Chainstate {
public:
    Chainstate(const std::filesystem::path& directory, const ConsensusParams& params);
    ~Chainstate();
    Chainstate(const Chainstate&) = delete;
    Chainstate& operator=(const Chainstate&) = delete;
    void load(Chain& chain, BlockLog& legacy, ChainstateMode mode,
              std::optional<RestartAnchor> anchor = std::nullopt, bool disk_selected = false,
              OmittedBodyPolicy body_policy = OmittedBodyPolicy::require_all,
              const std::optional<VerifiedMetadataRestart>& verified_restart = {});
    /** Repair one body in a stopped v4, v5 or v6 store. The ID and checksum
     * must come from independently retained, validated history. Readback and
     * unanchored startup validation run in the write transaction. An exact
     * repeat validates the store without rewriting the body. */
    static void repair_block_body(const std::filesystem::path& directory, const ConsensusParams& params,
                                  const Hash& id, const Hash& expected_body_hash, const Bytes& canonical);
    using BodyConsumer = std::function<void(const Block&, const Hash&)>;
    using BodySource = std::function<void(const BodyConsumer&)>;
    using BranchBodySource = std::function<void(std::span<const BlockBodyIdentity>, const BodyConsumer&)>;
    /** Omit selected bodies from a stopped v5 or v6 store. Each target must be
     * covered by the restart anchor and supplied by the verified local source.
     * The source must finish authenticating its input before the write can
     * commit. The returned count excludes existing checked omissions. */
    static std::size_t omit_block_bodies(const std::filesystem::path& directory, const ConsensusParams& params,
                                         const RestartAnchor& anchor, std::span<const Hash> blocks,
                                         const BodySource& read);
    /** Prune bodies and undo through selected tip height minus keep_recent.
     * Requires a stopped v6 store, a full local restart anchor and a bound
     * archive covering every selected and inactive block through that height.
     * History and state commitments are preserved. */
    static HistoryPruneReport prune_history(const std::filesystem::path& directory, const ConsensusParams& params,
        const RestartAnchor& anchor, std::uint64_t keep_recent, const BodySource& read);
    /** Repair missing nodes from an intact ancestor and a complete local
     * restart anchor. The source receives the accepted IDs and checksums in
     * replay order and supplies exact bodies before the primary write starts.
     * Each replayed root and undo commitment must match accepted history.
     * At most 256 blocks per call. The source must finish all checks before it
     * returns and may neither retain the consumer nor reenter the store. */
    static BranchRestoreReport restore_branch_nodes(const std::filesystem::path& directory,
        const ConsensusParams& params, const RestartAnchor& anchor, const Hash& ancestor,
        const Hash& target, const BodySource& read);
    static BranchRestoreReport restore_branch_nodes(const std::filesystem::path& directory,
        const ConsensusParams& params, const RestartAnchor& anchor, const Hash& ancestor,
        const Hash& target, const BranchBodySource& read);
    /** Retain recent trees and periodic ancestors on every branch. Authenticate
     * the complete local history and confirm archive coverage before omitting
     * any trees from a stopped schema-v6 or v7 directory. */
    static BranchPruneReport prune_branch_state(const std::filesystem::path& directory,
        const ConsensusParams& params, const RestartAnchor& anchor, std::uint64_t keep_recent,
        std::uint64_t interval, const BodySource& read);
    /** Stream candidate bodies into a stopped v5 or v6 store. Only checked omissions
     * can be replaced. The source runs synchronously in the write transaction
     * and must finish checking its input before returning. It must use local
     * data and must not retain the consumer or reenter the store.
     * Reindex mode replays all canonical bodies and rebuilds derived state in
     * the same transaction. The count is published only after commit. */
    static std::uint64_t restore_omitted_bodies(const std::filesystem::path& directory,
                                               const ConsensusParams& params, const BodySource& read,
                                               HistoryRecoveryMode mode = HistoryRecoveryMode::verify);
    /** Fill a checked omission using the authenticated entry of this open chain.
     * Return true when a body was written, or false for an exact retry. */
    bool restore_omitted_body(const Chain& chain, const Block& block);
    /** Replay from the nearest retained ancestor using locally stored bodies.
     * A checked missing body is reported before opening the write transaction. */
    void restore_omitted_branch(const Chain& chain, const Hash& target,
                                std::optional<Hash> replay_through = {});
    /** Read checked omission records from a stopped v5 or v6 store. A later repair
     * must match these identities against its own write snapshot and validate
     * the complete history. The directory lock and snapshot end on return. */
    static std::vector<OmittedBodyIdentity> omitted_bodies(const std::filesystem::path& directory,
                                                        const ConsensusParams& params, std::size_t max_bodies,
                                                        HistoryRecoveryMode mode = HistoryRecoveryMode::verify);
    /** In a stopped v6 store, replace the requested undo records with checked
     * markers after reproducing their canonical bytes from retained bodies and
     * authenticated parent state. Each ID must be covered by the operator's
     * restart anchor. Return the number of records changed by the atomic batch.
     */
    static std::size_t omit_undo(const std::filesystem::path& directory, const ConsensusParams& params,
                                 const RestartAnchor& anchor, std::span<const Hash> blocks);
    /** Validate, persist and publish one block using the store's parameter set.
     * Direct extensions and winning forks compare the selected base in one
     * owned SQLite write transaction. In persistent mode, losing forks read
     * their authenticated parent root directly. The synchronous
     * callback prepares policy state before commit; it must not mutate the Chain,
     * start another state-changing or coin-view operation, or retain update
     * references. Reading owned blocks is allowed. Its selected view is immutable
     * for that callback. No caller-supplied delta can bypass validation.
     * A failed commit acknowledgement, lost write ownership on continuation, or
     * a SQL/mirror disagreement requires reopen.
     */
    ChainChange accept_block(Chain& chain, const Block& block, std::uint64_t now,
                            const std::function<void(const ChainUpdate&)>& prepare_policy = {});
    /** Attempt one atomic batch of adjacent, new losing or tied blocks. Each is
     * fully validated against a bounded overlay on the first parent. In v2
     * the overlay reconstructs that parent from the pinned selected state.
     * In v3 it reads the verified parent root without historical undo reads.
     * Independently reread the touched base keys before committing. The
     * selected tip and pending policy do not change.
     *
     * Return blocks.size() on success, or zero if the batch is ineligible
     * (including resource bounds, a known block or a would-be winner). Zero
     * does not validate or accept any block; use ordinary acceptance instead.
     * A validation or storage failure throws without publishing a prefix.
     * Ambiguous commit acknowledgement requires reopening as for accept_block.
     */
    std::size_t accept_losing_batch(Chain& chain, std::span<const Block> blocks, std::uint64_t now);
    /** Read one snapshot whose persisted tip must equal expected_tip. The callback
     * runs synchronously and must not retain the view, destroy the store, mutate
     * it, or perform blocking work. Owned Coin results may outlive the callback.
     * The read transaction ends before return; use results only after this call
     * succeeds. SQL and decoding failures throw CoinViewError; callback exceptions
     * retain their types. Unresolved cleanup makes the store unavailable.
     */
    void with_coin_view(const Hash& expected_tip,
                        const std::function<void(const CoinView&)>& consume) const;
    /** Check each requested presence, absence and value against the selected
     * chain's loaded ledger before returning it to the snapshot consumer.
     * Disagreement makes the store unavailable until reopened.
     */
    void with_coin_view(const Chain& selected,
                        const std::function<void(const CoinView&)>& consume) const;
    /** Stream complete selected state in canonical key order from an activated
     * branch tree and compare every materialized SQL row. Callbacks must not
     * reenter or mutate the store and borrowed values expire on return. */
    SelectedStateCounts visit_selected_state(const Chain& selected,
        const std::function<void(const OutPoint&, const Coin&)>& coins,
        const std::function<void(const Hash&)>& history) const;
    /** Visit the owner's selected unspent outputs within one tip-bound read.
     * Rows are checksum-checked. Callback references expire at return and the
     * same snapshot lifetime and cleanup rules as with_coin_view apply.
     */
    void for_owner_coins(const Chain& selected, const Hash& owner,
                         const std::function<void(const OutPoint&, const Coin&)>& consume,
                         const std::function<void()>& charge = {}) const;
    /** Visit in ascending OutPoint order until the visitor returns false.
     * The same tip, row checks and transaction cleanup apply to a partial read.
     * Charge accounts for each indexed row in resident mode or each authenticated
     * tree node in disk-selected mode, even if no matching coin is found.
     */
    void visit_owner_coins_while(const Chain& selected, const Hash& owner,
                                 const std::function<bool(const OutPoint&, const Coin&)>& visit,
                                 const std::function<void()>& charge = {}) const;
    /** Read one canonical block as an owning value. Its checksum must match both
     * the stored checksum and the digest retained in the caller's loaded index.
     * Genesis has no stored row and is supplied by Node from its parameters.
     */
    Block read_block(const Hash& id, const Hash& expected_body_hash) const;
    /** Reject use after an ambiguous write or unresolved cleanup until the node reopens. */
    void require_usable() const;
    bool loaded_cache() const;
    std::size_t replayed_blocks() const;
    /** Absent for initial legacy import or explicit reindex. */
    std::optional<StartupStorageReport> startup_storage_report() const;
    bool persistent_branches() const;
    /** Commit to the current locally validated index and roots. The caller
     * must retain the result separately; never trust a digest from the store. */
    RestartAnchor restart_anchor(const Chain& chain) const;
    /** Compare the persistent roots and reachable nodes with independently
     * replayed canonical history. No writes or repair are performed. */
    void verify_branch_state(const Chain& verified) const;
    /** Offline maintenance for activated branch-state schemas. Authenticate the
     * supplied local prefix, if any, and independently replay the remaining
     * history. Check every reachable node before atomically removing
     * unreachable nodes. No accepted root or block is removed. */
    BranchGcReport collect_branch_garbage(const Chain& chain,
        std::optional<RestartAnchor> anchor = std::nullopt,
        std::optional<std::uint64_t> max_removals = std::nullopt);
    /** Reclaim obsolete nodes in the enabled private indexes while the owning
     * chainstate is idle. Copied metadata snapshots remain readable. Each
     * private file commits independently; the durable store is only read. */
    PrivateIndexCollectionReport collect_private_indexes(const Chain& chain);
private:
    struct Impl;
    struct BodyRepair;
    static HistoryPruneReport omit_archived_history(const std::filesystem::path& directory,
        const ConsensusParams& params, const RestartAnchor& anchor, std::span<const Hash> blocks,
        std::optional<std::uint64_t> keep_recent, const BodySource& read);
    using RepairStage = std::function<void(Impl&)>;
    static void repair_history(const std::filesystem::path& directory, const ConsensusParams& params,
                               const RepairStage& repair, ChainstateMode mode = ChainstateMode::normal);
    void load_impl(Chain& chain, BlockLog& legacy, ChainstateMode mode,
                   std::optional<RestartAnchor> anchor, bool disk_selected, OmittedBodyPolicy body_policy,
                   const RepairStage& repair,
                   const std::optional<VerifiedMetadataRestart>& verified_restart = {});
    friend class detail::RestartMetadataShadow;
    void with_metadata_shadow(const Chain& selected,
        const std::function<void(const detail::MetadataShadowBinding&,
                                 const detail::MetadataShadowSession&)>& consume,
        const std::function<void(const detail::RestartCacheDescriptor&,
                                 const detail::MetadataShadowSession&)>& descriptor_consume = {}) const;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid
