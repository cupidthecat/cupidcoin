// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"

namespace cupid {
inline constexpr std::size_t MAX_MEMPOOL_BYTES = 8'388'608;
inline constexpr std::size_t MAX_MEMPOOL_TXS = 256;

class Node {
public:
    explicit Node(std::filesystem::path directory, ConsensusParams params = {},
                  ChainstateMode mode = ChainstateMode::normal);
    const Chain& chain() const { chainstate_.require_usable(); return chain_; }
    const std::vector<Transaction>& pending() const { chainstate_.require_usable(); return pending_; }
    const std::filesystem::path& directory() const { return directory_; }
    bool recovered_tail() const { return log_.recovered_tail(); }
    bool loaded_chainstate() const { return chainstate_.loaded_cache(); }
    std::size_t replayed_blocks() const { return chainstate_.replayed_blocks(); }
    /** Fully revalidate all stored branches and compare every cached ledger delta. */
    void verify() const;
    ChainChange accept_block(const Block& block, std::uint64_t now = unix_time());
    Hash submit(const Transaction& tx);
    Block mine(const Hash& reward_owner, std::uint64_t now = unix_time());
    Transaction payment(const KeyPair& wallet, const Hash& recipient,
                        Amount amount, Amount fee) const;
    Amount balance(const Hash& owner, bool mature_only = false) const;
private:
    void save_pending(const std::vector<Transaction>& transactions) const;
    void load_pending();
    std::vector<Transaction> filter_pending(const std::vector<Transaction>& candidates) const;
    std::set<OutPoint> reserved_inputs() const;
    std::filesystem::path directory_;
    Chain chain_;
    BlockLog log_;
    Chainstate chainstate_;
    std::vector<Transaction> pending_;
};
} // namespace cupid
