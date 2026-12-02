// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"

#include <algorithm>
#include <iostream>
#include <limits>

using namespace cupid;

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

template <typename Action>
void rejects(Action action) {
    try { action(); } catch (const Error&) { return; }
    throw std::runtime_error("expected invalid proof error");
}

std::vector<Transaction> sample(std::size_t count) {
    Transaction tx;
    tx.coinbase = true;
    tx.coinbase_height = 42;
    Hash owner;
    owner.fill(0xa5);
    tx.outputs.push_back({100, ML_DSA_65, owner});
    std::vector<Transaction> txs(count, tx);
    for (std::size_t i = 0; i < count; ++i) txs[i].coinbase_nonce = i;
    return txs;
}

void reference_vectors() {
    std::size_t count, index;
    std::string witness_hex, root_hex, proof_hex;
    std::size_t checked = 0;
    while (std::cin >> count >> index >> witness_hex >> root_hex >> proof_hex) {
        const auto txs = sample(count);
        const auto root = hash_from_hex(root_hex);
        const auto witness = hash_from_hex(witness_hex);
        const auto proof = decode_witness_proof(unhex(proof_hex));
        require(witness == witness_id(txs.at(index)), "reference witness differs");
        require(root == merkle_root(txs), "reference root differs");
        require(proof == make_witness_proof(txs, index), "reference path differs");
        require(hex(encode_witness_proof(proof)) == proof_hex, "proof encoding differs");
        require(verify_witness_proof(witness, proof, root), "reference proof failed");
        ++checked;
    }
    require(std::cin.eof() && checked == 269, "incomplete reference vectors");
}

void boundaries() {
    auto txs = sample(7);
    txs[1].coinbase = false;
    txs[1].inputs.emplace_back().signature = {0x11, 0x12};
    const auto original = make_witness_proof(txs, 1);
    const auto root = merkle_root(txs);
    const auto witness = witness_id(txs[1]);
    const auto txid = transaction_id(txs[1]);
    require(!verify_witness_proof(txid, original, root), "accepted base ID");
    require(!verify_witness_proof(witness, original, Hash{}), "accepted wrong root");
    txs[1].inputs[0].signature[0] ^= 1;
    require(transaction_id(txs[1]) == txid, "fixture changed base transaction");
    require(!verify_witness_proof(witness_id(txs[1]), original, root), "accepted changed witness");
    auto proof = original;
    proof.transaction_count = 8;
    require(!verify_witness_proof(witness, proof, root), "accepted different count");
    proof = original;
    proof.index = 0;
    require(!verify_witness_proof(witness, proof, root), "accepted different position");
    proof = original;
    std::swap(proof.siblings[0], proof.siblings[1]);
    require(!verify_witness_proof(witness, proof, root), "accepted reordered siblings");
    proof = original;
    proof.siblings[0][0] ^= 1;
    require(!verify_witness_proof(witness, proof, root), "accepted changed sibling");

    const auto malformed = [&](const WitnessInclusionProof& invalid) {
        require(!verify_witness_proof(witness, invalid, root), "accepted invalid shape");
        rejects([&] { encode_witness_proof(invalid); });
    };
    malformed({0, 0, {}});
    malformed({1, 1, {}});
    malformed({MAX_BLOCK_TXS + 1, 0, {}});
    proof = original;
    proof.siblings.pop_back();
    malformed(proof);
    proof = original;
    proof.siblings.push_back(Hash{});
    malformed(proof);
    rejects([&] { make_witness_proof({}, 0); });
    rejects([&] { make_witness_proof(txs, std::numeric_limits<std::size_t>::max()); });
    rejects([&] { make_witness_proof(sample(MAX_BLOCK_TXS + 1), 0); });

    auto bytes = encode_witness_proof(original);
    for (std::size_t n = 0; n < bytes.size(); ++n)
        rejects([&] { decode_witness_proof(std::span(bytes).first(n)); });
    bytes.push_back(0);
    rejects([&] { decode_witness_proof(bytes); });
    for (std::size_t field : {0U, 4U, 8U}) {
        bytes = encode_witness_proof(original);
        std::fill_n(bytes.begin() + field, 4, 0xff);
        rejects([&] { decode_witness_proof(bytes); });
    }
}
} // namespace

int main() {
    try {
        reference_vectors();
        boundaries();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
