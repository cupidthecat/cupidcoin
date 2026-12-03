// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/consensus.hpp"

#include <openssl/bn.h>

#include <algorithm>
#include <limits>
#include <memory>

namespace cupid {
namespace {
using Big = std::unique_ptr<BIGNUM, decltype(&BN_free)>;
using Context = std::unique_ptr<BN_CTX, decltype(&BN_CTX_free)>;

Big big() {
    Big value(BN_new(), BN_free);
    if (!value) throw Error("cannot allocate proof-of-work integer");
    return value;
}

void checked(int result) {
    if (result != 1) throw Error("proof-of-work integer operation failed");
}

Big from_bytes(std::span<const Byte> bytes) {
    auto value = big();
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        !BN_bin2bn(bytes.data(), static_cast<int>(bytes.size()), value.get())) {
        throw Error("cannot decode proof-of-work integer");
    }
    return value;
}

Big from_u64(std::uint64_t value) {
    std::array<Byte, 8> bytes{};
    for (std::size_t i = bytes.size(); i != 0; --i) {
        bytes[i - 1] = static_cast<Byte>(value);
        value >>= 8;
    }
    return from_bytes(bytes);
}

Hash to_target(const BIGNUM* value) {
    Hash result{};
    if (BN_is_negative(value) || BN_is_zero(value) || BN_num_bits(value) > 384 ||
        BN_bn2binpad(value, result.data(), static_cast<int>(result.size())) !=
            static_cast<int>(result.size())) {
        throw Error("target is outside the 384-bit positive range");
    }
    return result;
}

std::uint32_t compact_encoding(const Hash& target) noexcept {
    const auto first = std::find_if(target.begin(), target.end(),
                                    [](Byte byte) { return byte != 0; });
    if (first == target.end()) return 0;
    auto size = static_cast<std::uint32_t>(target.end() - first);
    std::uint32_t word = 0;
    if (size <= 3) {
        for (auto it = first; it != target.end(); ++it) word = (word << 8) | *it;
        word <<= 8 * (3 - size);
    } else {
        word = (static_cast<std::uint32_t>(first[0]) << 16) |
               (static_cast<std::uint32_t>(first[1]) << 8) |
               static_cast<std::uint32_t>(first[2]);
    }
    if ((word & 0x00800000U) != 0) {
        word >>= 8;
        ++size;
    }
    return (size << 24) | word;
}

/** Expand the three magnitude bytes at their signed offsets in the 48-byte
 * target. Bytes below the units position truncate. A nonzero byte above the
 * most significant position overflows. Re-encoding checks canonical padding.
 */
const char* decode_target(std::uint32_t bits, Hash& target) noexcept {
    const auto exponent = static_cast<int>(bits >> 24);
    const auto magnitude = bits & 0x007fffffU;
    if ((bits & 0x00800000U) != 0 || magnitude == 0)
        return "negative or zero compact target";
    const auto width = static_cast<int>(target.size());
    target.fill(0);
    for (int digit = 0; digit < 3; ++digit) {
        const auto byte = static_cast<Byte>(magnitude >> (8 * (2 - digit)));
        const int offset = width - exponent + digit;
        if (offset < 0 && byte != 0) return "target is outside the 384-bit positive range";
        if (offset >= 0 && offset < width) target[static_cast<std::size_t>(offset)] = byte;
    }
    const auto canonical = compact_encoding(target);
    if (canonical == 0) return "target is outside the 384-bit positive range";
    if (canonical != bits) return "noncanonical compact target";
    return nullptr;
}

Hash asert_anchor(const ConsensusParams& params, const Hash& limit) {
    if (params.no_retarget || params.target_spacing == 0 || params.asert->half_life == 0)
        throw Error("invalid ASERT parameters");
    const auto anchor = target_from_bits(params.asert->initial_bits);
    if (anchor > limit) throw Error("ASERT initial target exceeds proof-of-work limit");
    return anchor;
}

std::uint32_t asert_bits(const BlockHeader& parent, const ConsensusParams& params,
                         const Hash& limit) {
    const auto anchor = asert_anchor(params, limit);
    if (parent.height == 0) return params.asert->initial_bits;

    // Height one is the anchor. Its parent's time is the genesis timestamp.
    // The error can exceed signed 128-bit range after scaling to 16 fractional bits.
    Context context(BN_CTX_new(), BN_CTX_free);
    if (!context) throw Error("cannot allocate proof-of-work context");
    const auto height = from_u64(parent.height);
    const auto spacing = from_u64(params.target_spacing);
    const auto genesis_time = from_u64(params.genesis_timestamp);
    const auto half_life = from_u64(params.asert->half_life);
    auto error = from_u64(parent.timestamp);
    auto exponent = big();
    checked(BN_mul(exponent.get(), height.get(), spacing.get(), context.get()));
    checked(BN_sub(error.get(), error.get(), genesis_time.get()));
    checked(BN_sub(error.get(), error.get(), exponent.get()));
    checked(BN_lshift(error.get(), error.get(), 16));
    checked(BN_div(exponent.get(), nullptr, error.get(), half_life.get(), context.get()));

    constexpr std::uint32_t hardest_bits = 0x01010000U;
    constexpr int radix = 65536;
    // Beyond 512 whole bits any positive 384-bit anchor saturates. Convert
    // to native integers only below this bound, where shifts stay small.
    if (BN_num_bits(exponent.get()) > 25)
        return BN_is_negative(exponent.get()) ? hardest_bits : params.pow_limit_bits;
    int fixed_exponent = static_cast<int>(BN_get_word(exponent.get()));
    if (BN_is_negative(exponent.get())) fixed_exponent = -fixed_exponent;
    int whole = fixed_exponent / radix;
    int remainder = fixed_exponent % radix;
    if (remainder < 0) {
        --whole;
        remainder += radix;
    }

    // The aserti3-2d cubic, evaluated with an unsigned 64-bit accumulator.
    const auto fraction = static_cast<std::uint64_t>(remainder);
    const auto polynomial = ((5127 * fraction + 971821376) * fraction + 195766423245049) *
                            fraction + (std::uint64_t{1} << 47);
    const auto factor = static_cast<BN_ULONG>(radix + (polynomial >> 48));
    auto adjusted = from_bytes(anchor);
    checked(BN_mul_word(adjusted.get(), factor));
    const auto shift = whole - 16;
    if (shift < 0) checked(BN_rshift(adjusted.get(), adjusted.get(), -shift));
    else checked(BN_lshift(adjusted.get(), adjusted.get(), shift));
    if (BN_is_zero(adjusted.get())) return hardest_bits;
    if (BN_num_bits(adjusted.get()) > 384) return params.pow_limit_bits;
    const auto target = to_target(adjusted.get());
    return target > limit ? params.pow_limit_bits : bits_from_target(target);
}
} // namespace

