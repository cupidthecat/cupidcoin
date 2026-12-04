// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <chrono>
#include <cstdint>
#include <limits>
#include <ratio>
#include <type_traits>

namespace checked_clock {
using Clock = std::chrono::steady_clock;
using Tick = std::int64_t;
using Duration = std::uint64_t;
static_assert(Clock::is_steady && noexcept(Clock::now()));
static_assert(std::is_integral_v<Clock::rep> && std::is_signed_v<Clock::rep> &&
              std::numeric_limits<Clock::rep>::digits <= std::numeric_limits<Tick>::digits);
inline constexpr auto clock_period_num = Clock::period::num;
inline constexpr auto clock_period_den = Clock::period::den;

/** Explicit stamps let tests exercise clock failures without callbacks. */
struct Stamp { Tick tick = 0; bool valid = true; };
inline Stamp stamp(Clock::time_point point) noexcept {
    return {static_cast<Tick>(point.time_since_epoch().count()), true};
}
inline Stamp now() noexcept { return stamp(Clock::now()); }

/** Leave the result intact on a backward interval or overflowing sum. */
constexpr bool elapsed(Tick begin, Tick end, Duration& result) noexcept {
    if (end < begin) return false;
    // Unsigned subtraction covers an interval crossing signed zero, including
    // the entire signed clock range, without signed overflow.
    result = static_cast<Duration>(end) - static_cast<Duration>(begin);
    return true;
}
constexpr bool add(Duration& total, Duration amount) noexcept {
    if (amount > std::numeric_limits<Duration>::max() - total) return false;
    total += amount;
    return true;
}

/** Floor a nonnegative rational conversion; leave output intact on overflow. */
template<class Ratio>
constexpr bool scale_ticks(Duration ticks, Duration& result) noexcept {
    static_assert(Ratio::num > 0 && Ratio::den > 0);
    constexpr auto numerator = static_cast<Duration>(Ratio::num);
    constexpr auto denominator = static_cast<Duration>(Ratio::den);
    constexpr auto maximum = std::numeric_limits<Duration>::max();
    const auto whole = ticks / denominator;
    if (whole > maximum / numerator) return false;
    Duration fractional = 0;
    if constexpr (numerator != 1 && denominator != 1) {
        const auto addend = ticks % denominator;
        Duration remainder = 0;
        // Divide the fractional product as its numerator bits arrive. Keeping
        // the remainder below denominator avoids a wide intermediate product.
        for (unsigned bit = std::numeric_limits<Duration>::digits; bit != 0; --bit) {
            if (fractional > maximum / 2) return false;
            fractional += fractional;
            if (remainder >= denominator - remainder) {
                remainder -= denominator - remainder;
                if (fractional == maximum) return false;
                ++fractional;
            } else remainder += remainder;
            if ((numerator & (Duration{1} << (bit - 1))) != 0) {
                if (remainder >= denominator - addend) {
                    remainder -= denominator - addend;
                    if (fractional == maximum) return false;
                    ++fractional;
                } else remainder += addend;
            }
        }
    }
    const auto integral = whole * numerator;
    if (fractional > maximum - integral) return false;
    result = integral + fractional;
    return true;
}
constexpr bool ticks_to_nanoseconds(Duration ticks, Duration& result) noexcept {
    return scale_ticks<std::ratio_divide<Clock::period, std::nano>>(ticks, result);
}
} // namespace checked_clock
