// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <optional>

namespace cupid {
class Node;
inline constexpr std::uint64_t MAX_HISTORY_BLOCKS = 16;
inline constexpr std::size_t MAX_WATCH_OWNERS = 256;
inline constexpr std::uint64_t MAX_WATCH_UTXOS = 128;

/** A nonempty set of distinct public owner commitments in lexicographic order.
 * Construction rejects zero owners, duplicates and sets exceeding the limit.
 * No private key material is needed. */
class WatchOwners {
public:
    explicit WatchOwners(std::span<const Hash> owners);
    WatchOwners(const WatchOwners&) = default;
    WatchOwners& operator=(const WatchOwners&) = default;
    std::span<const Hash> values() const { return owners_; }
    bool contains(const Hash& owner) const;
    /** Domain-separated hash of the concatenated, sorted fixed-width owners. */
    Hash commitment() const;
    bool operator==(const WatchOwners&) const = default;
private:
    std::vector<Hash> owners_;
};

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

/** The next height is valid only for these owners and the selected tip. */
struct WatchHistoryCursor {
    WatchOwners owners;
    Hash tip;
    std::uint64_t next_height;
};

/** Each matching transaction occurs once, with gross receipts and spends
 * summed across the entire owner set (including internal transfers). */
struct WatchHistoryPage {
    WatchOwners owners;
    HistoryPage history;
    std::optional<WatchHistoryCursor> continuation() const;
};

struct OwnerFirstReceipt {
    Hash owner;
    std::optional<std::uint64_t> height;
};

/** First confirmed receipt for each requested public owner in WatchOwners
 * order, within the range scanned at this tip. A missing receipt establishes
 * no issuance information. */
struct OwnerFirstReceipts {
    Hash tip;
    std::uint64_t tip_height{};
    std::vector<OwnerFirstReceipt> entries;
};

/** Aggregate selected unspent balances, including confirmed outputs reserved
 * by pending payments. Pending receipts are excluded. */
struct WatchBalance {
    Hash tip;
    std::uint64_t tip_height;
    Amount confirmed{};
    Amount mature_next_block{};
};

/** UTXOs are ordered by public owner commitment, then by OutPoint. */
struct WatchUtxoKey {
    Hash owner;
    OutPoint point;
    auto operator<=>(const WatchUtxoKey&) const = default;
};

/** Resume strictly after an existing selected UTXO in the same owner set. */
struct WatchUtxoCursor {
    Hash owner_set;
    Hash tip;
    WatchUtxoKey after;
};

struct WatchUtxoEntry {
    WatchUtxoKey key;
    Amount amount;
    std::uint64_t height;
    bool coinbase;
    bool mature_next_block;
    bool reserved;
};

/** Selected confirmed UTXOs only. Reservation reflects the local mempool
 * at query time and can change across pages even at an unchanged tip. */
struct WatchUtxoPage {
    Hash owner_set;
    Hash tip;
    std::uint64_t tip_height;
    std::optional<WatchUtxoCursor> cursor;
    std::vector<WatchUtxoEntry> entries;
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

/** Scan a bounded selected-block page once for all owners. The result uses
 * the same block/transaction ordering and gross amounts as confirmed_history.
 * Caller serializes Node access. */
WatchHistoryPage watch_history(const Node& node, const WatchOwners& owners,
                               std::uint64_t first_height, std::uint64_t count);
/** Continue the exact owner set at its original tip; reject a changed tip. */
WatchHistoryPage watch_history(const Node& node, const WatchHistoryCursor& cursor,
                               std::uint64_t count);

/** Read the requested range of selected bodies at the exact tip. A zero
 * count returns an empty observation at a valid starting height. Callers
 * that service other work should impose a block limit on each invocation. */
OwnerFirstReceipts confirmed_first_receipts(const Node& node, const WatchOwners& owners,
    std::uint64_t first, std::uint64_t count, const Hash& expected_tip);
} // namespace cupid
