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
    : base_(base), resident_(base), read_base_(&selected),
      coin_count_(base.coins.size()), history_count_(base.transaction_ids.size()) {}

BranchState::BranchState(Ledger& base, const CoinView& selected, Snapshot&& snapshot) noexcept
    : base_(base), resident_(base), read_base_(&selected),
      coins_(std::move(snapshot.coins)), history_(std::move(snapshot.history)),
      coin_count_(snapshot.coin_count), history_count_(snapshot.history_count),
      generation_(snapshot.generation + 1) {}

bool BranchState::fits(std::size_t budget, const LedgerDelta& delta) const noexcept {
    for (const auto count : {coins_.size(), history_.size(), delta.created.size(),
                             delta.spent.size(), delta.transaction_ids.size()}) {
        if (count > budget) return false;
        budget -= count;
    }
    return true;
}

BranchState::Snapshot BranchState::release() noexcept {
    assert(phase_ == Phase::composing);
    return {std::move(coins_), std::move(history_), coin_count_, history_count_, generation_};
}

// Reused transitions do not replace a fresh check of a cached key actually
// requested by the next candidate. A generation avoids scanning the prefix
// to reset these flags. Each retained block adds a distinct history entry.
void BranchState::check_base(const OutPoint& point, const CoinChange& change) const {
    if (phase_ != Phase::composing || change.checked == generation_) return;
    if (read_base_->coin(point) != change.before)
        throw CoinViewError("cached branch coin differs from the current selected base");
    change.checked = generation_;
}

void BranchState::check_base(const Hash& id, const HistoryChange& change) const {
    if (phase_ != Phase::composing || change.checked == generation_) return;
    if (read_base_->contains_transaction(id) != change.before)
        throw CoinViewError("cached branch history differs from the current selected base");
    change.checked = generation_;
}

std::optional<Coin> BranchState::coin(const OutPoint& point) const {
    const auto changed = coins_.find(point);
    if (changed != coins_.end()) {
        check_base(point, changed->second);
        return changed->second.after;
    }
    return read_base_->coin(point);
}

bool BranchState::contains_transaction(const Hash& id) const {
    const auto changed = history_.find(id);
    if (changed == history_.end()) return read_base_->contains_transaction(id);
    check_base(id, changed->second);
    return changed->second.after;
}

bool BranchState::empty() const noexcept {
    return coin_count_ == 0 && history_count_ == 0;
}

void BranchState::require_composing() const {
    if (phase_ != Phase::composing) throw Error("branch state was already prepared for publication");
}

BranchState::CoinChange& BranchState::touch_coin(const OutPoint& point) {
    const auto changed = coins_.find(point);
    if (changed != coins_.end()) {
        check_base(point, changed->second);
        return changed->second;
    }
    const auto before = read_base_->coin(point);
    return coins_.emplace(point, CoinChange{before, before, generation_}).first->second;
}

BranchState::HistoryChange& BranchState::touch_transaction(const Hash& id) {
    const auto changed = history_.find(id);
    if (changed != history_.end()) {
        check_base(id, changed->second);
        return changed->second;
    }
    const bool before = read_base_->contains_transaction(id);
    return history_.emplace(id, HistoryChange{before, before, generation_}).first->second;
}

void BranchState::remove_coins(const Utxos& coins) {
    for (const auto& [point, expected] : coins) {
        auto& change = touch_coin(point);
        if (!change.after || *change.after != expected) throw Error("inconsistent chain ledger delta");
        decrease(coin_count_);
        change.after.reset();
    }
}

void BranchState::restore_coins(const Utxos& coins) {
    for (const auto& [point, restored] : coins) {
        auto& change = touch_coin(point);
        if (change.after) throw Error("chain ledger delta would overwrite a coin");
        increase(coin_count_);
        change.after = restored;
    }
}

void BranchState::disconnect(const LedgerDelta& delta) {
    require_composing();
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
        increase(history_count_);
        change.after = true;
    }
}

void BranchState::prepare_publication() {
    require_composing();
    for (const auto& [point, change] : coins_) {
        const auto original = base_.coins.find(point);
        if (change.before ? original == base_.coins.end() || original->second != *change.before :
                            original != base_.coins.end())
            throw Error("selected coin changed during branch preparation");
        if (change.before == change.after) continue;
        if (change.before) coin_removals_.push_back(original);
        if (change.after && !additions_.coins.emplace(point, *change.after).second)
            throw Error("duplicate prepared branch coin");
    }
    for (const auto& [id, change] : history_) {
        const auto original = base_.transaction_ids.find(id);
        if ((original != base_.transaction_ids.end()) != change.before)
            throw Error("selected transaction history changed during branch preparation");
        if (change.before == change.after) continue;
        if (change.before) history_removals_.push_back(original);
        if (change.after && !additions_.transaction_ids.insert(id).second)
            throw Error("duplicate prepared branch transaction identifier");
    }
    // SQL now advances to the prospective tip. Its independent comparison
    // must still use the unmodified resident base plus our prepared changes.
    read_base_ = &resident_;
    phase_ = Phase::prepared;
}

void BranchState::publish() noexcept {
    assert(phase_ == Phase::prepared);
    // Every iterator was checked while the base was unchanged. Removing old
    // values first also permits replacement at an identical outpoint key.
    for (const auto position : coin_removals_) base_.coins.erase(position);
    for (const auto position : history_removals_) base_.transaction_ids.erase(position);
    base_.coins.merge(additions_.coins);
    base_.transaction_ids.merge(additions_.transaction_ids);
    assert(additions_.coins.empty() && additions_.transaction_ids.empty());
    assert(base_.coins.size() == coin_count_ && base_.transaction_ids.size() == history_count_);
    phase_ = Phase::published;
}
} // namespace cupid::detail
