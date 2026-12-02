// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/codec.hpp"

namespace cupid {
Amount subsidy(std::uint64_t height, const ConsensusParams& params);
Hash target_from_bits(std::uint32_t bits);
std::uint32_t bits_from_target(const Hash& target);
bool valid_proof(const BlockHeader& header, const ConsensusParams& params);
Work block_work(std::uint32_t bits);
Work add_work(const Work& left, const Work& right);
std::uint32_t required_bits(const std::vector<BlockHeader>& ancestry,
                            const ConsensusParams& params);
std::uint64_t median_time(const std::vector<BlockHeader>& ancestry);
// Validates on a temporary view; exceptions leave the caller's ledger unchanged.
Amount apply_transaction(const Transaction& tx, Ledger& ledger, std::uint64_t height,
                         const ConsensusParams& params);
Ledger validate_block(const Block& block, const std::vector<BlockHeader>& ancestry,
                      const Ledger& parent, const ConsensusParams& params,
                      std::uint64_t now);
Block genesis_block(const ConsensusParams& params);
void mine_header(BlockHeader& header, const ConsensusParams& params,
                 std::uint64_t max_attempts = 10'000'000);
} // namespace cupid
