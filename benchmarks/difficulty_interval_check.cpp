// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"
#include <iostream>
#include <string>
#include <vector>

int main() {
    cupid::ConsensusParams params;
    params.no_retarget = false;
    // The study emits three complete traces from height 0 through 4096.
    constexpr std::size_t tip_height = 4096;
    constexpr std::size_t expected_scenarios = 3;
    std::string name;
    std::string scenario;
    std::vector<cupid::BlockHeader> ancestry;
    std::size_t checked = 0;
    std::size_t scenarios = 0;
    while (std::cin >> name) {
        cupid::BlockHeader header;
        if (!(std::cin >> header.height >> header.timestamp >> header.bits)) return 2;
        if (header.height == 0) {
            if (!ancestry.empty() && ancestry.size() != tip_height + 1) return 2;
            ancestry.clear();
            scenario = name;
            ++scenarios;
        }
        if (name != scenario || header.height != ancestry.size() || header.height > tip_height)
            return 2;
        if (header.height >= 2) {
            const auto actual = cupid::required_bits(ancestry, params);
            if (actual != header.bits) {
                std::cerr << name << " at " << header.height << ": " << actual << " != "
                          << header.bits << '\n';
                return 1;
            }
            ++checked;
        }
        ancestry.push_back(header);
    }
    if (!std::cin.eof() || scenarios != expected_scenarios ||
        ancestry.size() != tip_height + 1 || checked != expected_scenarios * (tip_height - 1))
        return 2;
    std::cout << checked << " production interval results matched\n";
}
