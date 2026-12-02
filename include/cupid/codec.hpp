// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <string_view>

namespace cupid {
// Unsigned integers are fixed width, little endian. Counts and blob lengths are u32.
Bytes encode_transaction(const Transaction& tx, bool include_witness = true);
Transaction decode_transaction(std::span<const Byte> bytes);
/** Byte length of a canonical version-one block header. */
inline constexpr std::size_t BLOCK_HEADER_BYTES = 132;
Bytes encode_header(const BlockHeader& header);
/** Decode one complete header; reject truncated, trailing, or unknown-version data. */
BlockHeader decode_header(std::span<const Byte> bytes);
Bytes encode_block(const Block& block);
Block decode_block(std::span<const Byte> bytes);
/** Checksum of canonical stored block bytes, distinct from the consensus block identifier. */
Hash block_body_checksum(std::span<const Byte> body);
Hash transaction_id(const Transaction& tx);
Hash witness_id(const Transaction& tx);
Hash block_id(const BlockHeader& header);
Hash merkle_root(const std::vector<Transaction>& transactions);
// Prevouts must be in input order. Pure ML-DSA signs the returned full transcript.
Bytes signing_message(const Transaction& tx, std::size_t input_index,
                      const std::vector<TxOutput>& prevouts);
std::string address(const Hash& owner);
Hash parse_address(const std::string& value);
} // namespace cupid
