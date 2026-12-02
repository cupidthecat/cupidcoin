// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"

#include <algorithm>
#include <iostream>

using namespace cupid;

int main() {
    ConsensusParams proposed;
    proposed.halving_interval = 210'000;
    // The fixture measures framing and witness lengths only.
    Transaction payment;
    payment.inputs.resize(1);
    payment.outputs.resize(2);
    payment.inputs[0].public_key.resize(PUBLIC_KEY_BYTES);
    payment.inputs[0].signature.resize(SIGNATURE_BYTES);
    Block base;
    Transaction reward;
    reward.coinbase = true;
    reward.outputs.resize(1);
    base.transactions.push_back(reward);
    const auto base_bytes = encode_block(base).size();
    const auto framed_bytes = encode_transaction(payment).size() + 4;
    const auto capacity = std::min({(MAX_BLOCK_BYTES - base_bytes) / framed_bytes,
                                    MAX_BLOCK_TXS - 1, MAX_BLOCK_SIGNATURES});
    std::cout << "base_bytes payment_framed_bytes one_input_capacity\n"
              << base_bytes << ' ' << framed_bytes << ' ' << capacity << '\n'
              << "era first_height last_height subsidy_units cumulative_units\n";
    Amount issued = 0;
    for (std::uint64_t era = 0; ; ++era) {
        const auto start = era * proposed.halving_interval;
        const auto first = std::max<std::uint64_t>(1, start);
        const auto last = start + proposed.halving_interval - 1;
        const auto value = subsidy(first, proposed);
        const auto blocks = last - first + 1;
        if (subsidy(last, proposed) != value || value > (MAX_MONEY - issued) / blocks)
            throw Error("proposed subsidy boundaries disagree with study");
        issued += value * blocks;
        std::cout << era << ' ' << first << ' ' << last << ' ' << value << ' ' << issued << '\n';
        if (value == 0) break;
    }
}
