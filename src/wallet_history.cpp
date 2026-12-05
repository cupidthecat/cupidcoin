// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_history.hpp"
#include "cupid/node.hpp"
#include "wallet_history_scan.hpp"
#include <algorithm>
#include <limits>

namespace cupid {

WatchOwners::WatchOwners(std::span<const Hash> owners) {
    if (owners.empty() || owners.size() > MAX_WATCH_OWNERS)
        throw Error("watch owner count must be in 1..256");
    owners_.assign(owners.begin(), owners.end());
    std::sort(owners_.begin(), owners_.end());
    if (is_zero(owners_.front())) throw Error("history owner must be nonzero");
    if (std::adjacent_find(owners_.begin(), owners_.end()) != owners_.end())
        throw Error("duplicate watch owner");
}

bool WatchOwners::contains(const Hash& owner) const {
    return std::binary_search(owners_.begin(), owners_.end(), owner);
}

Hash WatchOwners::commitment() const {
    Bytes transcript;
    transcript.reserve(owners_.size() * Hash{}.size());
    for (const auto& owner : owners_)
        transcript.insert(transcript.end(), owner.begin(), owner.end());
    return tagged_hash("CupidCoin/watch-owners/v1", transcript);
}

std::optional<WatchHistoryCursor> WatchHistoryPage::continuation() const {
    if (!history.next_height) return std::nullopt;
    return WatchHistoryCursor{owners, history.tip, *history.next_height};
}

namespace {
using history_detail::accumulate;

void scan_block(const Block& block, const LedgerDelta& delta, const WatchOwners& owners,
                const Hash& block_hash, std::uint64_t confirmations,
                std::vector<HistoryEntry>& entries) {
    history_detail::scan_transactions(block, delta, [&](std::uint32_t, const Hash& txid,
        const Transaction& tx, const std::vector<const TxOutput*>& previous) {
        Amount received = 0;
        Amount spent = 0;
        for (const auto& output : tx.outputs)
            if (owners.contains(output.owner)) accumulate(received, output.amount);
        for (const auto* output : previous) {
            if (owners.contains(output->owner)) accumulate(spent, output->amount);
        }
        if (received != 0 || spent != 0)
            entries.push_back({txid, block_hash, block.header.height, confirmations,
                               tx.coinbase, received, spent});
    });
}
HistoryPage scan_history(const Node& node, const WatchOwners& owners,
                         std::uint64_t first_height, std::uint64_t count,
                         std::optional<Hash> expected_tip) {
    if (first_height == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
        throw Error("history requires a positive first height and a count in 1..16");
    const auto& chain = node.chain();
    HistoryPage page{chain.tip(), chain.tip_header().height, first_height, std::nullopt, {}};
    if (expected_tip && *expected_tip != page.tip)
        throw Error("history tip changed; restart the scan");
    if (first_height > page.tip_height) {
        if (first_height - page.tip_height != 1) throw Error("history starts beyond the selected tip");
        return page;
    }
    const auto remaining = page.tip_height - first_height + 1;
    const auto scanned = std::min(count, remaining);
    for (std::uint64_t offset = 0; offset < scanned; ++offset) {
        const auto height = first_height + offset;
        const auto block_hash = chain.active_id(height);
        const auto body = node.block(block_hash);
        scan_block(body, *chain.delta(block_hash), owners, block_hash,
                   page.tip_height - height + 1, page.entries);
    }
    if (scanned < remaining) page.next_height = first_height + scanned;
    return page;
}
} // namespace

HistoryPage confirmed_history(const Node& node, const Hash& owner,
                              std::uint64_t first_height, std::uint64_t count,
                              std::optional<Hash> expected_tip) {
    return scan_history(node, WatchOwners(std::span(&owner, 1)), first_height, count, expected_tip);
}

WatchHistoryPage watch_history(const Node& node, const WatchOwners& owners,
                               std::uint64_t first_height, std::uint64_t count) {
    return {owners, scan_history(node, owners, first_height, count, std::nullopt)};
}

WatchHistoryPage watch_history(const Node& node, const WatchHistoryCursor& cursor,
                               std::uint64_t count) {
    return {cursor.owners, scan_history(node, cursor.owners, cursor.next_height, count, cursor.tip)};
}

OwnerFirstReceipts confirmed_first_receipts(const Node& node, const WatchOwners& owners,
        std::uint64_t first, std::uint64_t count, const Hash& expected_tip) {
    const auto& chain = node.chain();
    const auto height = chain.tip_header().height;
    if (chain.tip() != expected_tip) throw Error("recovery tip changed; restart the scan");
    if (first == 0 || first - 1 > height || count > height - (first - 1))
        throw Error("receipt scan range exceeds the selected chain");
    OwnerFirstReceipts result{expected_tip, height, {}};
    result.entries.reserve(owners.values().size());
    for (const auto& owner : owners.values()) result.entries.push_back({owner, std::nullopt});
    for (std::uint64_t offset = 0; offset < count; ++offset) {
        const auto selected_height = first + offset;
        const auto block = node.block(chain.active_id(selected_height));
        for (const auto& tx : block.transactions) {
            for (const auto& output : tx.outputs) {
                const auto found = std::lower_bound(result.entries.begin(), result.entries.end(), output.owner,
                    [](const OwnerFirstReceipt& entry, const Hash& owner) { return entry.owner < owner; });
                if (found != result.entries.end() && found->owner == output.owner && !found->height)
                    found->height = selected_height;
            }
        }
    }
    return result;
}

WatchBalance Node::watch_balance(const WatchOwners& owners) const {
    const auto& selected = chain();
    WatchBalance result{selected.tip(), selected.tip_header().height};
    const auto charge = disk_owner_scan_budget();
    for (const auto& owner : owners.values()) {
        const auto funds = balances_with_work(owner, charge);
        accumulate(result.confirmed, funds.confirmed);
        accumulate(result.mature_next_block, funds.mature_next_block);
    }
    // Disk-selected enumeration checks the complete authenticated owner range
    // against SQL, including exhaustion, so omitted owner rows cannot pass.
    if (selected.disk_selected()) return result;
    // Indexed reads check returned rows against the selected ledger but cannot
    // by themselves detect omitted rows. Check completeness with one pass.
    Amount expected = 0;
    for (const auto& [point, coin] : selected.ledger().coins)
        if (owners.contains(coin.output.owner)) accumulate(expected, coin.output.amount);
    if (expected != result.confirmed) {
        // Resolve the matching resident rows through the mirrored point view
        // to identify a missing coin and invalidate an inconsistent store.
        chainstate_.with_coin_view(selected, [&](const CoinView& view) {
            for (const auto& [point, coin] : selected.ledger().coins)
                if (owners.contains(coin.output.owner)) (void)view.coin(point);
        });
        throw CoinViewError("watch balance disagrees with selected ledger");
    }
    return result;
}

WatchUtxoPage Node::watch_utxos(const WatchOwners& owners, std::uint64_t count,
                                std::optional<WatchUtxoCursor> cursor) const {
    if (count == 0 || count > MAX_WATCH_UTXOS)
        throw Error("watch UTXO count must be in 1..128");
    const auto owner_set = owners.commitment();
    if (cursor && cursor->owner_set != owner_set)
        throw Error("watch UTXO cursor owner set changed; restart the scan");
    if (cursor && (!owners.contains(cursor->after.owner) || cursor->after.point.index >= MAX_OUTPUTS))
        throw Error("invalid watch UTXO cursor anchor");
    const auto& selected = chain();
    WatchUtxoPage page{owner_set, selected.tip(), selected.tip_header().height, std::nullopt, {}};
    if (cursor && cursor->tip != page.tip)
        throw Error("watch UTXO tip changed; restart the scan");
    if (page.tip_height == std::numeric_limits<std::uint64_t>::max())
        throw Error("block height exhausted");
    page.entries.reserve(static_cast<std::size_t>(count));
    std::optional<WatchUtxoKey> previous;
    std::size_t visited = 0;
    bool found_anchor = !cursor;
    bool more = false;
    const auto charge = disk_owner_scan_budget();
    for (const auto& owner : owners.values()) {
        chainstate_.for_owner_coins(selected, owner, [&](const OutPoint& point, const Coin& coin) {
            const WatchUtxoKey key{owner, point};
            if (previous && key <= *previous)
                throw CoinViewError("watch UTXO index returned duplicate or unordered rows");
            previous = key;
            ++visited;
            if (coin.height > page.tip_height)
                throw CoinViewError("owner coin height exceeds selected tip");
            if (cursor && key <= cursor->after) {
                if (key == cursor->after) found_anchor = true;
                return;
            }
            if (page.entries.size() == count) {
                more = true;
                return;
            }
            const bool mature = !coin.coinbase ||
                page.tip_height + 1 - coin.height >= selected.params().coinbase_maturity;
            page.entries.push_back({key, coin.output.amount, coin.height, coin.coinbase,
                                    mature, pending_.reserved.contains(point)});
        }, charge);
    }
    // Returned index rows are checked against the resident ledger. Count its
    // matching rows once to catch omitted coins, including those beyond this page.
    std::size_t expected = visited;
    if (!selected.disk_selected()) {
        expected = 0;
        for (const auto& [point, coin] : selected.ledger().coins)
            if (owners.contains(coin.output.owner)) ++expected;
    }
    if (expected != visited) {
        chainstate_.with_coin_view(selected, [&](const CoinView& view) {
            for (const auto& [point, coin] : selected.ledger().coins)
                if (owners.contains(coin.output.owner)) (void)view.coin(point);
        });
        throw CoinViewError("watch UTXO index disagrees with selected ledger");
    }
    if (!found_anchor) throw Error("watch UTXO cursor anchor is not a selected coin");
    if (more) page.cursor = WatchUtxoCursor{owner_set, page.tip, page.entries.back().key};
    return page;
}

PendingHistory Node::pending_history(const Hash& owner) const {
    return pending_history(WatchOwners(std::span(&owner, 1)));
}

PendingHistory Node::pending_history(const WatchOwners& owners) const {
    chainstate_.require_usable();
    PendingHistory result{chain_.tip(), chain_.tip_header().height, {}};
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        for (const auto& tx : pending_.transactions) {
            Amount received = 0;
            Amount spent = 0;
            for (const auto& output : tx.outputs)
                if (owners.contains(output.owner)) accumulate(received, output.amount);
            // Current mempool policy admits only confirmed inputs. A missing
            // prevout therefore indicates inconsistent state, not zero activity.
            for (const auto& input : tx.inputs) {
                const auto previous = view.coin(input.previous);
                if (!previous) throw CoinViewError("pending history input missing from selected state");
                if (owners.contains(previous->output.owner))
                    accumulate(spent, previous->output.amount);
            }
            if (received != 0 || spent != 0)
                result.entries.push_back({transaction_id(tx), received, spent});
        }
    });
    return result;
}
} // namespace cupid
