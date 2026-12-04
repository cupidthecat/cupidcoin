// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "chain_metadata_tree.hpp"
#include "cupid/crypto.hpp"
#include <algorithm>
#include <limits>

namespace cupid::detail::metadata_tree {
namespace {
[[noreturn]] void corrupt(const char* message) { throw CoinViewError(message); }
template<std::size_t N>
std::array<Byte, N> fixed(std::span<const Byte> bytes) {
    if (bytes.size() != N) corrupt("invalid metadata node field");
    std::array<Byte, N> result{};
    std::copy(bytes.begin(), bytes.end(), result.begin());
    return result;
}
template<class Array>
void append(Bytes& bytes, const Array& field) { bytes.insert(bytes.end(), field.begin(), field.end()); }
} // namespace

std::array<Byte, 8> ordinal_bytes(std::uint64_t value) noexcept {
    std::array<Byte, 8> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<Byte>(value >> (56 - 8 * i));
    return bytes;
}
std::uint64_t ordinal_value(std::span<const Byte> bytes) {
    if (bytes.size() != 8) corrupt("invalid metadata collection ordinal");
    std::uint64_t result = 0;
    for (const auto byte : bytes) result = (result << 8) | byte;
    return result;
}
DescriptorBytes encode_descriptor(const TreeDescriptor& value) noexcept {
    DescriptorBytes bytes{};
    bytes[0] = value.kind;
    std::copy(value.root.begin(), value.root.end(), bytes.begin() + 1);
    const auto count = ordinal_bytes(value.leaves);
    std::copy(count.begin(), count.end(), bytes.begin() + 1 + HASH_BYTES);
    std::copy(value.genesis.begin(), value.genesis.end(), bytes.end() - HASH_BYTES);
    return bytes;
}
TreeDescriptor decode_descriptor(std::span<const Byte> bytes) {
    if (bytes.size() != DESCRIPTOR_BYTES ||
        (bytes[0] != LEAF && bytes[0] != static_cast<Byte>(OrderedMetadata::arrival) &&
         bytes[0] != static_cast<Byte>(OrderedMetadata::active)))
        corrupt("invalid metadata collection descriptor");
    TreeDescriptor value;
    value.kind = bytes[0];
    std::copy_n(bytes.begin() + 1, HASH_BYTES, value.root.begin());
    value.leaves = ordinal_value(bytes.subspan(1 + HASH_BYTES, 8));
    std::copy_n(bytes.end() - HASH_BYTES, HASH_BYTES, value.genesis.begin());
    if (is_zero(value.root) != (value.leaves == 0) ||
        (value.kind == static_cast<Byte>(OrderedMetadata::active) && value.leaves == 0) ||
        (value.kind != static_cast<Byte>(OrderedMetadata::active) && !is_zero(value.genesis)))
        corrupt("metadata collection root and cardinality disagree");
    return value;
}

bool bit(const Hash& key, std::size_t position) noexcept {
    return (key[position / 8] & (0x80U >> (position % 8))) != 0;
}
std::size_t common(const Hash& left, const Hash& right, std::size_t limit) noexcept {
    std::size_t position = 0;
    while (position + 8 <= limit && left[position / 8] == right[position / 8]) position += 8;
    while (position < limit && bit(left, position) == bit(right, position)) ++position;
    return position;
}
Hash prefix(Hash key, std::size_t length) noexcept {
    if (length == KEY_BITS) return key;
    const auto byte = length / 8;
    key[byte] = static_cast<Byte>(key[byte] & (0xffU << (8 - length % 8)));
    std::fill(key.begin() + static_cast<std::ptrdiff_t>(byte + 1), key.end(), Byte{0});
    return key;
}
Bound child_bound(const Node& parent, bool right) noexcept {
    auto key = parent.key;
    if (right) key[parent.length / 8] |= static_cast<Byte>(0x80U >> (parent.length % 8));
    return {key, parent.length + 1};
}
Hash ordered_key(OrderedMetadata domain, std::uint64_t ordinal) {
    if (domain != OrderedMetadata::arrival && domain != OrderedMetadata::active)
        corrupt("invalid ordered metadata domain");
    Hash key{};
    key[0] = static_cast<Byte>(domain);
    for (std::size_t i = 0; i < 8; ++i)
        key[i + 1] = static_cast<Byte>(ordinal >> (56 - 8 * i));
    return key;
}
Bytes encode_ordered(OrderedMetadata domain, std::uint64_t ordinal, const Hash& id) {
    const auto key = ordered_key(domain, ordinal);
    Bytes bytes(key.begin(), key.begin() + 9);
    append(bytes, id);
    return bytes;
}
Bytes encode_leaf(const AnchoredIndexRecord& entry) {
    if (block_id(entry.header) != entry.id || entry.header.height == 0)
        corrupt("invalid metadata leaf identity");
    Bytes bytes{LEAF};
    bytes.reserve(LEAF_BYTES);
    append(bytes, entry.id);
    append(bytes, encode_header(entry.header));
    append(bytes, entry.body_hash);
    append(bytes, entry.work);
    append(bytes, entry.undo_hash);
    const auto items = static_cast<std::uint64_t>(entry.undo_items);
    for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<Byte>(items >> (8 * i)));
    return bytes;
}
Node decode_node(const Hash& id, std::span<const Byte> bytes, const Bound& bound) {
    if (bytes.empty() || tagged_hash(NODE_TAG, bytes) != id)
        corrupt("metadata node content hash mismatch");
    Node node;
    node.kind = bytes.front();
    if (bytes.front() == LEAF && bytes.size() == LEAF_BYTES) {
        node.key = fixed<HASH_BYTES>(bytes.subspan(1, HASH_BYTES));
        bytes = bytes.subspan(1 + HASH_BYTES);
        const auto header_bytes = bytes.first(BLOCK_HEADER_BYTES);
        const auto header = decode_header(header_bytes);
        bytes = bytes.subspan(BLOCK_HEADER_BYTES);
        const auto body = fixed<HASH_BYTES>(bytes.first(HASH_BYTES));
        const auto work = fixed<Work{}.size()>(bytes.subspan(HASH_BYTES, Work{}.size()));
        const auto undo = fixed<HASH_BYTES>(bytes.subspan(HASH_BYTES + Work{}.size(), HASH_BYTES));
        std::uint64_t items = 0;
        for (std::size_t i = 0; i < 8; ++i) items |= std::uint64_t{bytes[bytes.size() - 8 + i]} << (8 * i);
        // The strict fixed-width decoder consumes the canonical header bytes.
        // Hash those bytes directly so collection never allocates an encoding.
        if (tagged_hash("CupidCoin/block/v1", header_bytes) != node.key || header.height == 0 ||
            items > std::numeric_limits<std::size_t>::max())
            corrupt("invalid authenticated metadata leaf");
        node.record = AnchoredIndexRecord{node.key, header, body, work, undo, static_cast<std::size_t>(items)};
    } else if ((node.kind == static_cast<Byte>(OrderedMetadata::arrival) ||
                node.kind == static_cast<Byte>(OrderedMetadata::active)) && bytes.size() == ORDERED_BYTES) {
        for (std::size_t i = 0; i < 8; ++i) node.ordinal = (node.ordinal << 8) | bytes[i + 1];
        node.key = ordered_key(static_cast<OrderedMetadata>(node.kind), node.ordinal);
        node.binding = fixed<HASH_BYTES>(bytes.last(HASH_BYTES));
    } else if (bytes.front() == BRANCH && bytes.size() == BRANCH_BYTES) {
        node.length = static_cast<std::size_t>(bytes[1]) | (static_cast<std::size_t>(bytes[2]) << 8);
        node.key = fixed<HASH_BYTES>(bytes.subspan(3, HASH_BYTES));
        node.left = fixed<HASH_BYTES>(bytes.subspan(3 + HASH_BYTES, HASH_BYTES));
        node.right = fixed<HASH_BYTES>(bytes.last(HASH_BYTES));
        if (node.length >= KEY_BITS || prefix(node.key, node.length) != node.key ||
            is_zero(node.left) || is_zero(node.right) || node.left == node.right)
            corrupt("invalid authenticated metadata branch");
    } else corrupt("invalid metadata node encoding");
    if (node.length < bound.length || common(node.key, bound.key, bound.length) != bound.length)
        corrupt("metadata node violates authenticated prefix");
    return node;
}

