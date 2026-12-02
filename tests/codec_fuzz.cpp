// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"
#include <algorithm>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const cupid::Byte> bytes(data,size);
    try {
        const auto tx = cupid::decode_transaction(bytes);
        const auto encoded = cupid::encode_transaction(tx);
        if (!std::equal(encoded.begin(),encoded.end(),bytes.begin(),bytes.end())) std::abort();
    } catch (const cupid::Error&) {}
    try {
        const auto block = cupid::decode_block(bytes);
        const auto encoded = cupid::encode_block(block);
        if (!std::equal(encoded.begin(),encoded.end(),bytes.begin(),bytes.end())) std::abort();
    } catch (const cupid::Error&) {}
    cupid::WitnessInclusionProof proof;
    try { proof = cupid::decode_witness_proof(bytes); }
    catch (const cupid::Error&) { return 0; }
    const auto encoded = cupid::encode_witness_proof(proof);
    if (!std::equal(encoded.begin(), encoded.end(), bytes.begin(), bytes.end())) std::abort();
    return 0;
}
