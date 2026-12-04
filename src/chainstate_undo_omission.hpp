// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/crypto.hpp"
#include "chainstate_snapshot.hpp"
#include <algorithm>

namespace cupid::chainstate_undo_omission {
inline constexpr int VERSION = 6;
inline constexpr std::array<Byte, 4> MAGIC{'U', 'N', 'D', '1'};
// A canonical delta has a 16-byte prefix plus 119 bytes per coin and
// 48 bytes per transaction ID. Its length cannot equal this marker's.
inline constexpr std::size_t SIZE = MAGIC.size() + 8 + Hash{}.size();

inline Hash checksum(std::uint64_t arrival, const Hash& id, const Hash& state_hash,
                     std::span<const Byte> encoded_items) {
    return tagged_hash_parts("CupidCoin/chainstate-undo-omission/v1",
        {chainstate_snapshot::encode_size(arrival), id, state_hash, encoded_items});
}

inline Bytes encode(std::uint64_t arrival, const Hash& id, const Hash& state_hash,
                    std::size_t items) {
    const auto encoded_items = chainstate_snapshot::encode_size(items);
    const auto digest = checksum(arrival, id, state_hash, encoded_items);
    Bytes marker;
    marker.reserve(SIZE);
    marker.insert(marker.end(), MAGIC.begin(), MAGIC.end());
    marker.insert(marker.end(), encoded_items.begin(), encoded_items.end());
    marker.insert(marker.end(), digest.begin(), digest.end());
    return marker;
}

inline std::size_t check(std::span<const Byte> marker, std::uint64_t arrival,
                         const Hash& id, const Hash& state_hash) {
    if (marker.size() != SIZE || arrival == 0 || !std::ranges::equal(marker.first(MAGIC.size()), MAGIC))
        throw CoinViewError("undo omission marker has invalid framing");
    const auto encoded_items = marker.subspan(MAGIC.size(), 8);
    std::uint64_t items = 0;
    for (unsigned index = 0; index < 8; ++index)
        items |= static_cast<std::uint64_t>(encoded_items[index]) << (index * 8);
    if (items > 2 * (MAX_BLOCK_BYTES / 58) + MAX_BLOCK_TXS)
        throw CoinViewError("undo omission marker exceeds the undo item bound");
    const auto digest = checksum(arrival, id, state_hash, encoded_items);
    if (!std::ranges::equal(marker.last(digest.size()), digest))
        throw CoinViewError("undo omission marker differs from accepted history");
    return static_cast<std::size_t>(items);
}
} // namespace cupid::chainstate_undo_omission
