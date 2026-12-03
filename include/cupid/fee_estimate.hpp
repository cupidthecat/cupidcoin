// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <optional>

namespace cupid {
class Node;
inline constexpr std::uint64_t MAX_FEE_OBSERVATION_BLOCKS = 16;
inline constexpr std::uint64_t MIN_FEE_OBSERVATION_TRANSACTIONS = 8;
inline constexpr std::uint64_t MIN_FEE_OBSERVATION_SAMPLE_BLOCKS = 3;

enum class FeeObservationStatus { no_data, low_sample, observed };

/** Historical selected-chain fee observation, not a confirmation forecast.
 * Rate units are atomic currency units per 1,000 framed transaction bytes.
 * A zero rate is valid; no_data instead has no rate.
 */
struct FeeObservation {
    Hash tip{};
    std::uint64_t tip_height{};
    std::uint64_t scanned_blocks{};
    std::uint64_t sample_blocks{};
    std::uint64_t transactions{};
    std::uint64_t total_fee{};
    std::uint64_t total_bytes{};
    std::optional<Amount> rate_per_kb;
    FeeObservationStatus status = FeeObservationStatus::no_data;
};

/** Scan up to the requested number of recent selected non-genesis blocks,
 * including blocks with no regular transactions. The rate is the aggregate
 * fee divided by aggregate signed serialized bytes (including 4-byte length
 * prefixes), scaled to 1,000 bytes and rounded upward. Corrupt or unavailable
 * bodies or inconsistent deltas throw instead of returning partial data.
 * The caller serializes Node access; expected_tip optionally pins the query.
 */
FeeObservation observe_fee_rate(const Node& node, std::uint64_t blocks = MAX_FEE_OBSERVATION_BLOCKS,
                               std::optional<Hash> expected_tip = std::nullopt);

struct FeeQuote {
    std::size_t bytes;
    Amount fee;
};

/** Exact framed size for a regular version-one ML-DSA-65 transaction with
 * explicit nonzero input/output counts. Round fee upward; reject invalid
 * counts, oversized transactions and fees beyond MAX_MONEY.
 */
FeeQuote quote_fee(std::size_t inputs, std::size_t outputs, Amount rate_per_kb);
} // namespace cupid
