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
public:
    BranchState(Ledger& base, const CoinView& selected) noexcept;
    BranchState(const BranchState&) = delete;
    BranchState& operator=(const BranchState&) = delete;

    std::optional<Coin> coin(const OutPoint& point) const override;
    bool contains_transaction(const Hash& id) const override;
    bool empty() const noexcept override;

    /** Apply retained undo with the same ordered preconditions as a full ledger. */
    void disconnect(const LedgerDelta& delta);
    void connect(const LedgerDelta& delta);
    /** Reread every owned original against an independently supplied selected
     * view in the same transaction. No pointer to that view is retained.
     */
    bool matches_base(const CoinView& selected) const;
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
    struct CoinChange {
        std::optional<Coin> before;
        std::optional<Coin> after;
    };
    struct HistoryChange {
        bool before;
        bool after;
    };
    enum class Phase { composing, prepared, published };
    void require_composing() const;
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
    Ledger additions_;
    std::vector<Utxos::iterator> coin_removals_;
    std::vector<std::set<Hash>::iterator> history_removals_;
    Phase phase_ = Phase::composing;
};
} // namespace cupid::detail
