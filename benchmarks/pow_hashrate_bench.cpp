// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"

#include <charconv>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <string_view>

int main(int argc, char** argv) {
    using namespace cupid;
    try {
        std::uint64_t attempts = 4'000'000;
        if (argc > 2) throw Error("usage: pow_hashrate_bench [ATTEMPTS]");
        if (argc == 2) {
            const std::string_view input(argv[1]);
            const auto end = input.data() + input.size();
            const auto parsed = std::from_chars(input.data(), end, attempts);
            if (parsed.ec != std::errc{} || parsed.ptr != end || attempts == 0 || attempts > 1'000'000'000)
                throw Error("ATTEMPTS must be in 1..1000000000");
        }

        BlockHeader header;
        // A synthetic non-genesis header with no parent block and an all-zero
        // timestamp. The target is 1 so each sample normally exhausts its range.
        header.previous.fill(0xa5);
        header.merkle.fill(0x5a);
        header.height = 1;
        header.bits = 0x01010000U;
        const ConsensusParams params;
        using Clock = std::chrono::steady_clock;
        const auto start = Clock::now();
        const bool found = search_header(header, params, attempts);
        const auto seconds = std::chrono::duration<double>(Clock::now() - start).count();
        if (found || header.nonce != attempts || seconds <= 0)
            throw Error("synthetic nonce search did not exhaust the requested range");

        std::cout << "{\"attempts\":" << attempts
                  << ",\"seconds\":" << seconds
                  << ",\"hashes_per_second\":" << static_cast<double>(attempts) / seconds << "}\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
