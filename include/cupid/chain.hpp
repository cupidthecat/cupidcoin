// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include <functional>
#include <memory>

namespace cupid {
namespace detail {
class BranchState;
class ReorgState;
class UndoSource;
class ChainMetadataIndex;
struct MetadataRestartSource;
class MetadataLease;
using MetadataLeasePtr = std::shared_ptr<const MetadataLease>;
/** Trusted roots and cardinalities published together after durable commit. */
struct MetadataSnapshot {
    Hash entries{}, arrivals{}, active{};
    std::size_t arrival_count = 0;
    std::uint64_t active_height = 0;
    bool operator==(const MetadataSnapshot&) const = default;
};
}

/** Optional staged-import resource bounds. They are not consensus limits:
 * callers use ordinary single-block acceptance when a batch is ineligible.
 */
inline constexpr std::size_t MAX_STAGED_FORK_BLOCKS = 16;
inline constexpr std::size_t MAX_STAGED_FORK_BYTES = 2 * MAX_BLOCK_BYTES;
inline constexpr std::size_t MAX_STAGED_FORK_ITEMS = 16'384;

struct ChainEntry {
    BlockHeader header;
    Hash body_hash{};
    Work work{};
    ChainEntry(BlockHeader header, const Hash& body_hash, const Work& work, LedgerDelta delta);
    /** Available only for a standalone chain or an entry prepared for commit. */
    const LedgerDelta& resident_delta() const;
    bool has_resident_delta() const noexcept { return static_cast<bool>(resident_); }
    std::optional<Hash> undo_hash() const noexcept { return undo_hash_; }
    std::size_t undo_items() const noexcept { return undo_items_; }
private:
    friend class Chain;
    ChainEntry(BlockHeader header, const Hash& body_hash, const Work& work,
               const Hash& undo_hash, std::size_t undo_items);
    std::optional<Hash> undo_hash_;
    std::size_t undo_items_ = 0;
    std::shared_ptr<const LedgerDelta> resident_;
};
/** One owned record for synchronous cache restoration; its body is not retained. */
struct CachedBlock {
    Block block;
    Work work{};
    LedgerDelta delta;
    Hash state_hash{};
};
using CachedBlockConsumer = std::function<void(CachedBlock)>;
using CachedBlockSource = std::function<void(const CachedBlockConsumer&)>;

/** Fixed-size index record authenticated by an operator's previously validated
 * restart commitment. No block body or decoded undo is retained here. */
struct AnchoredIndexRecord {
    Hash id;
    BlockHeader header;
    Hash body_hash;
    Work work;
    Hash undo_hash;
    std::size_t undo_items;
};

struct ChainChange {
    bool added = false;
    bool tip_changed = false;
};

/** Accepted history needs body recovery. A fork or branch replay may report
 * a bounded group of required bodies, starting with id. */
class BlockBodyUnavailable : public Error {
public:
    explicit BlockBodyUnavailable(const Hash& block, std::vector<Hash> recovery = {});
    const Hash id;
    const std::vector<Hash> recovery;
};

struct BranchRecoveryRequest {
    Hash id;
    std::optional<Hash> replay_through;
};

/** An authenticated root is unavailable. A reconnect can supply a later
 * parent on its accepted lineage for bounded, local-only recovery. */
class BranchStateUnavailable : public CoinViewError {
public:
    explicit BranchStateUnavailable(const Hash& block);
    const Hash id;
    std::optional<Hash> replay_through;
};

struct SelectedStateCounts {
    std::size_t coins = 0;
    std::size_t transaction_ids = 0;
    bool operator==(const SelectedStateCounts&) const = default;
};

/** Borrow an ordered block path during a synchronous Chain update. Each lookup
 * returns an owned ID; storage failures cannot shorten the declared path.
 * Callers must not retain the path or assume its identifiers are resident.
 */
class BlockPath {
public:
    virtual ~BlockPath() = default;
    /** Exact number of IDs in this captured path. */
    virtual std::uint64_t size() const noexcept = 0;
    bool empty() const noexcept { return size() == 0; }
    /** Reject an out-of-range ordinal or an unauthenticated storage binding. */
    virtual Hash at(std::uint64_t ordinal) const = 0;
};

/** A validated, allocated update. Persistence runs before the Chain changes.
 * All references, including the immutable prospective selected view, are valid
 * only during the synchronous persistence callback and must not be retained.
 */
struct ChainUpdate {
    const Hash& id;
    const ChainEntry& entry;
    std::span<const Byte> body; // Canonical bytes, valid only during the callback.
    const Hash& previous_tip;
    bool tip_changed;
    // Persistent losing imports do not reconstruct a selected transition;
    // their paths are empty. Winners always supply the exact suffixes.
    const BlockPath& disconnect;
    const BlockPath& connect;
    /** The selected state after publication; unchanged for a losing branch. */
    const CoinView& selected_view;
    std::uint64_t selected_height;
};

class Chain {
public:
    explicit Chain(ConsensusParams params = {});
    ChainChange add(const Block& block, std::uint64_t now,
                    const std::function<void(const Block&)>& persist = {});
    /** Persist a prepared update before publishing its state. The synchronous
     * callback may inspect this Chain, but must not mutate it or retain update
     * references. A failed callback leaves the accepted chain unchanged.
     */
    ChainChange add_persistent(const Block& block, std::uint64_t now,
                              const std::function<void(const ChainUpdate&)>& persist);
    const Hash& tip() const { return tip_; }
    BlockHeader tip_header() const { return entry(tip_).header; }
    Work work() const { return entry(tip_).work; }
    /** The reference representation is available only when the selected ledger
     * is resident. Persistent callers use transaction-scoped authenticated views. */
    const Ledger& ledger() const {
        if (disk_selected_) throw Error("selected ledger is disk-backed; use an authenticated view");
        return ledger_;
    }
    bool disk_selected() const noexcept { return disk_selected_; }
    SelectedStateCounts selected_counts() const noexcept {
        return disk_selected_ ? disk_counts_ : SelectedStateCounts{ledger_.coins.size(), ledger_.transaction_ids.size()};
    }
    const ConsensusParams& params() const { return params_; }
    bool contains(const Hash& id) const;
    /** Return the configured genesis identifier without traversing ancestry. */
    Hash genesis_id() const { return genesis_; }
    /** Return an owned active-chain identifier; reject heights above the tip.
     * Indexed mode authenticates the height binding in its snapshot root.
     */
    Hash active_id(std::uint64_t height) const;
    /** Check active membership using the entry's height, without walking ancestors. */
    bool is_active(const Hash& id) const;
    /** Owned metadata remains valid across additions and reorganizations.
     * Indexed entries retain only their undo commitment, not a decoded delta. */
    BlockHeader header(const Hash& id) const { return entry(id).header; }
    ChainEntry entry(const Hash& id) const;
    bool indexed_metadata() const noexcept { return static_cast<bool>(metadata_index_); }
    /** Return an immutable owning undo handle. Persistent entries are checked
     * on demand; no decoded history cache is retained. A copied Chain still
     * needs its original store for historical reads until the handle is acquired.
     */
    std::shared_ptr<const LedgerDelta> delta(const Hash& id) const;
    /** Reference-mode arrival storage. Indexed callers use count, ID or visitor APIs. */
    const std::vector<Hash>& arrival_order() const {
        if (metadata_index_) throw Error("arrival order is disk-backed; use indexed access");
        return arrival_order_;
    }
    std::size_t arrival_count() const;
    /** Zero-based arrival ordinal, excluding genesis. Out-of-range access throws. */
    Hash arrival_id(std::size_t ordinal) const;
    /** Stream one owned ID at a time in arrival order. Borrowed callback values
     * expire on return; callbacks must not mutate this Chain or its store. */
    void visit_arrivals(const std::function<void(const Hash&)>& visit) const;
    /** Compare complete arrival sequences without materializing either one. */
    bool same_arrivals(const Chain& other) const;
    std::vector<Hash> path(const Hash& tip) const;
    std::vector<BlockHeader> ancestry(const Hash& tip) const;
    /** Only the headers needed for the next block's difficulty and median time. */
    std::vector<BlockHeader> validation_ancestry(const Hash& tip) const;
    /** Restore a checksummed local validation cache, never data received from a peer.
     * Checks header rules, work, delta structure and the complete active ledger.
     * Signatures are rechecked by verify/reindex, not by ordinary cache loading.
     * The source must enumerate synchronously without retaining the consumer or
     * mutating this Chain. Failure leaves this Chain unchanged.
     */
    void restore_cached(const CachedBlockSource& source, const Hash& tip, Ledger ledger);
private:
    friend class Chainstate;
    /** Restore cached metadata and obtain selected state from the supplied
     * loader or selected undo records. The caller must compare the independently
     * stored selected state before publication. An optional verifier checks each
     * record against its already verified parent while the ordered scan still
     * owns the body and delta.
     */
    using CachedRecordVerifier = std::function<void(const Hash&, const CachedBlock&,
                                                    const std::vector<BlockHeader>&)>;
    using AnchoredIndexSource = std::function<void(const std::function<void(const AnchoredIndexRecord&)>&)>;
    Chain reconstruct_cached(const CachedBlockSource& source, const Hash& tip,
                             const std::shared_ptr<const detail::UndoSource>& undo = {},
                             const CachedRecordVerifier& verify = {},
                             const AnchoredIndexSource& prefix = {},
                             const std::function<Ledger(const Hash&)>& selected = {},
                             bool indexed_metadata = false,
                             const detail::MetadataRestartSource* imported = nullptr) const;
    std::optional<ChainEntry> find_entry(const Hash& id) const;
    const detail::MetadataSnapshot& metadata_snapshot() const;
    void append_restored(const Hash& id, ChainEntry entry);
    void require_current_metadata() const;
    void adopt_persistent_undo(const std::shared_ptr<const detail::UndoSource>& undo);
    ChainEntry prepare_entry(const Hash& id, const BlockHeader& header, const Hash& body_hash,
                             const Work& work, LedgerDelta delta) const;
    /** Chainstate supplies the selected tip's view in its owned write transaction.
     * An optional authenticated parent is the primary validation view. The
     * selected-state reconstruction remains an independent check for winners.
     */
    using MissingForkBodies = std::function<std::vector<Hash>(const BlockPath&, const BlockPath&)>;
    ChainChange add_from_selected(const Block& block, std::uint64_t now,
                                  const Hash& expected_tip, const CoinView& selected,
                                  const std::function<void(const ChainUpdate&)>& persist,
                                  const CoinView* authenticated_parent = nullptr,
                                  bool* disagreement = nullptr,
                                  const CoinView* immutable_selected = nullptr,
                                  const Hash* authenticated_parent_root = nullptr,
                                  const std::function<detail::ReorgState&()>& prepare_reorg = {},
                                  const MissingForkBodies& missing_fork_bodies = {});
    ChainChange add_impl(const Block& block, std::uint64_t now,
                         const std::function<void(const ChainUpdate&)>& persist,
                         const CoinView* selected_base,
                         const CoinView* authenticated_parent = nullptr,
                         bool* disagreement = nullptr,
                         const CoinView* immutable_selected = nullptr,
                         const Hash* authenticated_parent_root = nullptr,
                         const std::function<detail::ReorgState&()>& prepare_reorg = {},
                         const MissingForkBodies& missing_fork_bodies = {});
    struct StagedForkBody {
        Hash id;
        Bytes body;
    };
    using StagedForkEntries = std::map<Hash, ChainEntry>;
    std::size_t add_losing_batch_from_selected(std::span<const Block> blocks, std::uint64_t now,
        const Hash& expected_tip, const CoinView& selected,
        const std::function<void(const StagedForkEntries&, std::span<const StagedForkBody>,
                                 const detail::BranchState&)>& persist,
        const CoinView* authenticated_parent = nullptr);
    void reserve_arrivals(std::size_t count);
    struct BranchPaths {
        std::vector<Hash> disconnect; // tip to common ancestor (exclusive)
        std::vector<Hash> connect; // common ancestor (exclusive) to new parent
    };
    std::optional<BranchPaths> branch_paths(const Hash& from, const Hash& to,
                                           std::size_t& remaining) const;
    struct IndexedPaths {
        detail::MetadataLeasePtr previous;
        detail::MetadataLeasePtr parent;
        std::uint64_t common_height = 0;
        std::uint64_t parent_height = 0;
    };
    /** Commit an unpublished active-height root for the accepted parent path.
     * The published snapshot and every copied Chain remain unchanged.
     */
    IndexedPaths prepare_indexed_paths(const Hash& parent);
    ConsensusParams params_;
    std::map<Hash, ChainEntry> entries_;
    // A copied Chain holds an immutable authenticated root of the shared
    // workspace. In indexed mode entries_ retains genesis only.
    std::shared_ptr<detail::ChainMetadataIndex> metadata_index_;
    detail::MetadataLeasePtr metadata_;
    // Only the guarded private startup builder may use this mutable descriptor.
    // It is cleared before the first live snapshot is published.
    detail::MetadataSnapshot metadata_build_;
    std::vector<Hash> arrival_order_;
    std::vector<Hash> active_; // Genesis through selected tip, indexed by height.
    Hash genesis_{};
    Hash tip_{};
    Ledger ledger_;
    bool disk_selected_ = false;
    SelectedStateCounts disk_counts_;
    bool persistent_undo_ = false;
    std::weak_ptr<const detail::UndoSource> undo_source_;
};
} // namespace cupid
