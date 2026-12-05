// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "restart_cache_descriptor.hpp"
#include "cupid/crypto.hpp"
#include <algorithm>
#include <limits>

namespace cupid::detail {
namespace {
constexpr std::array<Byte, 8> MAGIC{'C','P','R','C','D','S','0','1'};
constexpr std::uint32_t FORMAT = 1, RULES = 1, HASH_DOMAIN = 1, SCHEMA = 3;
constexpr std::string_view DESCRIPTOR_TAG = "CupidCoin/restart-cache-descriptor/v1";

template<class T>
void put_integer(std::span<Byte> output, std::size_t offset, T value) noexcept {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        output[offset + i] = static_cast<Byte>(value >> (8 * i));
}
template<class T>
T integer(std::span<const Byte> input, std::size_t offset) noexcept {
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= static_cast<T>(input[offset + i]) << (8 * i);
    return value;
}
template<std::size_t N>
void put_bytes(std::span<Byte> output, std::size_t offset, const std::array<Byte, N>& value) noexcept {
    std::copy(value.begin(), value.end(), output.begin() + static_cast<std::ptrdiff_t>(offset));
}
template<std::size_t N>
std::array<Byte, N> field(std::span<const Byte> input, std::size_t offset) noexcept {
    std::array<Byte, N> value{};
    std::copy_n(input.begin() + static_cast<std::ptrdiff_t>(offset), N, value.begin());
    return value;
}
std::array<Byte, 8> ordinal(std::uint64_t value) noexcept {
    std::array<Byte, 8> bytes{};
    put_integer(bytes, 0, value);
    return bytes;
}
void validate(const RestartCacheDescriptor& descriptor) {
    const auto& binding = descriptor.metadata;
    constexpr auto sqlite_count_max = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (!supported_test_network(binding.network) ||
        binding.height > binding.arrivals ||
        binding.arrivals > sqlite_count_max || binding.coins > sqlite_count_max ||
        binding.transaction_ids > sqlite_count_max ||
        binding.arrivals > std::numeric_limits<std::size_t>::max() ||
        binding.coins > std::numeric_limits<std::size_t>::max() ||
        binding.transaction_ids > std::numeric_limits<std::size_t>::max() ||
        binding.transaction_ids < binding.height ||
        ((binding.height == 0) != (binding.arrivals == 0)) ||
        descriptor.owner_coins != binding.coins)
        throw Error("restart cache descriptor network or counts are invalid");
    if (is_zero(binding.parameters) || is_zero(binding.genesis) || is_zero(binding.anchor) ||
        is_zero(binding.tip) || is_zero(binding.active) || is_zero(descriptor.root_map) ||
        binding.work == Work{} ||
        (is_zero(binding.entries) != (binding.arrivals == 0)) ||
        (is_zero(binding.arrival_root) != (binding.arrivals == 0)) ||
        (is_zero(binding.selected_root) != (binding.coins == 0 && binding.transaction_ids == 0)) ||
        (is_zero(descriptor.owner_root) != (descriptor.owner_coins == 0)) ||
        ((binding.height == 0) != (binding.tip == binding.genesis)) ||
        (binding.height == 0 && (binding.coins != 0 || binding.transaction_ids != 0)))
        throw Error("restart cache descriptor roots or selected binding are invalid");
}
} // namespace

RestartRootMapCommitment::RestartRootMapCommitment(const Hash& genesis) : genesis_(genesis) {
    if (is_zero(genesis)) throw Error("restart root map genesis is empty");
    const Hash empty_root{};
    digest_ = tagged_hash_parts("CupidCoin/restart-root-map/start/v1", {genesis, empty_root});
}
void RestartRootMapCommitment::add(const Hash& id, const Hash& root) {
    if (is_zero(id) || id == genesis_ || count_ == std::numeric_limits<std::uint64_t>::max())
        throw Error("restart root map record is invalid");
    const auto position = ordinal(count_);
    digest_ = tagged_hash_parts("CupidCoin/restart-root-map/record/v1", {digest_, position, id, root});
    ++count_;
}
Hash RestartRootMapCommitment::finish(std::uint64_t arrivals) const {
    if (arrivals != count_) throw Error("restart root map count differs from accepted arrivals");
    const auto count = ordinal(count_);
    return tagged_hash_parts("CupidCoin/restart-root-map/end/v1", {digest_, count});
}

RestartCacheDescriptorBytes encode_restart_cache_descriptor(const RestartCacheDescriptor& descriptor) {
    validate(descriptor);
    RestartCacheDescriptorBytes bytes{};
    const auto& binding = descriptor.metadata;
    put_bytes(bytes, 0, MAGIC);
    put_integer<std::uint32_t>(bytes, 8, FORMAT);
    put_integer<std::uint32_t>(bytes, 12, RESTART_CACHE_DESCRIPTOR_BYTES);
    put_integer<std::uint32_t>(bytes, 16, RULES);
    put_integer<std::uint32_t>(bytes, 20, SCHEMA);
    put_integer<std::uint32_t>(bytes, 24, binding.network);
    put_integer<std::uint32_t>(bytes, 28, HASH_DOMAIN);
    put_bytes(bytes, 32, binding.parameters);
    put_bytes(bytes, 80, binding.genesis);
    put_integer(bytes, 128, binding.arrivals);
    put_bytes(bytes, 136, binding.anchor);
    put_bytes(bytes, 184, descriptor.root_map);
    put_bytes(bytes, 232, binding.tip);
    put_integer(bytes, 280, binding.height);
    put_bytes(bytes, 288, binding.work);
    put_bytes(bytes, 352, binding.selected_root);
    put_integer(bytes, 400, binding.coins);
    put_integer(bytes, 408, binding.transaction_ids);
    put_bytes(bytes, 416, binding.entries);
    put_integer(bytes, 464, binding.arrivals);
    put_bytes(bytes, 472, binding.arrival_root);
    put_integer(bytes, 520, binding.arrivals);
    put_bytes(bytes, 528, binding.active);
    put_integer(bytes, 576, binding.height + 1);
    put_bytes(bytes, 584, descriptor.owner_root);
    put_integer(bytes, 632, descriptor.owner_coins);
    return bytes;
}

RestartCacheDescriptor decode_restart_cache_descriptor(std::span<const Byte> bytes) {
    if (bytes.size() != RESTART_CACHE_DESCRIPTOR_BYTES || !std::ranges::equal(bytes.first(8), MAGIC) ||
        integer<std::uint32_t>(bytes, 8) != FORMAT ||
        integer<std::uint32_t>(bytes, 12) != RESTART_CACHE_DESCRIPTOR_BYTES ||
        integer<std::uint32_t>(bytes, 16) != RULES || integer<std::uint32_t>(bytes, 20) != SCHEMA ||
        integer<std::uint32_t>(bytes, 28) != HASH_DOMAIN)
        throw Error("restart cache descriptor magic, version, length or schema differs");
    RestartCacheDescriptor result;
    auto& binding = result.metadata;
    binding.network = integer<std::uint32_t>(bytes, 24);
    binding.parameters = field<48>(bytes, 32);
    binding.genesis = field<48>(bytes, 80);
    binding.arrivals = integer<std::uint64_t>(bytes, 128);
    binding.anchor = field<48>(bytes, 136);
    result.root_map = field<48>(bytes, 184);
    binding.tip = field<48>(bytes, 232);
    binding.height = integer<std::uint64_t>(bytes, 280);
    binding.work = field<64>(bytes, 288);
    binding.selected_root = field<48>(bytes, 352);
    binding.coins = integer<std::uint64_t>(bytes, 400);
    binding.transaction_ids = integer<std::uint64_t>(bytes, 408);
    binding.entries = field<48>(bytes, 416);
    binding.arrival_root = field<48>(bytes, 472);
    binding.active = field<48>(bytes, 528);
    result.owner_root = field<48>(bytes, 584);
    result.owner_coins = integer<std::uint64_t>(bytes, 632);
    validate(result);
    if (integer<std::uint64_t>(bytes, 464) != binding.arrivals ||
        integer<std::uint64_t>(bytes, 520) != binding.arrivals ||
        integer<std::uint64_t>(bytes, 576) != binding.height + 1)
        throw Error("restart cache descriptor metadata counts differ");
    return result;
}

Hash restart_cache_descriptor_digest(std::span<const Byte> bytes) {
    (void)decode_restart_cache_descriptor(bytes);
    return tagged_hash(DESCRIPTOR_TAG, bytes);
}
RestartCacheDescriptor verify_restart_cache_descriptor(std::span<const Byte> bytes, const Hash& retained_digest) {
    const auto descriptor = decode_restart_cache_descriptor(bytes);
    if (is_zero(retained_digest) || tagged_hash(DESCRIPTOR_TAG, bytes) != retained_digest)
        throw Error("restart cache descriptor differs from the retained digest");
    return descriptor;
}
} // namespace cupid::detail