std::uint32_t bits_from_target(const Hash& target) {
    const auto bits = compact_encoding(target);
    if (bits == 0) throw Error("zero proof-of-work target");
    return bits;
}

Hash target_from_bits(std::uint32_t bits) {
    Hash result;
    if (const char* error = decode_target(bits, result)) throw Error(error);
    return result;
}

bool valid_proof(const BlockHeader& header, const ConsensusParams& params) {
    Hash target{};
    Hash limit{};
    if (decode_target(header.bits, target) || decode_target(params.pow_limit_bits, limit))
        return false;
    if (target > limit) return false;
    return block_id(header) <= target;
}

Work block_work(std::uint32_t bits) {
    auto target = from_bytes(target_from_bits(bits));
    auto numerator = big();
    auto result = big();
    Context context(BN_CTX_new(), BN_CTX_free);
    if (!context) throw Error("cannot allocate proof-of-work context");
    checked(BN_add_word(target.get(), 1));
    checked(BN_set_bit(numerator.get(), 384));
    checked(BN_div(result.get(), nullptr, numerator.get(), target.get(), context.get()));
    Work encoded{};
    if (BN_bn2binpad(result.get(), encoded.data(), static_cast<int>(encoded.size())) !=
        static_cast<int>(encoded.size())) {
        throw Error("chain work exceeds its representation");
    }
    return encoded;
}

Work add_work(const Work& left, const Work& right) {
    Work result{};
    unsigned carry = 0;
    for (std::size_t i = result.size(); i != 0; --i) {
        const unsigned sum = static_cast<unsigned>(left[i - 1]) +
                             static_cast<unsigned>(right[i - 1]) + carry;
        result[i - 1] = static_cast<Byte>(sum);
        carry = sum >> 8;
    }
    if (carry != 0) throw Error("cumulative chain work overflow");
    return result;
}

