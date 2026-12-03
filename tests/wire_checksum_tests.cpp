// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/network_wire.hpp"

#include <cstdlib>
#include <iostream>
#include <new>

namespace {
// A full frame is allocated before this guard is armed. Reject any attempt
// to allocate a second, payload-sized C++ buffer while hashing it.
bool guard_large_allocations = false;

struct AllocationGuard {
    AllocationGuard() { guard_large_allocations = true; }
    ~AllocationGuard() { guard_large_allocations = false; }
};
}

void* operator new(std::size_t size) {
    if (guard_large_allocations && size >= cupid::MAX_BLOCK_BYTES) throw std::bad_alloc();
    if (auto* result = std::malloc(size ? size : 1)) return result;
    throw std::bad_alloc();
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {
using namespace cupid;

void check(bool condition, const char* message) {
    if (!condition) throw Error(message);
}

template<class Action> void rejects(Action action, const char* message) {
    try { action(); }
    catch (const Error&) { return; }
    throw Error(message);
}

wire::MessageHeader check_vector(Byte type, std::span<const Byte> payload, std::string_view expected) {
    wire::EncodedHeader encoded;
    wire::MessageHeader decoded;
    {
        AllocationGuard guard;
        encoded = wire::encode_frame_header(REGTEST_NETWORK, type, payload);
        decoded = wire::decode_frame_header(encoded, {type});
        wire::check_frame_payload(REGTEST_NETWORK, decoded, payload);
    }
    check(hex(decoded.digest) == expected, "wire checksum differs from independent vector");
    check(decoded.payload_size == payload.size() && decoded.type == type, "frame header changed");
    return decoded;
}
}

int main() {
    try {
        using namespace cupid;
        // Python hashlib.sha3_384 of the existing length-prefixed tag,
        // little-endian network, type byte and payload; first 16 digest bytes.
        check_vector(wire::DONE, {}, "dc2c17a9b6bc3900ecddd2485685d408");
        Bytes tx(41);
        for (std::size_t i = 0; i < tx.size(); ++i) tx[i] = static_cast<Byte>(i);
        check_vector(wire::TX, tx, "98e6c49edb3c2755c10b93a18bf3d3ac");
        Bytes block(MAX_BLOCK_BYTES);
        for (std::size_t i = 0; i < block.size(); ++i) block[i] = static_cast<Byte>(i % 251);
        const auto header = check_vector(wire::BLOCK, block, "b9ea13bca2fef73297303897ef1317c9");
        rejects([&] { wire::check_frame_payload(REGTEST_NETWORK ^ 1, header, block); },
                "checksum accepted the wrong network");
        block.back() ^= 1;
        rejects([&] { wire::check_frame_payload(REGTEST_NETWORK, header, block); },
                "checksum accepted a changed payload");
        std::cout << "three independent wire vectors, maximum-frame allocation guard and rejection checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "wire checksum test failure: " << error.what() << '\n';
        return 1;
    }
}
