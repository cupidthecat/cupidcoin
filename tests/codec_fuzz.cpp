// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"
#include "cupid/wallet_payment.hpp"
#include <algorithm>
#include <cstdlib>

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    const std::span<const cupid::Byte> bytes(data,size);
    if (size > 0 && size <= 112) {
        std::string text(reinterpret_cast<const char*>(data), size);
        try {
            const auto owner = cupid::parse_address(text, cupid::REGTEST_NETWORK);
            const auto format = text.starts_with("cpr1") ? cupid::AddressFormat::legacy : cupid::AddressFormat::bech32m;
            const auto canonical = cupid::address(owner, cupid::REGTEST_NETWORK, format);
            for (char& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
            if (text != canonical) std::abort();
        } catch (const cupid::Error&) {}
    }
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
    for (const auto network : {cupid::REGTEST_NETWORK, cupid::PRIVATE_TEST_NETWORK}) {
        try {
            const auto request = cupid::decode_payment_request(bytes, network);
            const auto encoded = cupid::encode_payment_request(request, network);
            if (!std::equal(encoded.begin(), encoded.end(), bytes.begin(), bytes.end())) std::abort();
        } catch (const cupid::Error&) {}
    }
    cupid::WitnessInclusionProof proof;
    try { proof = cupid::decode_witness_proof(bytes); }
    catch (const cupid::Error&) { return 0; }
    const auto encoded = cupid::encode_witness_proof(proof);
    if (!std::equal(encoded.begin(), encoded.end(), bytes.begin(), bytes.end())) std::abort();
    return 0;
}
