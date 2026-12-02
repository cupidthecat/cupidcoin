// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include <functional>

namespace cupid {
struct ChainEntry {
    Block block;
    Work work{};
};
struct ChainChange {
    bool added = false;
    bool tip_changed = false;
    std::vector<Transaction> disconnected;
};

class Chain {
public:
    explicit Chain(ConsensusParams params = {});
    ChainChange add(const Block& block, std::uint64_t now,
                    const std::function<void(const Block&)>& persist = {});
    const Hash& tip() const { return tip_; }
    const BlockHeader& tip_header() const { return entries_.at(tip_).block.header; }
    const Work& work() const { return entries_.at(tip_).work; }
    const Ledger& ledger() const { return ledger_; }
    const ConsensusParams& params() const { return params_; }
    bool contains(const Hash& id) const { return entries_.contains(id); }
    const Block& block(const Hash& id) const { return entries_.at(id).block; }
    const std::vector<Hash>& arrival_order() const { return arrival_order_; }
    std::vector<Hash> path(const Hash& tip) const;
    std::vector<BlockHeader> ancestry(const Hash& tip) const;
private:
    Ledger state_at(const Hash& tip, std::uint64_t now) const;
    ConsensusParams params_;
    std::map<Hash, ChainEntry> entries_;
    std::vector<Hash> arrival_order_;
    Hash tip_{};
    Ledger ledger_;
};
} // namespace cupid
