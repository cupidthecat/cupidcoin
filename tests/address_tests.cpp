// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "bech32m.hpp"
#include "cupid/codec.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace cupid;
namespace {
void require(bool ok, const char* message) {
    if (!ok) throw Error(message);
}

template<class F> void rejects(F action) {
    try { action(); } catch (const Error&) { return; }
    throw std::runtime_error("accepted an invalid payment address or encoding");
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c; }
char upper(char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }

void walking_bits(std::string_view digest) {
    Bytes encoded;
    for (std::size_t i = 0; i < Hash{}.size() * 8; ++i) {
        Hash owner{};
        owner[owner.size() - 1 - i / 8] = static_cast<Byte>(1U << (i % 8));
        const auto text = address(owner, REGTEST_NETWORK, AddressFormat::bech32m);
        require(parse_address(text) == owner, "one-bit commitment decoded incorrectly");
        encoded.insert(encoded.end(), text.begin(), text.end());
        encoded.push_back('\n');
    }
    require(hex(tagged_hash("CupidCoin/address-vector/v1", encoded)) == digest,
            "one-bit commitments differ from reference encodings");
}

void vectors(const char* path) {
    std::ifstream file(path);
    require(file.is_open(), "address fixture unavailable");
    std::string line;
    std::size_t count = 0;
    while (std::getline(file, line)) {
        std::istringstream row(line);
        std::string kind, value, extra;
        require(static_cast<bool>(row >> kind >> value), "incomplete fixture");
        if (kind == "generic" || kind == "reject-generic") {
            const auto bytes = unhex(value);
            std::string text(bytes.begin(), bytes.end());
            if (kind == "reject-generic") {
                rejects([&] { bech32m::decode(text); });
            } else {
                const auto result = bech32m::decode(text);
                std::ranges::transform(text, text.begin(), lower);
                require(bech32m::encode(result.prefix, result.words) == text, "generic vector failed");
            }
        } else if (kind == "owner") {
            require(static_cast<bool>(row >> extra), "missing owner encoding");
            const auto owner = hash_from_hex(value);
            require(address(owner, REGTEST_NETWORK, AddressFormat::bech32m) == extra &&
                    parse_address(extra, REGTEST_NETWORK) == owner, "owner vector failed");
            std::ranges::transform(extra, extra.begin(), upper);
            require(parse_address(extra) == owner, "uppercase owner vector failed");
        } else if (kind == "reject-owner") {
            rejects([&] { parse_address(value); });
        } else if (kind == "walking-bits") {
            walking_bits(value);
        } else {
            throw Error("unrecognized address fixture");
        }
        require(!(row >> extra), "trailing fixture fields");
        ++count;
    }
    require(file.eof() && count == 70, "address fixture incomplete");
}

void mutations() {
    Hash owner{};
    owner.fill(0xa5);
    const auto text = address(owner, REGTEST_NETWORK, AddressFormat::bech32m);
    require(text.size() == 89 && text.starts_with("cprt1"), "regtest address layout");
    for (std::size_t i = 0; i < text.size(); ++i) {
        rejects([&] { parse_address(text.substr(0, i)); });
        auto damaged = text;
        damaged[i] = '\0';
        rejects([&] { parse_address(damaged); });
        for (char c : std::string_view("qpzry9x8gf2tvdw0s3jn54khce6mua7l")) {
            if (c == text[i]) continue;
            damaged[i] = c;
            rejects([&] { parse_address(damaged); });
        }
    }
    auto mixed = text;
    mixed[0] = 'C';
    rejects([&] { parse_address(mixed); });
    rejects([&] { parse_address(text + "q"); });
    rejects([&] { parse_address(text, REGTEST_NETWORK + 1); });
    rejects([&] { parse_address(address(owner), REGTEST_NETWORK + 1); });
    rejects([&] { address(owner, REGTEST_NETWORK + 1, AddressFormat::bech32m); });
    rejects([&] { address(owner, REGTEST_NETWORK + 1, AddressFormat::legacy); });
    rejects([&] { address(Hash{}, REGTEST_NETWORK, AddressFormat::bech32m); });
    const auto private_address = address(owner, PRIVATE_TEST_NETWORK, AddressFormat::bech32m);
    require(private_address.size() == 89 && private_address.starts_with("cpvt1") &&
            parse_address(private_address, PRIVATE_TEST_NETWORK) == owner,
            "private-test address layout and round trip");
    rejects([&] { parse_address(private_address); });
    rejects([&] { parse_address(text, PRIVATE_TEST_NETWORK); });
    rejects([&] { parse_address(address(owner), PRIVATE_TEST_NETWORK); });
    rejects([&] { address(owner, PRIVATE_TEST_NETWORK, AddressFormat::legacy); });
    rejects([] { bech32m::encode("lab", Bytes{32}); });
    rejects([] { bech32m::encode("", {}); });
    rejects([] { bech32m::encode("LAB", {}); });
    rejects([] { bech32m::encode(std::string(84, 'x'), {}); });
}
} // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: address_tests FIXTURE");
        vectors(argv[1]);
        mutations();
        std::cout << "address vectors and mutation checks passed\n";
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
