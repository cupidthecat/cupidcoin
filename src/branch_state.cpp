// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_state.hpp"

#include <cassert>
#include <limits>

namespace cupid::detail {
namespace {
void increase(std::size_t& count) {
    if (count == std::numeric_limits<std::size_t>::max())
        throw Error("branch state cardinality exceeds the supported range");
    ++count;
}

void decrease(std::size_t& count) {
    if (count == 0) throw Error("branch state cardinality is inconsistent");
    --count;
}
} // namespace

BranchState::BranchState(Ledger& base, const CoinView& selected) noexcept
    : base_(&base), resident_(std::in_place, base), read_base_(&selected),
      coin_count_(base.coins.size()), history_count_(base.transaction_ids.size()) {}

BranchState::BranchState(const CoinView& authenticated_parent)
    : read_base_(&authenticated_parent), track_counts_(authenticated_parent.empty()) {}

BranchState::BranchState(const CoinView& selected, std::size_t coins, std::size_t history) noexcept
    : read_base_(&selected), reversible_disk_(true), coin_count_(coins), history_count_(history) {}

std::optional<Coin> BranchState::coin(const OutPoint& point) const {
    if (!base_ && !reversible_disk_) return touch_coin(point).after;
    const auto changed = coins_.find(point);
    if (changed != coins_.end()) return changed->second.after;
    return read_base_->coin(point);
}

bool BranchState::contains_transaction(const Hash& id) const {
    if (!base_ && !reversible_disk_) return touch_transaction(id).after;
    const auto changed = history_.find(id);
    return changed != history_.end() ? changed->second.after : read_base_->contains_transaction(id);
}

bool BranchState::empty() const noexcept {
    return track_counts_ && coin_count_ == 0 && history_count_ == 0;
}

void BranchState::require_composing() const {
    if (phase_ != Phase::composing) throw Error("branch state was already prepared for publication");
}

BranchState::CoinChange& BranchState::touch_coin(const OutPoint& point) const {
    const auto changed = coins_.find(point);
    if (changed != coins_.end()) return changed->second;
    const auto before = read_base_->coin(point);
    return coins_.emplace(point, CoinChange{before, before}).first->second;
}

BranchState::HistoryChange& BranchState::touch_transaction(const Hash& id) const {
    const auto changed = history_.find(id);
    if (changed != history_.end()) return changed->second;
    const bool before = read_base_->contains_transaction(id);
    return history_.emplace(id, HistoryChange{before, before}).first->second;
}

void BranchState::remove_coins(const Utxos& coins) {
    for (const auto& [point, expected] : coins) {
        auto& change = touch_coin(point);
        if (!change.after || *change.after != expected) throw Error("inconsistent chain ledger delta");
        if (track_counts_) decrease(coin_count_);
        change.after.reset();
    }
}

void BranchState::restore_coins(const Utxos& coins) {
    for (const auto& [point, restored] : coins) {
        auto& change = touch_coin(point);
        if (change.after) throw Error("chain ledger delta would overwrite a coin");
        if (track_counts_) increase(coin_count_);
        change.after = restored;
    }
}

void BranchState::disconnect(const LedgerDelta& delta) {
    require_composing();
    if (!base_ && !reversible_disk_) throw Error("authenticated batch state cannot disconnect");
    remove_coins(delta.created);
    restore_coins(delta.spent);
    for (const auto& id : delta.transaction_ids) {
        auto& change = touch_transaction(id);
        if (!change.after) throw Error("missing disconnected transaction identifier");
        decrease(history_count_);
        change.after = false;
    }
}

void BranchState::connect(const LedgerDelta& delta) {
    require_composing();
    remove_coins(delta.spent);
    restore_coins(delta.created);
    for (const auto& id : delta.transaction_ids) {
        auto& change = touch_transaction(id);
        if (change.after) throw Error("duplicate connected transaction identifier");
        if (track_counts_) increase(history_count_);
        change.after = true;
    }
}

bool BranchState::matches_base(const CoinView& selected) const {
    require_composing();
    for (const auto& [point, change] : coins_)
        if (selected.coin(point) != change.before) return false;
    for (const auto& [id, change] : history_)
        if (selected.contains_transaction(id) != change.before) return false;
    return true;
}

void BranchState::prepare_disk_view(const CoinView& immutable_selected) {
    require_composing();
    if (!reversible_disk_ || base_) throw Error("disk-selected overlay is not reversible");
    if (!matches_base(immutable_selected)) throw CoinViewError("selected state changed during branch preparation");
    read_base_ = &immutable_selected;
    phase_ = Phase::prepared;
}

void BranchState::prepare_publication() {
    require_composing();
    if (!base_) throw Error("authenticated batch state cannot publish a selected ledger");
    for (const auto& [point, change] : coins_) {
        const auto original = base_->coins.find(point);
        if (change.before ? original == base_->coins.end() || original->second != *change.before :
                            original != base_->coins.end())
            throw Error("selected coin changed during branch preparation");
        if (change.before == change.after) continue;
        if (change.before) coin_removals_.push_back(original);
        if (change.after && !additions_.coins.emplace(point, *change.after).second)
            throw Error("duplicate prepared branch coin");
    }
    for (const auto& [id, change] : history_) {
        const auto original = base_->transaction_ids.find(id);
        if ((original != base_->transaction_ids.end()) != change.before)
            throw Error("selected transaction history changed during branch preparation");
        if (change.before == change.after) continue;
        if (change.before) history_removals_.push_back(original);
        if (change.after && !additions_.transaction_ids.insert(id).second)
            throw Error("duplicate prepared branch transaction identifier");
    }
    // SQL now advances to the prospective tip. Its independent comparison
    // must still use the unmodified resident base plus our prepared changes.
    read_base_ = &*resident_;
    phase_ = Phase::prepared;
}

void BranchState::publish() noexcept {
    assert(phase_ == Phase::prepared);
    // Every iterator was checked while the base was unchanged. Removing old
    // values first also permits replacement at an identical outpoint key.
    for (const auto position : coin_removals_) base_->coins.erase(position);
    for (const auto position : history_removals_) base_->transaction_ids.erase(position);
    base_->coins.merge(additions_.coins);
    base_->transaction_ids.merge(additions_.transaction_ids);
    assert(additions_.coins.empty() && additions_.transaction_ids.empty());
    assert(base_->coins.size() == coin_count_ && base_->transaction_ids.size() == history_count_);
    phase_ = Phase::published;
}
} // namespace cupid::detail