std::uint32_t required_bits(const std::vector<BlockHeader>& ancestry,
                            const ConsensusParams& params) {
    const Hash limit_hash = target_from_bits(params.pow_limit_bits);
    if (ancestry.empty()) return params.pow_limit_bits;
    const auto& last = ancestry.back();
    const Hash previous_target = target_from_bits(last.bits);
    if (previous_target > limit_hash) throw Error("ancestor target exceeds proof-of-work limit");
    if (params.asert) {
        if (last.height == std::numeric_limits<std::uint64_t>::max()) throw Error("block height overflow");
        return asert_bits(last, params, limit_hash);
    }
    if (params.no_retarget) return last.bits;
    if (params.retarget_interval < 2 || params.target_spacing == 0) {
        throw Error("invalid difficulty adjustment parameters");
    }
    if (last.height == std::numeric_limits<std::uint64_t>::max()) {
        throw Error("block height overflow");
    }
    if ((last.height + 1) % params.retarget_interval != 0) return last.bits;
    if (params.retarget_interval > ancestry.size()) {
        throw Error("incomplete ancestry at difficulty adjustment");
    }
    const auto& first = ancestry[ancestry.size() -
        static_cast<std::size_t>(params.retarget_interval)];
    if (last.height < params.retarget_interval - 1 ||
        first.height != last.height - (params.retarget_interval - 1)) {
        throw Error("inconsistent ancestry at difficulty adjustment");
    }

    Context context(BN_CTX_new(), BN_CTX_free);
    if (!context) throw Error("cannot allocate proof-of-work context");
    auto spacing = from_u64(params.target_spacing);
    auto interval = from_u64(params.retarget_interval);
    auto expected = big();
    checked(BN_mul(expected.get(), spacing.get(), interval.get(), context.get()));
    auto lower = big();
    auto upper = big();
    checked(BN_rshift(lower.get(), expected.get(), 2));
    if (BN_is_zero(lower.get())) throw Error("difficulty adjustment timespan is too short");
    checked(BN_lshift(upper.get(), expected.get(), 2));
    auto elapsed = from_u64(last.timestamp >= first.timestamp
                               ? last.timestamp - first.timestamp : 0);
    if (BN_cmp(elapsed.get(), lower.get()) < 0) {
        if (!BN_copy(elapsed.get(), lower.get())) throw Error("cannot clamp target timespan");
    } else if (BN_cmp(elapsed.get(), upper.get()) > 0) {
        if (!BN_copy(elapsed.get(), upper.get())) throw Error("cannot clamp target timespan");
    }

    auto target = from_bytes(previous_target);
    auto adjusted = big();
    checked(BN_mul(adjusted.get(), target.get(), elapsed.get(), context.get()));
    checked(BN_div(adjusted.get(), nullptr, adjusted.get(), expected.get(), context.get()));
    // A positive target must remain possible even at the integer lower boundary.
    if (BN_is_zero(adjusted.get())) checked(BN_one(adjusted.get()));
    auto limit = from_bytes(limit_hash);
    if (BN_cmp(adjusted.get(), limit.get()) > 0) {
        if (!BN_copy(adjusted.get(), limit.get())) throw Error("cannot clamp target limit");
    }
    return bits_from_target(to_target(adjusted.get()));
}

std::uint64_t median_time(const std::vector<BlockHeader>& ancestry) {
    if (ancestry.empty()) return 0;
    const auto count = std::min(MEDIAN_TIME_WINDOW, ancestry.size());
    std::vector<std::uint64_t> times;
    times.reserve(count);
    for (std::size_t i = ancestry.size() - count; i < ancestry.size(); ++i) {
        times.push_back(ancestry[i].timestamp);
    }
    std::sort(times.begin(), times.end());
    return times[count / 2];
}

bool search_header(BlockHeader& header, const ConsensusParams& params, std::uint64_t max_attempts) {
    const auto target = target_from_bits(header.bits);
    if (target > target_from_bits(params.pow_limit_bits)) {
        throw Error("mining target exceeds proof-of-work limit");
    }
    for (std::uint64_t attempt = 0; attempt < max_attempts; ++attempt) {
        if (block_id(header) <= target) return true;
        if (header.nonce == std::numeric_limits<std::uint64_t>::max()) {
            throw Error("mining nonce exhausted");
        }
        ++header.nonce;
    }
    return false;
}

void mine_header(BlockHeader& header, const ConsensusParams& params, std::uint64_t max_attempts) {
    if (!search_header(header, params, max_attempts)) throw Error("mining attempt limit reached");
}

Block genesis_block(const ConsensusParams& params) {
    if (params.network == TESTNET_V1_NETWORK && params != testnet_v1_params())
        throw Error("testnet-v1 consensus parameters are fixed");
    if (params.asert) (void)asert_anchor(params, target_from_bits(params.pow_limit_bits));
    Block genesis;
    genesis.header.network = params.network;
    genesis.header.timestamp = params.genesis_timestamp;
    genesis.header.bits = params.pow_limit_bits;
    if (params.network == TESTNET_V1_NETWORK) {
        genesis.header.merkle = testnet_v1_rules_hash();
        genesis.header.nonce = 341;
        static const auto expected = hash_from_hex(
            "000bbe49ac64ac8d2bf7ed1b6bf4738ffd51969c060c2958528e7b5c13f0cec818e4b9561c077147527fe22feb93f3cf");
        if (block_id(genesis.header) != expected || !valid_proof(genesis.header, params))
            throw Error("testnet-v1 genesis commitment or proof changed");
        return genesis;
    }
    genesis.header.merkle = merkle_root(genesis.transactions);
    mine_header(genesis.header, params);
    return genesis;
}
} // namespace cupid
