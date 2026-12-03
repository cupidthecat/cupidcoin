// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/types.hpp"
#include <functional>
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
/** The rules digest carried by the testnet-v1 genesis header. */
Hash testnet_v1_rules_hash();
/** One position in the ordered witness tree. Siblings run from the leaf up.
 * A promoted rightmost node has no sibling entry at that level.
 */
struct WitnessInclusionProof {
    std::uint32_t transaction_count{};
    std::uint32_t index{};
    std::vector<Hash> siblings;
    bool operator==(const WitnessInclusionProof&) const = default;
};
/** Build a path from the full ordered block body. Throws for an absent position. */
WitnessInclusionProof make_witness_proof(const std::vector<Transaction>& transactions,
                                        std::size_t index);
/** Verify a witness ID against a separately obtained header root. The caller
 * establishes header validity and chain membership. Hash-provider failures throw.
 */
bool verify_witness_proof(const Hash& witness, const WitnessInclusionProof& proof,
                          const Hash& expected_root);
/** Version-one offline encoding. Both directions require the exact path length. */
Bytes encode_witness_proof(const WitnessInclusionProof& proof);
WitnessInclusionProof decode_witness_proof(std::span<const Byte> bytes);
// Prevouts must be in input order. Pure ML-DSA signs the returned full transcript.
Bytes signing_message(const Transaction& tx, std::size_t input_index,
                      const std::vector<TxOutput>& prevouts);
/** Visit the pure ML-DSA message for each input in order. The base and
 * previous outputs are captured before the first call. Each span is valid
 * only during its callback. The wallet may fill the excluded witness fields.
 */
void for_each_signing_message(const Transaction& tx, const std::vector<TxOutput>& prevouts,
                              const std::function<void(std::size_t, std::span<const Byte>)>& consume);
std::string address(const Hash& owner);
Hash parse_address(const std::string& value);
enum class AddressFormat { legacy, bech32m };
/** Encode an owner for the selected test network. Legacy encoding is regtest-only. */
std::string address(const Hash& owner, std::uint32_t network, AddressFormat format);
/** Decode a supported address and require the caller's selected test network. */
Hash parse_address(const std::string& value, std::uint32_t network);
} // namespace cupid
