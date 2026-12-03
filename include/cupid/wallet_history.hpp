// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <optional>

namespace cupid {
class Node;
inline constexpr std::uint64_t MAX_HISTORY_BLOCKS = 16;

struct HistoryEntry {
    Hash txid;
    Hash block;
    std::uint64_t height;
    std::uint64_t confirmations;
    bool coinbase;
    Amount received;
    Amount spent;
};

struct HistoryPage {
    Hash tip;
    std::uint64_t tip_height;
    std::uint64_t first_height;
    std::optional<std::uint64_t> next_height;
    std::vector<HistoryEntry> entries;
};

struct PendingHistoryEntry {
    Hash txid;
    Amount received;
    Amount spent;
};

/** Local mempool activity observed at one selected tip. The entries are in
 * mempool order, with gross receipts and spent confirmed outputs separated.
 * A payment may disappear without confirmation. */
struct PendingHistory {
    Hash tip;
    std::uint64_t tip_height;
    std::vector<PendingHistoryEntry> entries;
};

/** Scan at most MAX_HISTORY_BLOCKS selected blocks, in height and transaction
 * order. Gross received and spent amounts include change and same-block spends.
 * Pending payments are excluded. Supply the returned tip on continuation; any
 * selected-tip change invalidates the cursor. Height one past tip yields an empty
 * final page. Caller serializes Node access, as for other Node queries.
 */
HistoryPage confirmed_history(const Node& node, const Hash& owner,
                              std::uint64_t first_height, std::uint64_t count,
                              std::optional<Hash> expected_tip = std::nullopt);
} // namespace cupid