Cursor::Cursor(NodeSource& source, const TreeDescriptor& descriptor, WalkBuffers& buffers)
    : source_(source), descriptor_(decode_descriptor(encode_descriptor(descriptor))), buffers_(buffers) {
    if (!is_zero(descriptor_.root)) buffers_.stack[pending_++] = {descriptor_.root, {}};
}
bool Cursor::read_next() {
    if (pending_ == 0) {
        if (leaves_ != descriptor_.leaves ||
            (leaves_ != 0 && (leaves_ > std::numeric_limits<std::uint64_t>::max() / 2 + 1 ||
                             nodes_ != (leaves_ - 1) * 2 + 1)) ||
            (leaves_ == 0 && nodes_ != 0))
            corrupt("metadata collection tree is incomplete");
        size_ = 0;
        return false;
    }
    current_ = buffers_.stack[--pending_];
    size_ = source_.read_node(current_.root, buffers_.node);
    if (size_ > buffers_.node.size()) corrupt("metadata source exceeds fixed node buffer");
    value_ = decode_node(current_.root, bytes(), current_.bound);
    if (nodes_ == std::numeric_limits<std::uint64_t>::max())
        corrupt("metadata collection node count overflows");
    ++nodes_;
    return true;
}
void Cursor::finish_current() {
    if (value_.leaf()) {
        if (value_.kind != descriptor_.kind || leaves_ >= descriptor_.leaves)
            corrupt("metadata collection leaf domain or count differs");
        if (descriptor_.kind == LEAF) {
            if (!value_.record) corrupt("metadata collection entry is missing");
        } else if (!value_.binding || value_.ordinal != leaves_ ||
                   (descriptor_.kind == static_cast<Byte>(OrderedMetadata::active) && leaves_ == 0 &&
                    *value_.binding != descriptor_.genesis)) {
            corrupt("metadata collection ordinal or genesis differs");
        }
        ++leaves_;
    } else {
        if (pending_ + 2 > buffers_.stack.size())
            corrupt("metadata collection traversal exceeds key width");
        buffers_.stack[pending_++] = {value_.right, child_bound(value_, true)};
        buffers_.stack[pending_++] = {value_.left, child_bound(value_, false)};
    }
}
bool Cursor::next() {
    if (!read_next()) return false;
    finish_current();
    return true;
}
} // namespace cupid::detail::metadata_tree
