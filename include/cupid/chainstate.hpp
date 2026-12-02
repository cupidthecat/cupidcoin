// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/storage.hpp"
#include <memory>

namespace cupid {
enum class ChainstateMode { normal, reindex };

/** Durable local validation cache. Blocks and every selected-state change share
 * one SQLite transaction. The caller must hold the BlockLog directory lock.
 * Cache checksums detect accidental damage; they do not authenticate an attacker
 * who can rewrite the database. Explicit reindex revalidates canonical blocks.
 */
class Chainstate {
public:
    Chainstate(const std::filesystem::path& directory, const ConsensusParams& params);
    ~Chainstate();
    Chainstate(const Chainstate&) = delete;
    Chainstate& operator=(const Chainstate&) = delete;
    void load(Chain& chain, BlockLog& legacy, ChainstateMode mode);
    void commit(const Chain& chain, const ChainUpdate& update);
    /** Reject further use after an ambiguous write failure until the node reopens. */
    void require_usable() const;
    bool loaded_cache() const;
    std::size_t replayed_blocks() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid
