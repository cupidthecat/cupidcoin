// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <string_view>

namespace cupid::bech32m {
struct Decoded {
    std::string prefix;
    Bytes words;
};

/** Generic BIP 350 encoding. Input words contain five bits each. */
std::string encode(std::string_view prefix, std::span<const Byte> words);
/** Check the complete string and normalize its prefix to lowercase. */
Decoded decode(std::string_view text);
/** Encode the current spending type and its complete 48-byte commitment. */
std::string owner_address(std::string_view prefix, const Hash& owner);
Hash parse_owner(std::string_view expected_prefix, std::string_view value);
} // namespace cupid::bech32m
