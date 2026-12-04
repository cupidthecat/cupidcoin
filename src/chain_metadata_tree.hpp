// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chain.hpp"
#include <array>
#include <span>
#include <string_view>

namespace cupid::detail {

enum class OrderedMetadata : Byte { arrival = 2, active = 3 };

namespace metadata_tree {

inline constexpr std::size_t HASH_BYTES = Hash{}.size(), KEY_BITS = HASH_BYTES * 8;
inline constexpr std::size_t LEAF_BYTES = 1 + HASH_BYTES + BLOCK_HEADER_BYTES + HASH_BYTES +
                                        Work{}.size() + HASH_BYTES + 8;
inline constexpr std::size_t BRANCH_BYTES = 3 + 3 * HASH_BYTES;
inline constexpr std::size_t ORDERED_BYTES = 1 + 8 + HASH_BYTES;
inline constexpr std::size_t DESCRIPTOR_BYTES = 1 + HASH_BYTES + 8 + HASH_BYTES;
inline constexpr std::string_view NODE_TAG = "CupidCoin/entry-index-node/v1";
inline constexpr Byte LEAF = 0, BRANCH = 1;

struct TreeDescriptor {
    Byte kind = LEAF;
    Hash root{};
    std::uint64_t leaves = 0;
    Hash genesis{};
};
using DescriptorBytes = std::array<Byte, DESCRIPTOR_BYTES>;
std::array<Byte, 8> ordinal_bytes(std::uint64_t value) noexcept;
std::uint64_t ordinal_value(std::span<const Byte> bytes);
DescriptorBytes encode_descriptor(const TreeDescriptor& value) noexcept;
TreeDescriptor decode_descriptor(std::span<const Byte> bytes);

struct Bound {
    Hash key{};
    std::size_t length = 0;
};
struct WalkFrame { Hash root{}; Bound bound; };
/** Allocate these fixed buffers before any operation that must survive allocation failure. */
struct WalkBuffers {
    std::array<WalkFrame, KEY_BITS + 1> stack{};
    std::array<Byte, LEAF_BYTES> node{};
};
struct Node {
    Hash key{}, left{}, right{};
    std::size_t length = KEY_BITS;
    Byte kind = BRANCH;
    std::uint64_t ordinal = 0;
    std::optional<AnchoredIndexRecord> record;
    std::optional<Hash> binding;
    bool leaf() const noexcept { return kind != BRANCH; }
};

bool bit(const Hash& key, std::size_t position) noexcept;
std::size_t common(const Hash& left, const Hash& right, std::size_t limit) noexcept;
Hash prefix(Hash key, std::size_t length) noexcept;
Bound child_bound(const Node& parent, bool right) noexcept;
Hash ordered_key(OrderedMetadata domain, std::uint64_t ordinal);
Bytes encode_ordered(OrderedMetadata domain, std::uint64_t ordinal, const Hash& id);
Bytes encode_leaf(const AnchoredIndexRecord& entry);
Node decode_node(const Hash& id, std::span<const Byte> bytes, const Bound& bound);

/** Copy one required node into the supplied fixed buffer. A missing node is an
 * error, including in a disposable import; it never proves tree absence.
 */
class NodeSource {
public:
    virtual ~NodeSource() = default;
    virtual std::size_t read_node(const Hash& id, std::span<Byte> destination) = 0;
};

/** Complete left-first traversal with no hash-based skipping. Each incoming
 * prefix is checked, including when a node is reached more than once. A false
 * next() establishes exhaustion and checks the descriptor's full cardinality.
 * The source and buffers must outlive the cursor. Accessors are valid after a
 * true next(), and the byte span expires at the following next().
 */
class Cursor {
public:
    Cursor(NodeSource& source, const TreeDescriptor& descriptor, WalkBuffers& buffers);
    Cursor(const Cursor&) = delete;
    Cursor& operator=(const Cursor&) = delete;
    bool next();
    const Hash& id() const noexcept { return current_.root; }
    const Node& node() const noexcept { return value_; }
    std::span<const Byte> bytes() const noexcept { return std::span<const Byte>(buffers_.node).first(size_); }
private:
    template<class Visit>
    friend void walk(NodeSource&, const TreeDescriptor&, WalkBuffers&, const Visit&);
    bool read_next();
    void finish_current();
    NodeSource& source_;
    const TreeDescriptor descriptor_;
    WalkBuffers& buffers_;
    std::size_t pending_ = 0, size_ = 0;
    std::uint64_t leaves_ = 0, nodes_ = 0;
    WalkFrame current_;
    Node value_;
};

/** Keep maintenance's established order: authenticate a node, visit it, then
 * check leaf semantics or schedule children. Only full exhaustion proves the
 * descriptor. Consumers that need a checked leaf first should use Cursor.
 */
template<class Visit>
void walk(NodeSource& source, const TreeDescriptor& descriptor, WalkBuffers& buffers, const Visit& visit) {
    Cursor cursor(source, descriptor, buffers);
    while (cursor.read_next()) {
        visit(cursor.id(), cursor.node(), cursor.bytes());
        cursor.finish_current();
    }
}

} // namespace metadata_tree
} // namespace cupid::detail
