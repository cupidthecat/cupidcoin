// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_history.hpp"
#include "cupid/node.hpp"
#include <algorithm>

namespace cupid {
namespace {
void accumulate(Amount& sum, Amount amount) {
    if (amount > MAX_MONEY || sum > MAX_MONEY - amount)
        throw Error("history amount exceeds money range");
    sum += amount;
}

void scan_block(const Block& block, const LedgerDelta& delta, const Hash& owner,
                const Hash& block_hash, std::uint64_t confirmations,
                std::vector<HistoryEntry>& entries) {
    // Undo contains only outputs that existed before this block. Earlier regular
    // transactions supply inputs created and consumed inside the same block.
    std::map<Hash, const Transaction*> earlier;
    for (const auto& tx : block.transactions) {
        const auto txid = transaction_id(tx);
        Amount received = 0;
        Amount spent = 0;
        for (const auto& output : tx.outputs)
            if (output.owner == owner) accumulate(received, output.amount);
        for (const auto& input : tx.inputs) {
            const auto old = delta.spent.find(input.previous);
            const TxOutput* output = nullptr;
            if (old != delta.spent.end()) {
                output = &old->second.output;
            } else {
                const auto prior = earlier.find(input.previous.txid);
                if (prior == earlier.end() || input.previous.index >= prior->second->outputs.size())
                    throw Error("history input missing from block and undo data");
                output = &prior->second->outputs[input.previous.index];
            }
            if (output->owner == owner) accumulate(spent, output->amount);
        }
        if (received != 0 || spent != 0)
            entries.push_back({txid, block_hash, block.header.height, confirmations,
                               tx.coinbase, received, spent});
        if (!tx.coinbase && !earlier.emplace(txid, &tx).second)
            throw Error("duplicate transaction in history block");
    }
}
} // namespace

HistoryPage confirmed_history(const Node& node, const Hash& owner,
                              std::uint64_t first_height, std::uint64_t count,
                              std::optional<Hash> expected_tip) {
    if (is_zero(owner)) throw Error("history owner must be nonzero");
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
        scan_block(body, chain.entry(block_hash).delta, owner, block_hash,
                   page.tip_height - height + 1, page.entries);
    }
    if (scanned < remaining) page.next_height = first_height + scanned;
    return page;
}

PendingHistory Node::pending_history(const Hash& owner) const {
    if (is_zero(owner)) throw Error("history owner must be nonzero");
    chainstate_.require_usable();
    PendingHistory result{chain_.tip(), chain_.tip_header().height, {}};
    chainstate_.with_coin_view(chain_, [&](const CoinView& view) {
        for (const auto& tx : pending_.transactions) {
            Amount received = 0;
            Amount spent = 0;
            for (const auto& output : tx.outputs)
                if (output.owner == owner) accumulate(received, output.amount);
            // Current mempool policy admits only confirmed inputs. A missing
            // prevout therefore indicates inconsistent state, not zero activity.
            for (const auto& input : tx.inputs) {
                const auto previous = view.coin(input.previous);
                if (!previous) throw CoinViewError("pending history input missing from selected state");
                if (previous->output.owner == owner)
                    accumulate(spent, previous->output.amount);
            }
            if (received != 0 || spent != 0)
                result.entries.push_back({transaction_id(tx), received, spent});
        }
    });
    return result;
}
} // namespace cupid
