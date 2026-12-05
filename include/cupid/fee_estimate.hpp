// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <optional>

namespace cupid {
class Node;
inline constexpr std::uint64_t MAX_FEE_OBSERVATION_BLOCKS = 16;
inline constexpr std::uint64_t MIN_FEE_OBSERVATION_TRANSACTIONS = 8;
inline constexpr std::uint64_t MIN_FEE_OBSERVATION_SAMPLE_BLOCKS = 3;
/** Explicit local replacements pay at least one more atomic unit per new framed byte. */
inline constexpr Amount REPLACEMENT_INCREMENT_PER_BYTE = 1;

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

inline constexpr std::uint64_t MAX_CONFIRMATION_FEE_TARGET = 24;
inline constexpr std::uint64_t CONFIRMATION_FEE_WINDOW = 144;
inline constexpr std::size_t MAX_CONFIRMATION_FEE_RECORDS = 4096;
inline constexpr std::uint64_t MIN_CONFIRMATION_FEE_SAMPLES = 24;
inline constexpr std::uint64_t MIN_CONFIRMATION_FEE_BLOCKS = 4;
inline constexpr std::uint64_t CONFIRMATION_FEE_SUCCESS_PERCENT = 90;

enum class ConfirmationFeeStatus : Byte { insufficient_samples, unknown_pending, unavailable, estimated };

/** Empirical local admission-to-selected-block delays at the exact target.
 * A rate is present only when the bounded recent cohorts pass the declared
 * sample criteria. It is a candidate rate, not a confirmation guarantee. */
struct ConfirmationFeeEstimate {
    Hash tip{};
    std::uint64_t tip_height{}, target{}, history_start_height{};
    std::uint64_t observations{}, successes{}, removed{}, immature{}, unknown_pending{};
    std::uint64_t sample_count{}, sample_successes{}, sample_admission_blocks{}, sample_confirmation_blocks{};
    std::uint64_t tail_count{}, tail_successes{};
    std::optional<Amount> rate_per_kb;
    ConfirmationFeeStatus status = ConfirmationFeeStatus::insufficient_samples;
    bool operator==(const ConfirmationFeeEstimate&) const = default;
};
} // namespace cupid
