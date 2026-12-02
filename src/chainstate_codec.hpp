// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"

namespace cupid::chainstate_codec {
inline constexpr std::size_t MAX_DELTA_BYTES = 16 * 1024 * 1024;
Bytes parameters(const ConsensusParams& params);
Bytes outpoint(const OutPoint& point);
OutPoint outpoint(std::span<const Byte> bytes);
Bytes coin(const Coin& value);
Coin coin(std::span<const Byte> bytes);
Bytes delta(const LedgerDelta& value);
LedgerDelta delta(std::span<const Byte> bytes);
Hash state_hash(const Hash& id, const Work& work, std::span<const Byte> delta);
Hash coin_hash(std::span<const Byte> point, std::span<const Byte> value);
} // namespace cupid::chainstate_codec
