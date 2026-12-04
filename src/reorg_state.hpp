// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"

namespace cupid::detail {
/** Private reconstruction of a selected transition. The caller authenticates
 * each delta and compares the reconstructed parent root before connecting the
 * candidate. seal() freezes the result before primary database mutation. */
class ReorgState : public CoinView {
public:
    virtual void disconnect(const LedgerDelta& delta) = 0;
    virtual void connect(const LedgerDelta& delta) = 0;
    virtual Hash root() const noexcept = 0;
    virtual SelectedStateCounts counts() const noexcept = 0;
    virtual void seal() = 0;
};
} // namespace cupid::detail
