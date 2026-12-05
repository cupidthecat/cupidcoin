// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include "cupid/index_maintenance.hpp"
#include <functional>
#include <memory>

namespace cupid::detail {

inline constexpr int OWNER_INDEX_CACHE_KIB = 1024;
inline constexpr std::size_t OWNER_INDEX_BUILD_BATCH = 256;
struct OwnerIndexStats {
    std::size_t coins = 0;
    std::uint64_t file_bytes = 0;
    std::uint64_t cache_bytes = 0;
    std::uint64_t cache_writes = 0;
    std::uint64_t nodes = 0;
    /** Main-database page accounting; reusable pages need not shrink the file. */
    std::uint64_t reusable_bytes = 0;
    int auto_vacuum = 0;
};

/** Authenticated owner ranges derived from the verified selected coin tree.
 * The private file-backed workspace is rebuilt on every open. Its trusted
 * root binds complete owner ranges, including absence, to one selected tip
 * and primary root. Idle collection can reclaim unreachable live-update nodes.
 */
class OwnerCoinIndex {
public:
    using CoinConsumer = std::function<void(const OutPoint&, const Coin&)>;
    using CoinSource = std::function<std::size_t(const CoinConsumer&)>;
    using DeltaConsumer = std::function<void(const LedgerDelta&, bool reverse)>;
    using DeltaSource = std::function<void(const DeltaConsumer&)>;
    OwnerCoinIndex();
    ~OwnerCoinIndex();
    OwnerCoinIndex(const OwnerCoinIndex&) = delete;
    OwnerCoinIndex& operator=(const OwnerCoinIndex&) = delete;
    /** The synchronous source must stream independently authenticated coins
     * and return their independently counted cardinality. */
    void build(const Hash& tip, const Hash& primary, const CoinSource& source);
    /** Apply independently validated disconnect/connect deltas in order and
     * commit the scratch transaction before committing the primary database.
     * The old published root remains readable until publish(). */
    void prepare(const Hash& old_tip, const Hash& old_primary,
                 const Hash& tip, const Hash& primary, const DeltaSource& source);
    /** Publish only after the primary database acknowledges COMMIT. */
    void publish() noexcept;
    /** Charge before each authenticated node read. Caller exceptions and an
     * early false return leave the index usable and its publication unchanged.
     * Work is bounded by the owner prefix and the requested owner's coins. */
    bool visit(const Hash& tip, const Hash& primary, std::size_t coins, const Hash& owner,
               const std::function<bool(const OutPoint&, const Coin&)>& consume,
               const std::function<void()>& charge = {}) const;
    void require_usable() const;
    /** Reject a busy or unbuilt index without issuing SQL or disturbing its
     * active operation. Call before collecting either shared-store index. */
    void require_collectable() const;
    /** Authenticate every published dependency and match each complete leaf
     * against the independently verified selected coin view. The trusted
     * count and canonical keys establish complete coverage. Read only.
     */
    Hash verified_root(const Hash& tip, const Hash& primary, std::size_t coins,
                       const CoinView& selected) const;
    /** Authenticate the published tree and remove unreachable private nodes.
     * Requires an idle index with no borrowed reader or prepared publication.
     * File-backed marking requests a separate bounded temporary page cache.
     * A node-buffer allocation failure before sweep permits retry only after
     * verified rollback. Internal storage or authentication failures invalidate.
     * The report describes reusable pages, not guaranteed physical file shrink. */
    IndexCollectionReport collect(const Hash& tip, const Hash& primary, std::size_t coins);
    OwnerIndexStats stats() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid::detail
