// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"
#include <chrono>
#include <iostream>
#include <string_view>
#ifdef CUPID_TEST_BN_NEW
#include <openssl/bn.h>
namespace {
bool refuse_big_integer = false;
std::size_t big_integer_calls = 0;
}
extern "C" BIGNUM* __real_BN_new();
extern "C" BIGNUM* __wrap_BN_new() {
    ++big_integer_calls;
    return refuse_big_integer ? nullptr : __real_BN_new();
}
#endif

namespace {
void profile() {
    constexpr unsigned samples = 200'000;
    std::cout << "sample,ns_per_target,BN_new_calls,checksum\n";
    for (unsigned run = 0; run < 7; ++run) {
#ifdef CUPID_TEST_BN_NEW
        big_integer_calls = 0;
#endif
        unsigned checksum = 0;
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < samples; ++i) {
            const auto exponent = 30U + i % 16;
            const auto bits = (exponent << 24) | (0x010000U + i % 0x7f000U);
            const auto target = cupid::target_from_bits(bits);
            checksum += target[target.size() - exponent + 1];
        }
        const auto elapsed = std::chrono::steady_clock::now() - start;
        std::cout << run << ',' << std::chrono::duration<double, std::nano>(elapsed).count() / samples << ',';
#ifdef CUPID_TEST_BN_NEW
        std::cout << big_integer_calls;
#endif
        std::cout << ',' << checksum << '\n';
    }
}
}

int main(int argc, char** argv) {
    using namespace cupid;
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--profile") {
            profile();
            return 0;
        }
        if (argc != 1) throw Error("expected vectors on standard input or --profile");
        std::uint32_t bits;
        std::string target, work;
        std::size_t accepted = 0, rejected = 0;
        while (std::cin >> std::hex >> bits) {
            if (!(std::cin >> target >> work)) throw Error("incomplete target vector");
            if (target == "-") {
                try { (void)target_from_bits(bits); }
                catch (const Error&) { ++rejected; continue; }
                throw Error("accepted invalid compact target " + std::to_string(bits));
            }
            const auto actual = target_from_bits(bits);
            if (hex(actual) != target || bits_from_target(actual) != bits || hex(block_work(bits)) != work)
                throw Error("compact target or work mismatch for " + std::to_string(bits));
            ++accepted;
        }
        if (!std::cin.eof() || accepted == 0 || rejected == 0) throw Error("incomplete compact target suite");
        std::cout << "compact targets: " << accepted << " target/work pairs, " << rejected << " rejected\n";
#ifdef CUPID_TEST_BN_NEW
        ConsensusParams params;
        auto header = genesis_block(params).header;
        if (!valid_proof(header, params)) throw Error("invalid control header");
        refuse_big_integer = true;
        if (!valid_proof(header, params)) throw Error("compact proof check depends on BN_new");
        header.bits = 0x31010000U;
        if (valid_proof(header, params)) throw Error("accepted overflowing proof target");
        refuse_big_integer = false;
#endif
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
