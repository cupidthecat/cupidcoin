// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/local_rpc.hpp"
#include <limits>

namespace cupid {
/** Check an aligned interval without overflowing at UINT64_MAX. */
constexpr bool mining_range_contains(std::uint64_t first, std::uint64_t nonce) noexcept {
    return first % LOCAL_MINING_RANGE_NONCES == 0 && nonce >= first &&
           nonce - first < LOCAL_MINING_RANGE_NONCES;
}

/** Constant-size range allocation state. A new job excludes earlier ranges,
 * but the cursor never rewinds within the lifetime of this allocator. */
class MiningRangeCursor {
public:
    static constexpr auto capacity = std::numeric_limits<std::uint64_t>::max() /
                                     LOCAL_MINING_RANGE_NONCES + 1;
    explicit MiningRangeCursor(std::uint64_t next = 0) : next_(next), floor_(next) {
        if (next > capacity) throw Error("Invalid mining range cursor");
    }
    void begin_job() noexcept { floor_ = next_; }
    std::uint64_t allocate() {
        if (next_ == capacity) throw Error("Mining range space exhausted");
        return next_++ * LOCAL_MINING_RANGE_NONCES;
    }
    bool issued(std::uint64_t first) const noexcept {
        if (first % LOCAL_MINING_RANGE_NONCES != 0) return false;
        const auto index = first / LOCAL_MINING_RANGE_NONCES;
        return index >= floor_ && index < next_;
    }
private:
    std::uint64_t next_;
    std::uint64_t floor_;
};
} // namespace cupid
