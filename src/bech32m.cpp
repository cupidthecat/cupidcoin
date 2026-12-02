// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "bech32m.hpp"
#include <array>

namespace cupid::bech32m {
namespace {
constexpr std::string_view ALPHABET = "qpzry9x8gf2tvdw0s3jn54khce6mua7l";
constexpr std::uint32_t RESIDUE = 0x2bc830a3;
constexpr std::size_t LIMIT = 90, CHECKSUM_WORDS = 6;
constexpr std::size_t OWNER_WORDS = (Hash{}.size() * 8 + 4) / 5;
constexpr Byte OWNER_TYPE = 1; // One ML-DSA-65 key with a SHA3-384 commitment.

std::uint32_t step(std::uint32_t state, unsigned word) {
    constexpr std::array<std::uint32_t, 5> generators{
        0x3b6a57b2, 0x26508e6d, 0x1ea119fa, 0x3d4233dd, 0x2a1462b3};
    const auto top = state >> 25;
    state = ((state & 0x1ffffffU) << 5) ^ word;
    for (unsigned i = 0; i < generators.size(); ++i)
        if ((top & (1U << i)) != 0) state ^= generators[i];
    return state;
}

std::uint32_t prefix_state(std::string_view prefix) {
    std::uint32_t state = 1;
    for (char c : prefix) state = step(state, static_cast<unsigned char>(c) >> 5);
    state = step(state, 0);
    for (char c : prefix) state = step(state, static_cast<unsigned char>(c) & 31U);
    return state;
}
} // namespace

std::string encode(std::string_view prefix, std::span<const Byte> words) {
    if (prefix.empty() || prefix.size() > LIMIT - CHECKSUM_WORDS - 1 ||
        words.size() > LIMIT - CHECKSUM_WORDS - 1 - prefix.size())
        throw Error("invalid Bech32m address length");
    for (char c : prefix)
        if (c < 33 || c > 126 || (c >= 'A' && c <= 'Z')) throw Error("invalid Bech32m prefix");
    std::string result(prefix);
    result += '1';
    auto state = prefix_state(prefix);
    for (Byte word : words) {
        if (word >= ALPHABET.size()) throw Error("invalid Bech32m data word");
        result += ALPHABET[word];
        state = step(state, word);
    }
    for (unsigned i = 0; i < CHECKSUM_WORDS; ++i) state = step(state, 0);
    state ^= RESIDUE;
    for (unsigned i = 0; i < CHECKSUM_WORDS; ++i)
        result += ALPHABET[(state >> (5 * (5 - i))) & 31U];
    return result;
}

Decoded decode(std::string_view text) {
    if (text.size() < 8 || text.size() > LIMIT) throw Error("invalid Bech32m address length");
    std::string normalized(text);
    bool lower = false, upper = false;
    for (char& c : normalized) {
        if (c < 33 || c > 126) throw Error("invalid Bech32m character");
        if (c >= 'a' && c <= 'z') lower = true;
        if (c >= 'A' && c <= 'Z') {
            upper = true;
            c = static_cast<char>(c + ('a' - 'A'));
        }
    }
    if (lower && upper) throw Error("mixed-case Bech32m address");
    const auto split = normalized.rfind('1');
    if (split == std::string::npos || split == 0 || normalized.size() - split - 1 < CHECKSUM_WORDS)
        throw Error("invalid Bech32m separator");
    Decoded result{normalized.substr(0, split), {}};
    auto state = prefix_state(result.prefix);
    for (std::size_t i = split + 1; i < normalized.size(); ++i) {
        const auto word = ALPHABET.find(normalized[i]);
        if (word == std::string_view::npos) throw Error("invalid Bech32m data character");
        state = step(state, static_cast<unsigned>(word));
        if (i < normalized.size() - CHECKSUM_WORDS) result.words.push_back(static_cast<Byte>(word));
    }
    if (state != RESIDUE) throw Error("Bech32m checksum mismatch");
    return result;
}

std::string owner_address(std::string_view prefix, const Hash& owner) {
    if (is_zero(owner)) throw Error("zero public-key commitment has no address");
    std::array<Byte, 1 + OWNER_WORDS> words{OWNER_TYPE};
    // Both streams run from the most significant bit of their first symbol.
    for (std::size_t bit = 0; bit < owner.size() * 8; ++bit) {
        const auto value = (static_cast<unsigned>(owner[bit / 8]) >> (7 - bit % 8)) & 1U;
        words[1 + bit / 5] |= static_cast<Byte>(value << (4 - bit % 5));
    }
    return encode(prefix, words);
}

Hash parse_owner(std::string_view expected_prefix, std::string_view value) {
    const auto decoded = decode(value);
    if (decoded.prefix != expected_prefix) throw Error("wrong payment address network");
    if (decoded.words.size() != 1 + OWNER_WORDS || decoded.words.front() != OWNER_TYPE)
        throw Error("unsupported payment address type or length");
    static_assert(Hash{}.size() * 8 + 1 == OWNER_WORDS * 5);
    if ((decoded.words.back() & 1U) != 0) throw Error("noncanonical payment address padding");
    Hash owner{};
    for (std::size_t bit = 0; bit < owner.size() * 8; ++bit) {
        const auto value_bit = (static_cast<unsigned>(decoded.words[1 + bit / 5]) >> (4 - bit % 5)) & 1U;
        owner[bit / 8] |= static_cast<Byte>(value_bit << (7 - bit % 8));
    }
    if (is_zero(owner)) throw Error("zero public-key commitment has no address");
    return owner;
}
} // namespace cupid::bech32m
