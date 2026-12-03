// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include <functional>

namespace cupid::detail {

/** Content-addressed compressed binary radix tree. Zero is the empty root.
 * A key consists of a domain byte, a transaction ID and four index bytes.
 * History keys use zero index bytes. Every node read checks its content hash.
 * This local format is not a consensus commitment or a peer-supplied proof.
 */
inline constexpr std::size_t BRANCH_KEY_BYTES = 53;
inline constexpr std::size_t BRANCH_KEY_BITS = BRANCH_KEY_BYTES * 8;
inline constexpr std::size_t MAX_BRANCH_NODE_BYTES = 1 + 2 + BRANCH_KEY_BYTES + 2 * Hash{}.size();

class BranchNodeStore {
public:
    virtual ~BranchNodeStore() = default;
    virtual Bytes read(const Hash& id) const = 0;
    /** Store canonical bytes or independently check an existing identical row.
     * A verifying store must not create missing rows. */
    virtual void put(const Hash& id, std::span<const Byte> bytes) = 0;
};

/** Borrow a transaction-scoped store and a root derived from validated blocks.
 * Each lookup traverses at most BRANCH_KEY_BITS + 1 nodes. No node data is
 * retained between calls or transactions.
 */
class PersistentBranchView final : public CoinView {
public:
    PersistentBranchView(const BranchNodeStore& store, const Hash& root) noexcept
        : store_(store), root_(root) {}
    std::optional<Coin> coin(const OutPoint& point) const override;
    bool contains_transaction(const Hash& id) const override;
    bool empty() const override;
private:
    const BranchNodeStore& store_;
    Hash root_;
};

/** Apply the complete net delta in one sorted path-copy pass. All spent values
 * and absence preconditions are checked. Unchanged subtrees are shared; only
 * final replacement nodes are emitted, never per-key intermediate roots.
 * An exception requires abandoning the enclosing database transaction.
 */
Hash apply_branch_delta(BranchNodeStore& store, const Hash& parent, const LedgerDelta& delta);

/** Enumerate every leaf under an independently authenticated root, checking
 * hashes and prefix constraints. Only the resulting selected ledger and the
 * bounded recursion path are retained. */
Ledger read_branch_ledger(const BranchNodeStore& store, const Hash& root);

/** Walk leaves in canonical key order, without retaining the selected state.
 * Empty visitors skip that domain; false ends traversal. Charge is called
 * before every node read, including nodes that do not yield a matching leaf. */
bool visit_branch_ledger(const BranchNodeStore& store, const Hash& root,
    const std::function<bool(const OutPoint&, const Coin&)>& coin,
    const std::function<bool(const Hash&)>& history,
    const std::function<void()>& charge = {});

/** Authenticate every reachable node and edge. mark returns true only on the
 * first visit to an ID in this traversal's immutable store. A repeated node
 * still has its incoming prefix checked before its children are skipped.
 * The caller owns the mark set; traversal uses at most BRANCH_KEY_BITS + 1
 * stack frames and retains no node cache.
 */
void mark_branch_tree(const BranchNodeStore& store, const Hash& root,
                      const std::function<bool(const Hash&)>& mark);

} // namespace cupid::detail
