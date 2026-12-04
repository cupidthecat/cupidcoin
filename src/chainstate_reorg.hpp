// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"
#include "reorg_workspace.hpp"

namespace cupid::detail {
/** Compare the same affected keys before and after selected SQL changes. Repeated
 * keys avoid a reorganization-sized set. Candidate outputs spent within the
 * block still need checks even though they disappear from its net delta.
 */
inline void check_reorg_keys(const Chain& chain, const ChainUpdate& update,
                             const Block& candidate, const CoinView& view) {
    const auto check_delta = [&](const LedgerDelta& delta) {
        for (const auto& [point, coin] : delta.spent) { (void)coin; (void)view.coin(point); }
        for (const auto& [point, coin] : delta.created) { (void)coin; (void)view.coin(point); }
        for (const auto& id : delta.transaction_ids) (void)view.contains_transaction(id);
    };
    for (std::uint64_t i = 0; i < update.disconnect.size(); ++i)
        check_delta(*chain.delta(update.disconnect.at(i)));
    for (std::uint64_t i = 0; i < update.connect.size(); ++i)
        check_delta(*chain.delta(update.connect.at(i)));
    for (const auto& tx : candidate.transactions) {
        const auto id = transaction_id(tx);
        (void)view.contains_transaction(id);
        for (const auto& input : tx.inputs) (void)view.coin(input.previous);
        for (std::size_t i = 0; i < tx.outputs.size(); ++i)
            (void)view.coin(OutPoint{id, static_cast<std::uint32_t>(i)});
    }
}

/** Drop every scratch cursor and borrowed primary adapter before the adapter's
 * transaction phase ends, including when policy or a storage read throws.
 */
class ScopedReorgBinding {
public:
    ScopedReorgBinding(ReorgWorkspace* workspace, const BranchNodeStore* primary)
        : workspace_(workspace) {
        if (workspace_) {
            if (!primary) throw CoinViewError("reorganization view has no primary source");
            workspace_->bind(*primary);
        }
    }
    ~ScopedReorgBinding() { if (workspace_) workspace_->unbind(); }
    ScopedReorgBinding(const ScopedReorgBinding&) = delete;
    ScopedReorgBinding& operator=(const ScopedReorgBinding&) = delete;
private:
    ReorgWorkspace* workspace_;
};
} // namespace cupid::detail
