// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/codec.hpp"
#include "cupid/consensus.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>

using namespace cupid;

namespace {
void compare(std::size_t inputs, bool verify) {
    Transaction tx;
    std::vector<TxOutput> prevouts;
    for (std::size_t i = 0; i < inputs; ++i) {
        Hash txid{};
        txid.front() = static_cast<Byte>(i + 1);
        tx.inputs.push_back({{txid, 0}, 0xffffffffU, {}, {}});
        prevouts.push_back({10 * COIN + i, ML_DSA_65, txid});
    }
    tx.outputs = {prevouts.front(), prevouts.back()};
    for (auto& output : tx.outputs) output.amount = COIN;
    if (verify) {
        const auto key = KeyPair::generate();
        const auto owner = key.owner();
        Ledger ledger;
        for (std::size_t i = 0; i < inputs; ++i) {
            prevouts[i].owner = owner;
            tx.inputs[i].public_key = key.public_key();
            ledger.coins.emplace(tx.inputs[i].previous, Coin{prevouts[i], 1, false});
        }
        for (std::size_t i = 0; i < inputs; ++i)
            tx.inputs[i].signature = key.sign(signing_message(tx, i, prevouts));
        (void)check_transaction(tx, ledger, 2, ConsensusParams{});
    }
    std::size_t bytes_per_set = 0;
    for_each_signing_message(tx, prevouts, [&](std::size_t i, std::span<const Byte> message) {
        if (!std::ranges::equal(message, signing_message(tx, i, prevouts)))
            throw Error("input message differs between encoders");
        bytes_per_set += message.size();
    });
    const std::size_t repetitions = verify ? 2 : 20;
    const auto measure = [&](bool shared) {
        std::size_t observed = 0;
        const auto consume = [&](std::size_t i, std::span<const Byte> message) {
            if (verify && !verify_signature(tx.inputs[i].public_key, tx.inputs[i].signature, message))
                throw Error("signature verification failed");
            observed += message.size();
        };
        const auto begin = std::chrono::steady_clock::now();
        for (std::size_t r = 0; r < repetitions; ++r) {
            if (shared) {
                for_each_signing_message(tx, prevouts, consume);
            } else {
                for (std::size_t i = 0; i < inputs; ++i)
                    consume(i, signing_message(tx, i, prevouts));
            }
        }
        const auto duration = std::chrono::steady_clock::now() - begin;
        if (observed != bytes_per_set * repetitions) throw Error("incomplete transcript delivery");
        return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
    };
    for (unsigned round = 0; round <= 11; ++round) {
        const bool shared_first = (round % 2 == 0);
        const auto first = measure(shared_first);
        const auto second = measure(!shared_first);
        if (round == 0) continue;
        std::cout << (verify ? "verify" : "encode") << ',' << inputs << ',' << bytes_per_set << ','
                  << repetitions << ',' << round << ','
                  << (shared_first ? second : first) << ',' << (shared_first ? first : second) << '\n';
    }
}
}

int main() {
    std::cout << "mode,inputs,message_bytes_per_set,repetitions,round,separate_ns,shared_ns\n";
    for (const bool verify : {false, true})
        for (const std::size_t inputs : {1U, 8U, 32U, 128U}) compare(inputs, verify);
}
