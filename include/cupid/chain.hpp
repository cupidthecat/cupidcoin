// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include <functional>
#include <memory>

namespace cupid {
namespace detail { struct BranchReuse; }
struct ChainEntry {
    BlockHeader header;
    Hash body_hash{};
    Work work{};
    LedgerDelta delta;
};
/** One owned record for synchronous cache restoration; its body is not retained. */
struct CachedBlock {
    Block block;
    Work work{};
    LedgerDelta delta;
};
using CachedBlockConsumer = std::function<void(CachedBlock)>;
using CachedBlockSource = std::function<void(const CachedBlockConsumer&)>;

struct ChainChange {
    bool added = false;
    bool tip_changed = false;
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
    const std::vector<Hash>& disconnect;
    const std::vector<Hash>& connect;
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
    const BlockHeader& tip_header() const { return entries_.at(tip_).header; }
    const Work& work() const { return entries_.at(tip_).work; }
    const Ledger& ledger() const { return ledger_; }
    const ConsensusParams& params() const { return params_; }
    bool contains(const Hash& id) const { return entries_.contains(id); }
    /** Return the configured genesis identifier without traversing ancestry. */
    Hash genesis_id() const { return active_.front(); }
    /** Return an active-chain identifier in constant time; reject heights above the tip.
     * The value remains valid after a later index resize or reorganization.
     */
    Hash active_id(std::uint64_t height) const;
    /** Check active membership using the entry's height, without walking ancestors. */
    bool is_active(const Hash& id) const;
    /** Metadata references remain valid across additions and reorganizations. */
    const BlockHeader& header(const Hash& id) const { return entries_.at(id).header; }
    const ChainEntry& entry(const Hash& id) const { return entries_.at(id); }
    const std::vector<Hash>& arrival_order() const { return arrival_order_; }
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
    /** Derive one candidate ledger from cached active deltas. The caller must
     * verify the independently stored selected state before publication.
     */
    Chain reconstruct_cached(const CachedBlockSource& source, const Hash& tip) const;
    /** Chainstate supplies the selected tip's view in its owned write transaction.
     * Competing parents are reconstructed over that same view.
     */
    ChainChange add_from_selected(const Block& block, std::uint64_t now,
                                  const Hash& expected_tip, const CoinView& selected,
                                  const std::function<void(const ChainUpdate&)>& persist,
                                  detail::BranchReuse* reuse);
    ChainChange add_impl(const Block& block, std::uint64_t now,
                         const std::function<void(const ChainUpdate&)>& persist,
                         const CoinView* selected_base, detail::BranchReuse* reuse = nullptr);
    struct BranchPaths {
        std::vector<Hash> disconnect; // tip to common ancestor (exclusive)
        std::vector<Hash> connect; // common ancestor (exclusive) to new parent
    };
    BranchPaths branch_paths(const Hash& from, const Hash& to) const;
    // The persistent fork cache must not follow a copied, moved or replaced
    // Chain, even if its tip and arrival count happen to be identical.
    struct ReuseIdentity {
        std::shared_ptr<const int> token;
        ReuseIdentity() = default;
        ReuseIdentity(const ReuseIdentity&) noexcept {}
        ReuseIdentity(ReuseIdentity&& other) noexcept { other.token.reset(); }
        ReuseIdentity& operator=(const ReuseIdentity&) noexcept { token.reset(); return *this; }
        ReuseIdentity& operator=(ReuseIdentity&& other) noexcept {
            token.reset(); other.token.reset(); return *this;
        }
    } reuse_identity_;
    ConsensusParams params_;
    std::map<Hash, ChainEntry> entries_;
    std::vector<Hash> arrival_order_;
    std::vector<Hash> active_; // Genesis through selected tip, indexed by height.
    Hash tip_{};
    Ledger ledger_;
};
} // namespace cupid
