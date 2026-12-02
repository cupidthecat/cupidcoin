// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/consensus.hpp"
#include <functional>

namespace cupid {
/** Net changes from a block's parent to its validated ledger. */
struct LedgerDelta {
    Utxos spent;
    Utxos created;
    std::set<Hash> transaction_ids;
};
struct ChainEntry {
    Block block;
    Work work{};
    LedgerDelta delta;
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
    /** Only the headers needed for the next block's difficulty and median time. */
    std::vector<BlockHeader> validation_ancestry(const Hash& tip) const;
private:
    struct BranchPaths {
        std::vector<Hash> disconnect; // tip to common ancestor (exclusive)
        std::vector<Hash> connect; // common ancestor (exclusive) to new parent
    };
    BranchPaths branch_paths(const Hash& from, const Hash& to) const;
    Ledger state_at(const BranchPaths& paths) const;
    ConsensusParams params_;
    std::map<Hash, ChainEntry> entries_;
    std::vector<Hash> arrival_order_;
    Hash tip_{};
    Ledger ledger_;
};
} // namespace cupid
