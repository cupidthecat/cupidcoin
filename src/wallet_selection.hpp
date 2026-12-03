// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/wallet_economics.hpp"
#include <functional>

namespace cupid {
struct WalletSelectionCoin {
    OutPoint point;
    Coin coin;
};

struct EconomicalCoinSelection {
    std::vector<WalletSelectionCoin> coins;
    EconomicalPaymentTerms terms;
};

/** Bounded deterministic candidate retention and subset search. Each page
 * may repeat an owner; retained coins and selected inputs are unique. */
class EconomicalCoinSelector {
public:
    EconomicalCoinSelector(Amount amount, EconomicalPaymentPolicy policy,
                           std::size_t parent_blocks);
    void add(const OutPoint& point, const Coin& coin);
    EconomicalCoinSelection finish(const std::function<void()>& check_deadline);
private:
    enum class Order { largest, smallest, near_target };
    struct Rank {
        Order order;
        Amount target;
        bool operator()(const WalletSelectionCoin& a, const WalletSelectionCoin& b) const;
    };
    using Candidates = std::set<WalletSelectionCoin, Rank>;
    void retain(Candidates& set, const WalletSelectionCoin& coin);
    void consider(std::span<const WalletSelectionCoin* const> coins, Amount total);
    Amount amount_;
    EconomicalPaymentPolicy policy_;
    WalletFeeCosts costs_;
    std::size_t parent_blocks_;
    Candidates largest_, smallest_, near_;
    std::optional<EconomicalCoinSelection> best_;
    std::int64_t best_waste_{};
};
} // namespace cupid
