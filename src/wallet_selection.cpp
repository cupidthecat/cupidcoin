// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "wallet_selection.hpp"
#include <algorithm>
#include <iterator>
#include <tuple>

namespace cupid {
namespace {
constexpr std::size_t retained_per_order = 128;
constexpr std::size_t subset_steps = 32'768;
Amount distance(Amount a, Amount b) { return a > b ? a - b : b - a; }
}

bool EconomicalCoinSelector::Rank::operator()(const WalletSelectionCoin& a, const WalletSelectionCoin& b) const {
    const auto av = a.coin.output.amount, bv = b.coin.output.amount;
    if (order == Order::near_target) {
        const auto da = distance(av, target), db = distance(bv, target);
        if (da != db) return da < db;
    } else if (av != bv) {
        return order == Order::largest ? av > bv : av < bv;
    }
    return a.point < b.point;
}

EconomicalCoinSelector::EconomicalCoinSelector(Amount amount, EconomicalPaymentPolicy policy,
        std::size_t parent_blocks)
    : amount_(amount), policy_(policy), costs_(wallet_fee_costs(policy)), parent_blocks_(parent_blocks),
      largest_(Rank{Order::largest, 0}), smallest_(Rank{Order::smallest, 0}),
      near_(Rank{Order::near_target, amount}) {
    if (amount == 0 || amount > MAX_MONEY || amount < costs_.dust_threshold ||
        quote_fee(1, 1, policy_.rate_per_kb).fee > std::min(policy_.max_fee, MAX_MONEY - amount))
        throw Error("payment amount is dust or exceeds economical fee policy");
}

void EconomicalCoinSelector::retain(Candidates& set, const WalletSelectionCoin& coin) {
    if (set.size() == retained_per_order && !set.key_comp()(coin, *std::prev(set.end()))) return;
    set.insert(coin);
    if (set.size() > retained_per_order) set.erase(std::prev(set.end()));
}

void EconomicalCoinSelector::add(const OutPoint& point, const Coin& coin) {
    if (!wallet_coin_economics(coin.output.amount, costs_).economical_now) return;
    const WalletSelectionCoin candidate{point, coin};
    const auto* one = &candidate;
    consider(std::span(&one, 1), coin.output.amount);
    if (policy_.max_inputs == 1) return;
    retain(largest_, candidate);
    retain(smallest_, candidate);
    retain(near_, candidate);
}

void EconomicalCoinSelector::consider(std::span<const WalletSelectionCoin* const> coins, Amount total) {
    if (coins.empty() || coins.size() > policy_.max_inputs) return;
    for (const bool change : {false, true}) {
        const auto terms = economical_payment_terms(policy_, costs_, amount_, total, coins.size(), change);
        if (!terms) continue;
        // The bounded monetary range fits signed 64-bit arithmetic. Model
        // future savings only when consolidation was explicitly requested.
        const auto future = policy_.consolidate ? costs_.future_input_cost * coins.size() : 0;
        const auto waste = static_cast<std::int64_t>(terms->fee) +
            (change ? static_cast<std::int64_t>(costs_.future_input_cost) : 0) -
            static_cast<std::int64_t>(future);
        const auto score = std::tuple{waste, terms->fee, coins.size(), terms->change};
        if (best_ && score > std::tuple{best_waste_, best_->terms.fee, best_->coins.size(), best_->terms.change})
            continue;
        std::vector<WalletSelectionCoin> selected;
        selected.reserve(coins.size());
        std::array<std::uint64_t, MAX_INPUTS> heights{};
        std::size_t height_count = 0;
        for (const auto* coin : coins) {
            const auto height = coin->coin.height;
            const auto used = std::span(heights).first(height_count);
            if (std::ranges::find(used, height) == used.end()) {
                if (height_count == parent_blocks_) break;
                heights[height_count++] = height;
            }
            selected.push_back(*coin);
        }
        if (selected.size() != coins.size()) continue;
        std::ranges::sort(selected, {}, &WalletSelectionCoin::point);
        if (best_ && score == std::tuple{best_waste_, best_->terms.fee, best_->coins.size(), best_->terms.change} &&
            !std::ranges::lexicographical_compare(selected, best_->coins, {}, &WalletSelectionCoin::point,
                                                   &WalletSelectionCoin::point))
            continue;
        best_waste_ = waste;
        best_ = EconomicalCoinSelection{std::move(selected), *terms};
    }
}

EconomicalCoinSelection EconomicalCoinSelector::finish(const std::function<void()>& check_deadline) {
    // Deduplicate the union of three bounded rankings. Sorting by value
    // preserves deterministic search order independent of owner page order.
    std::map<OutPoint, WalletSelectionCoin> unique;
    for (const auto* set : {&largest_, &smallest_, &near_})
        for (const auto& coin : *set) unique.emplace(coin.point, coin);
    std::vector<WalletSelectionCoin> pool;
    pool.reserve(unique.size());
    for (const auto& [point, coin] : unique) {
        (void)point;
        pool.push_back(coin);
    }
    std::ranges::sort(pool, Rank{Order::largest, 0});
    std::vector<const WalletSelectionCoin*> chosen;
    chosen.reserve(policy_.max_inputs);
    const auto tick = [&](std::size_t count) { if (count % 128 == 0) check_deadline(); };
    // Preserve a cheap feasible fallback even when the subset search reaches
    // its budget. Try both large-first and small-first prefixes.
    for (const bool reverse : {false, true}) {
        Amount total = 0;
        for (std::size_t i = 0; i < std::min(pool.size(), policy_.max_inputs); ++i) {
            const auto& coin = pool[reverse ? pool.size() - 1 - i : i];
            if (coin.coin.output.amount > MAX_MONEY - total) break;
            total += coin.coin.output.amount;
            chosen.push_back(&coin);
            consider(chosen, total);
        }
        chosen.clear();
    }
    // Explicit pair search avoids starving exact two-input solutions behind
    // a large depth-first subtree. At most 384*383/2 pairs.
    std::size_t pairs = 0;
    if (policy_.max_inputs >= 2) {
        for (std::size_t i = 0; i < pool.size(); ++i) {
            for (std::size_t j = i + 1; j < pool.size(); ++j) {
                tick(++pairs);
                if (pool[j].coin.output.amount > MAX_MONEY - pool[i].coin.output.amount) continue;
                const std::array<const WalletSelectionCoin*, 2> pair{&pool[i], &pool[j]};
                consider(pair, pool[i].coin.output.amount + pool[j].coin.output.amount);
            }
        }
    }
    // Explore a bounded inclusion/exclusion tree. A saturating suffix sum
    // prunes branches that cannot cover even the recipient amount.
    std::vector<Amount> suffix(pool.size() + 1);
    for (std::size_t i = pool.size(); i-- > 0;)
        suffix[i] = suffix[i + 1] + std::min(pool[i].coin.output.amount, MAX_MONEY - suffix[i + 1]);
    std::size_t steps = 0;
    const auto search = [&](auto&& self, std::size_t i, Amount total) -> void {
        if (steps == subset_steps) return;
        tick(++steps);
        if (i == pool.size() || chosen.size() == policy_.max_inputs ||
            (total < amount_ && suffix[i] < amount_ - total)) return;
        const auto& coin = pool[i];
        if (coin.coin.output.amount <= MAX_MONEY - total) {
            chosen.push_back(&coin);
            const auto next = total + coin.coin.output.amount;
            if (chosen.size() >= 3) consider(chosen, next);
            self(self, i + 1, next);
            chosen.pop_back();
        }
        self(self, i + 1, total);
    };
    if (policy_.max_inputs >= 3) search(search, 0, 0);
    check_deadline();
    if (!best_) throw Error("no economical payment found within the bounded selection and fee policy");
    return std::move(*best_);
}
} // namespace cupid
