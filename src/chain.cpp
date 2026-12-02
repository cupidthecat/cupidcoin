// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/chain.hpp"
#include <algorithm>
#include <limits>

namespace cupid {
namespace {
LedgerDelta block_delta(const Block& block, const Ledger& parent, const Ledger& result) {
    LedgerDelta delta;
    for (const auto& tx : block.transactions) {
        const auto id = transaction_id(tx);
        delta.transaction_ids.insert(id);
        for (const auto& input : tx.inputs) {
            const auto coin = parent.coins.find(input.previous);
            if (coin != parent.coins.end()) delta.spent.insert(*coin);
        }
        for (std::size_t i = 0; i < tx.outputs.size(); ++i) {
            const OutPoint point{id, static_cast<std::uint32_t>(i)};
            const auto coin = result.coins.find(point);
            if (coin != result.coins.end()) delta.created.insert(*coin);
        }
    }
    // Outputs created and spent within the same block belong to neither
    // boundary state. Their transaction identifiers still enter history.
    return delta;
}

void remove_coins(Ledger& ledger, const Utxos& coins) {
    for (const auto& [point, expected] : coins) {
        const auto current = ledger.coins.find(point);
        if (current == ledger.coins.end() || current->second != expected)
            throw Error("inconsistent chain ledger delta");
        ledger.coins.erase(current);
    }
}

void restore_coins(Ledger& ledger, const Utxos& coins) {
    for (const auto& coin : coins) {
        if (!ledger.coins.insert(coin).second) throw Error("chain ledger delta would overwrite a coin");
    }
}

void disconnect(Ledger& ledger, const LedgerDelta& delta) {
    remove_coins(ledger, delta.created);
    restore_coins(ledger, delta.spent);
    for (const auto& id : delta.transaction_ids)
        if (ledger.transaction_ids.erase(id) != 1) throw Error("missing disconnected transaction identifier");
}

void connect(Ledger& ledger, const LedgerDelta& delta) {
    remove_coins(ledger, delta.spent);
    restore_coins(ledger, delta.created);
    for (const auto& id : delta.transaction_ids)
        if (!ledger.transaction_ids.insert(id).second) throw Error("duplicate connected transaction identifier");
}
} // namespace

Chain::Chain(ConsensusParams params) : params_(params) {
    const auto genesis = genesis_block(params_);
    tip_ = block_id(genesis.header);
    entries_.emplace(tip_, ChainEntry{genesis, block_work(genesis.header.bits), {}});
}

std::vector<Hash> Chain::path(const Hash& tip) const {
    std::vector<Hash> result;
    auto current = tip;
    for (;;) {
        const auto it = entries_.find(current);
        if (it == entries_.end()) throw Error("unknown block ancestry");
        result.push_back(current);
        if (it->second.block.header.height == 0) break;
        current = it->second.block.header.previous;
        if (result.size() > entries_.size()) throw Error("cyclic block ancestry");
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<BlockHeader> Chain::ancestry(const Hash& tip) const {
    std::vector<BlockHeader> result;
    for (const auto& id : path(tip)) result.push_back(entries_.at(id).block.header);
    return result;
}

std::vector<BlockHeader> Chain::validation_ancestry(const Hash& tip) const {
    const auto& last = entries_.at(tip).block.header;
    std::uint64_t count = 11;
    if (!params_.no_retarget && params_.retarget_interval >= 2 &&
        last.height != std::numeric_limits<std::uint64_t>::max() &&
        (last.height + 1) % params_.retarget_interval == 0) {
        count = std::max(count, params_.retarget_interval);
    }
    std::vector<BlockHeader> result;
    auto current = tip;
    while (count-- != 0) {
        const auto& header = entries_.at(current).block.header;
        result.push_back(header);
        if (header.height == 0) break;
        current = header.previous;
    }
    std::reverse(result.begin(), result.end());
    return result;
}

Chain::BranchPaths Chain::branch_paths(const Hash& from, const Hash& to) const {
    BranchPaths result;
    auto left = from;
    auto right = to;
    while (left != right) {
        const auto& a = entries_.at(left).block.header;
        const auto& b = entries_.at(right).block.header;
        if (a.height >= b.height) {
            result.disconnect.push_back(left);
            left = a.previous;
        }
        if (b.height >= a.height) {
            result.connect.push_back(right);
            right = b.previous;
        }
    }
    std::reverse(result.connect.begin(), result.connect.end());
    return result;
}

Ledger Chain::state_at(const BranchPaths& paths) const {
    Ledger result = ledger_;
    for (const auto& id : paths.disconnect) disconnect(result, entries_.at(id).delta);
    for (const auto& id : paths.connect) connect(result, entries_.at(id).delta);
    return result;
}

ChainChange Chain::add(const Block& b, std::uint64_t now,
                       const std::function<void(const Block&)>& persist) {
    const auto id = block_id(b.header);
    if (const auto known = entries_.find(id); known != entries_.end()) {
        if (encode_block(known->second.block) != encode_block(b))
            throw Error("known block header has a different body");
        return {};
    }
    const auto parent = entries_.find(b.header.previous);
    if (parent == entries_.end()) throw Error("unknown parent block");
    const auto headers = validation_ancestry(b.header.previous);
    // Reject invalid candidate headers before walking or copying side-chain state.
    validate_header(b.header, headers, params_, now);
    const auto paths = branch_paths(tip_, b.header.previous);
    Ledger fork_state;
    const Ledger* parent_state = &ledger_;
    if (b.header.previous != tip_) {
        fork_state = state_at(paths);
        parent_state = &fork_state;
    }
    auto state = validate_block(b, headers, *parent_state, params_, now);
    auto delta = block_delta(b, *parent_state, state);
    const auto work = add_work(parent->second.work, block_work(b.header.bits));
    ChainChange change;
    change.added = true;
    change.tip_changed = work > entries_.at(tip_).work;
    if (change.tip_changed) {
        for (auto it = paths.disconnect.rbegin(); it != paths.disconnect.rend(); ++it) {
            const auto& transactions = entries_.at(*it).block.transactions;
            for (const auto& tx : transactions)
                if (!tx.coinbase) change.disconnected.push_back(tx);
        }
    }
    // Allocate before the durability boundary. Moving a prepared map node and
    // appending an array to reserved capacity cannot fail from allocation.
    std::map<Hash, ChainEntry> prepared;
    prepared.emplace(id, ChainEntry{b, work, std::move(delta)});
    auto entry = prepared.extract(id);
    if (arrival_order_.size() == arrival_order_.capacity()) {
        const auto size = arrival_order_.size();
        const auto limit = arrival_order_.max_size();
        if (size == limit) throw Error("block index capacity exhausted");
        arrival_order_.reserve(size > limit / 2 ? limit : std::max<std::size_t>(1, size * 2));
    }
    // Complete all consensus checks before any durable or visible state change.
    if (persist) persist(b);
    entries_.insert(std::move(entry));
    arrival_order_.push_back(id);
    if (change.tip_changed) {
        tip_ = id;
        ledger_ = std::move(state);
    }
    return change;
}
} // namespace cupid
