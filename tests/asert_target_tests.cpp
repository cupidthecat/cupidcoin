// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"

#include <iostream>
#include <limits>
#include <sstream>
#include <string>

namespace {
using namespace cupid;

template <typename Check>
void rejects(Check check) {
    try { check(); } catch (const Error&) { return; }
    throw Error("accepted invalid ASERT parameters or height");
}

void invalid_schedules() {
    ConsensusParams params;
    params.no_retarget = false;
    params.asert = AsertSchedule{0, params.pow_limit_bits};
    rejects([&] { (void)genesis_block(params); });
    params.asert->half_life = 1;
    params.asert->initial_bits = 0x3100ffffU;
    rejects([&] { (void)genesis_block(params); });
    params.asert->initial_bits = 0x03000001U;
    rejects([&] { (void)genesis_block(params); });
    params.asert->initial_bits = params.pow_limit_bits;
    params.no_retarget = true;
    rejects([&] { (void)genesis_block(params); });
    params.no_retarget = false;
    params.target_spacing = 0;
    rejects([&] { (void)genesis_block(params); });
    params.target_spacing = 1;
    BlockHeader parent = genesis_block(params).header;
    parent.height = std::numeric_limits<std::uint64_t>::max();
    rejects([&] { (void)required_bits({parent}, params); });
}
} // namespace

int main() {
    try {
        invalid_schedules();
        std::size_t checked = 0;
        std::string row;
        while (std::getline(std::cin, row)) {
            std::istringstream input(row);
            ConsensusParams params;
            params.no_retarget = false;
            params.asert.emplace();
            BlockHeader parent;
            std::uint32_t expected{};
            if (!(input >> parent.height >> parent.timestamp >> params.genesis_timestamp >>
                  params.target_spacing >> params.asert->half_life >> params.asert->initial_bits >>
                  params.pow_limit_bits >> expected) || (input >> std::ws).peek() != std::char_traits<char>::eof())
                throw Error("invalid ASERT vector row");
            parent.bits = params.asert->initial_bits;
            const auto actual = required_bits({parent}, params);
            if (actual != expected) {
                std::cerr << "ASERT row " << checked + 1 << " (" << row << ") expected " << std::hex
                          << expected << " but got " << actual << '\n';
                return 1;
            }
            ++checked;
        }
        if (!std::cin.eof() || checked == 0) throw Error("missing ASERT vectors");
        std::cout << "ASERT matched " << checked << " compact targets and rejected six invalid cases\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
