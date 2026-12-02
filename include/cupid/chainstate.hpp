// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/storage.hpp"
#include <functional>
#include <memory>

namespace cupid {
enum class ChainstateMode { normal, reindex };

/** Durable local validation cache. Blocks and every selected-state change share
 * one SQLite transaction. The caller serializes operations and holds the BlockLog
 * directory lock.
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
    /** Read one snapshot whose persisted tip must equal expected_tip. The callback
     * runs synchronously and must not retain the view, destroy the store, mutate
     * it, or perform blocking work. Owned Coin results may outlive the callback.
     * The read transaction ends before return; use results only after this call
     * succeeds. SQL and decoding failures throw CoinViewError; callback exceptions
     * retain their types. Unresolved cleanup makes the store unavailable.
     */
    void with_coin_view(const Hash& expected_tip,
                        const std::function<void(const CoinView&)>& consume) const;
    /** Read one canonical block as an owning value. Its checksum must match both
     * the stored checksum and the digest retained in the caller's loaded index.
     * Genesis has no stored row and is supplied by Node from its parameters.
     */
    Block read_block(const Hash& id, const Hash& expected_body_hash) const;
    /** Reject use after an ambiguous write or unresolved cleanup until the node reopens. */
    void require_usable() const;
    bool loaded_cache() const;
    std::size_t replayed_blocks() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace cupid
