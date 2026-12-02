// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/chain.hpp"
#include <algorithm>
#include <limits>

namespace cupid {
Chain::Chain(ConsensusParams params) : params_(params) {
    const auto genesis = genesis_block(params_);
    tip_ = block_id(genesis.header);
    entries_.emplace(tip_, ChainEntry{genesis, block_work(genesis.header.bits)});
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

Ledger Chain::state_at(const Hash& tip, std::uint64_t now) const {
    if (tip == tip_) return ledger_;
    Ledger result;
    std::vector<BlockHeader> headers;
    for (const auto& id : path(tip)) {
        const auto& b = entries_.at(id).block;
        // Stored blocks already passed admission's wall-clock check. Replay must
        // survive a clock moving backwards without altering historical validity.
        if (b.header.height != 0)
            result = validate_block(b, headers, result, params_,
                                    std::max(now, b.header.timestamp));
        headers.push_back(b.header);
    }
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
    auto state = validate_block(b, ancestry(b.header.previous),
                                state_at(b.header.previous, now), params_, now);
    const auto work = add_work(parent->second.work, block_work(b.header.bits));
    ChainChange change;
    change.added = true;
    change.tip_changed = work > entries_.at(tip_).work;
    if (change.tip_changed) {
        const auto old_path = path(tip_);
        const auto new_parent_path = path(b.header.previous);
        std::size_t common = 0;
        while (common < old_path.size() && common < new_parent_path.size()
               && old_path[common] == new_parent_path[common]) ++common;
        for (std::size_t i = common; i < old_path.size(); ++i) {
            const auto& transactions = entries_.at(old_path[i]).block.transactions;
            for (const auto& tx : transactions)
                if (!tx.coinbase) change.disconnected.push_back(tx);
        }
    }
    // Allocate before the durability boundary. Moving a prepared map node and
    // appending an array to reserved capacity cannot fail from allocation.
    std::map<Hash, ChainEntry> prepared;
    prepared.emplace(id, ChainEntry{b, work});
    auto entry = prepared.extract(id);
    arrival_order_.reserve(arrival_order_.size() + 1);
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
