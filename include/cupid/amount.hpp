// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <string_view>

namespace cupid {
/** Parse an unsigned decimal coin amount with up to eight fractional digits. */
Amount parse_amount(std::string_view value);
/** Format atomic units as an exact decimal coin amount with eight digits. */
std::string format_amount(Amount amount);
} // namespace cupid
