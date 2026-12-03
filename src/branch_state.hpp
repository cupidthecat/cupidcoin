// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"

namespace cupid::detail {
/** Reconstruct a candidate parent without copying the selected ledger. Every
 * touched key owns its original and current value; untouched reads borrow base.
 * The base must remain unchanged until publication. Discard this object after
 * any failed transition or preparation; no such failure changes the base.
 */
class BranchState final : public CoinView {
    struct CoinChange {
        std::optional<Coin> before;
        std::optional<Coin> after;
        mutable std::uint64_t checked;
    };
    struct HistoryChange {
        bool before;
        bool after;
        mutable std::uint64_t checked;
    };
public:
    /** Owned changes only; no references to a database snapshot or ledger. */
    struct Snapshot {
        std::map<OutPoint, CoinChange> coins;
        std::map<Hash, HistoryChange> history;
        std::size_t coin_count;
        std::size_t history_count;
        std::uint64_t generation;
    };
    BranchState(Ledger& base, const CoinView& selected) noexcept;
    BranchState(Ledger& base, const CoinView& selected, Snapshot&& snapshot) noexcept;
    BranchState(const BranchState&) = delete;
    BranchState& operator=(const BranchState&) = delete;

    std::optional<Coin> coin(const OutPoint& point) const override;
    bool contains_transaction(const Hash& id) const override;
    bool empty() const noexcept override;

    /** Apply retained undo with the same ordered preconditions as a full ledger. */
    void disconnect(const LedgerDelta& delta);
    void connect(const LedgerDelta& delta);
    /** Check a conservative upper bound before extending a retained overlay. */
    bool fits(std::size_t budget, const LedgerDelta& delta) const noexcept;
    Snapshot release() noexcept;
    /** Check the unchanged base and allocate final insertion nodes before commit.
     * Equal before/after values cancel; changed Coin metadata requires replacement.
     */
    void prepare_publication();
    /** Publish once after preparation and acknowledged persistence. The base and
     * prepared containers use equal default allocators and nonthrowing key
     * comparisons. Retained undo owns separate nodes throughout publication.
     */
    void publish() noexcept;

private:
    enum class Phase { composing, prepared, published };
    void require_composing() const;
    void check_base(const OutPoint& point, const CoinChange& change) const;
    void check_base(const Hash& id, const HistoryChange& change) const;
    CoinChange& touch_coin(const OutPoint& point);
    HistoryChange& touch_transaction(const Hash& id);
    void remove_coins(const Utxos& coins);
    void restore_coins(const Utxos& coins);

    Ledger& base_;
    LedgerCoinView resident_;
    const CoinView* read_base_;
    std::map<OutPoint, CoinChange> coins_;
    std::map<Hash, HistoryChange> history_;
    std::size_t coin_count_;
    std::size_t history_count_;
    std::uint64_t generation_ = 1;
    Ledger additions_;
    std::vector<Utxos::iterator> coin_removals_;
    std::vector<std::set<Hash>::iterator> history_removals_;
    Phase phase_ = Phase::composing;
};

/** At most one consecutive losing parent is retained. The caller must discard
 * it when the selected database snapshot is no longer known to be unchanged.
 * Count paths as well as map nodes against the retention limit.
 */
inline constexpr std::size_t MAX_FORK_REUSE_ITEMS = 4096;
struct BranchReuse {
    Hash tip{};
    Hash parent{};
    std::vector<Hash> disconnect;
    std::vector<Hash> connect;
    std::optional<BranchState::Snapshot> snapshot;
};
} // namespace cupid::detail
