// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"

namespace cupid {
/** Net changes from a block's parent to its validated ledger. All values are owned.
 * Outputs created and consumed within the block appear in neither coin map;
 * their transaction identifiers remain in history.
 */
struct LedgerDelta {
    Utxos spent;
    Utxos created;
    std::set<Hash> transaction_ids;
    bool operator==(const LedgerDelta&) const = default;
};

Amount subsidy(std::uint64_t height, const ConsensusParams& params);
Hash target_from_bits(std::uint32_t bits);
std::uint32_t bits_from_target(const Hash& target);
bool valid_proof(const BlockHeader& header, const ConsensusParams& params);
Work block_work(std::uint32_t bits);
Work add_work(const Work& left, const Work& right);
std::uint32_t required_bits(const std::vector<BlockHeader>& ancestry,
                            const ConsensusParams& params);
std::uint64_t median_time(const std::vector<BlockHeader>& ancestry);
/** Check a non-genesis header before performing any ledger work. */
void validate_header(const BlockHeader& header, const std::vector<BlockHeader>& ancestry,
                     const ConsensusParams& params, std::uint64_t now);
/** Validate a regular transaction without changing the ledger; return its fee. */
Amount check_transaction(const Transaction& tx, const Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params);
/** Apply a regular transaction atomically; exceptions leave the ledger unchanged. */
Amount apply_transaction(const Transaction& tx, Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params);
/** Validate against an immutable parent using storage proportional to the block's
 * changes. The parent must represent the supplied ancestry's selected state.
 */
LedgerDelta validate_block_delta(const Block& block, const std::vector<BlockHeader>& ancestry,
                                const Ledger& parent, const ConsensusParams& params,
                                std::uint64_t now);
/** Validate a block and materialize its complete resulting ledger. */
Ledger validate_block(const Block& block, const std::vector<BlockHeader>& ancestry,
                      const Ledger& parent, const ConsensusParams& params,
                      std::uint64_t now);
Block genesis_block(const ConsensusParams& params);
void mine_header(BlockHeader& header, const ConsensusParams& params,
                 std::uint64_t max_attempts = 10'000'000);
} // namespace cupid
