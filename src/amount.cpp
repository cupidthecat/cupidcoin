// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/amount.hpp"
#include <charconv>

namespace cupid {
namespace {
Amount integer(std::string_view value) {
    if (value.empty()) throw Error("expected an unsigned decimal integer");
    Amount result = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size())
        throw Error("expected an unsigned decimal integer");
    return result;
}
}

Amount parse_amount(std::string_view value) {
    const auto dot = value.find('.');
    const auto whole = integer(value.substr(0, dot));
    if (whole > MAX_MONEY / COIN) throw Error("amount exceeds money range");
    Amount fraction = 0;
    if (dot != std::string_view::npos) {
        const auto digits = value.substr(dot + 1);
        if (digits.empty() || digits.size() > 8) throw Error("amount needs one to eight fractional digits");
        fraction = integer(digits);
        for (std::size_t i = digits.size(); i < 8; ++i) fraction *= 10;
    }
    const auto result = whole * COIN + fraction;
    if (result > MAX_MONEY) throw Error("amount exceeds money range");
    return result;
}

std::string format_amount(Amount amount) {
    const auto fraction = std::to_string(amount % COIN);
    return std::to_string(amount / COIN) + '.' + std::string(8 - fraction.size(), '0') + fraction;
}
} // namespace cupid
