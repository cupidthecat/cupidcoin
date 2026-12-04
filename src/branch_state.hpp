// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"

namespace cupid::detail {
/** Reconstruct a candidate parent without copying the selected ledger, or
 * compose forward from an authenticated, already validated parent. Every
 * touched key owns its original and current value. The forward-only mode
 * also records every first validation read for independent base verification.
 * Discard after any failed transition; no such failure changes the base.
 */
class BranchState final : public CoinView {
public:
    BranchState(Ledger& base, const CoinView& selected) noexcept;
    explicit BranchState(const CoinView& authenticated_parent);
    /** Reversible overlay over an immutable authenticated selected state. */
    BranchState(const CoinView& selected, std::size_t coins, std::size_t history) noexcept;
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
    /** After all first-touch checks, switch untouched reads to the immutable
     * pre-update root while SQL applies the selected transition. */
    void prepare_disk_view(const CoinView& immutable_selected);
    std::size_t coin_count() const noexcept { return coin_count_; }
    std::size_t history_count() const noexcept { return history_count_; }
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
    CoinChange& touch_coin(const OutPoint& point) const;
    HistoryChange& touch_transaction(const Hash& id) const;
    void remove_coins(const Utxos& coins);
    void restore_coins(const Utxos& coins);

    Ledger* base_ = nullptr;
    std::optional<LedgerCoinView> resident_;
    const CoinView* read_base_;
    mutable std::map<OutPoint, CoinChange> coins_;
    mutable std::map<Hash, HistoryChange> history_;
    // A nonempty validated parent contains historical IDs, which forward
    // transitions never remove. Exact cardinalities are needed only for
    // selected publication or an initially empty authenticated parent.
    bool track_counts_ = true;
    bool reversible_disk_ = false;
    std::size_t coin_count_ = 0;
    std::size_t history_count_ = 0;
    Ledger additions_;
    std::vector<Utxos::iterator> coin_removals_;
    std::vector<std::set<Hash>::iterator> history_removals_;
    Phase phase_ = Phase::composing;
};
} // namespace cupid::detail
