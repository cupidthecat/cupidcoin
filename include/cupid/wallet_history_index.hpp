// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/wallet_history.hpp"
#include <functional>
#include <memory>

namespace cupid {

/** The history database is derived from a Node's selected chain and can be
 * discarded independently of the authoritative chainstate. */
enum class HistoryIndexMode { normal, rebuild };

struct HistoryIndexProgress {
    Hash tip;
    std::uint64_t tip_height{};
    std::uint64_t checked_height{};
};

struct HistoryIndexRefresh {
    Hash tip;
    std::uint64_t tip_height{};
    std::uint64_t retained_blocks{};
    std::uint64_t removed_blocks{};
    std::uint64_t source_blocks_read{};
};

struct OwnerFirstReceipt {
    Hash owner;
    std::optional<std::uint64_t> height;
};

/** First confirmed receipt for each requested public owner, in WatchOwners
 * order. A null height says only that the owner has no selected-chain receipt
 * at this tip; it says nothing about wallet issuance or pending activity. */
struct OwnerFirstReceipts {
    Hash tip;
    std::uint64_t tip_height{};
    std::vector<OwnerFirstReceipt> entries;
};

/** Derived, public selected-chain history in wallet-history.sqlite. No wallet
 * secrets or address grouping are stored. Keep the referenced Node alive and
 * serialize all access to both objects on their owning thread. One instance
 * per node directory is recommended. Opening verifies the complete selected
 * history against the loaded chain and pins a SQLite read snapshot. Refresh
 * verifies the retained prefix, replaces the disconnected suffix atomically
 * and checks the new read snapshot before exposing results. A query at a
 * changed Node tip fails until refresh. An interrupted or failed refresh
 * invalidates the instance; reopen to verify the resulting database.
 */
class WalletHistoryIndex {
public:
    using Progress = std::function<void(const HistoryIndexProgress&)>;
    explicit WalletHistoryIndex(const Node& node, HistoryIndexMode mode = HistoryIndexMode::normal,
                                const Progress& progress = {});
    ~WalletHistoryIndex();
    WalletHistoryIndex(const WalletHistoryIndex&) = delete;
    WalletHistoryIndex& operator=(const WalletHistoryIndex&) = delete;

    /** Reuse source-derived anchors only for the unchanged active prefix of
     * this instance. Progress is called after each checked height; callbacks
     * must not mutate the Node or reenter the index. An exception aborts the
     * refresh. */
    HistoryIndexRefresh refresh(const Progress& progress = {});
    const Node& node() const;
    HistoryIndexRefresh last_refresh() const;

    /** Same ordering, gross amounts and 16-block bound as watch_history.
     * Only the verified, current selected snapshot is queried. */
    WatchHistoryPage history(const WatchOwners& owners, std::uint64_t first_height,
                             std::uint64_t count, std::optional<Hash> expected_tip = std::nullopt) const;
    WatchHistoryPage history(const WatchHistoryCursor& cursor, std::uint64_t count) const;
    /** One indexed lookup per owner, including addresses with spent-only
     * confirmed activity. Each call accepts one bounded public owner set. */
    OwnerFirstReceipts first_receipts(const WatchOwners& owners,
                                     std::optional<Hash> expected_tip = std::nullopt) const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid
