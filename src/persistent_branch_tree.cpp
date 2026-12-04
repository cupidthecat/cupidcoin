// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "persistent_branch_tree.hpp"
#include "chainstate_codec.hpp"
#include "cupid/crypto.hpp"
#include <algorithm>
#include <limits>

namespace cupid::detail {
namespace {
namespace codec = chainstate_codec;
using Key = std::array<Byte, BRANCH_KEY_BYTES>;
using Value = std::array<Byte, 67>;
constexpr Byte LEAF = 0, BRANCH = 1;
constexpr Byte COIN_KEY = 0, HISTORY_KEY = 1;
constexpr std::string_view NODE_TAG = "CupidCoin/branch-node/v1";

[[noreturn]] void corrupt(const char* reason) {
    throw CoinViewError(reason);
}

bool bit(const Key& key, std::size_t position) noexcept {
    return (key[position / 8] & (0x80U >> (position % 8))) != 0;
}

std::size_t common(const Key& a, const Key& b, std::size_t limit) noexcept {
    std::size_t position = 0;
    while (position + 8 <= limit && a[position / 8] == b[position / 8])
        position += 8;
    while (position < limit && bit(a, position) == bit(b, position)) ++position;
    return position;
}

Key prefix(Key key, std::size_t length) noexcept {
    if (length == BRANCH_KEY_BITS) return key;
    const auto byte = length / 8;
    key[byte] = static_cast<Byte>(key[byte] & (0xffU << (8 - length % 8)));
    std::fill(key.begin() + static_cast<std::ptrdiff_t>(byte + 1), key.end(), Byte{0});
    return key;
}

Key coin_key(const OutPoint& point) {
    Key result{};
    result.front() = COIN_KEY;
    const auto encoded = codec::outpoint(point);
    std::copy(encoded.begin(), encoded.end(), result.begin() + 1);
    return result;
}

Key history_key(const Hash& id) noexcept {
    Key result{};
    result.front() = HISTORY_KEY;
    std::copy(id.begin(), id.end(), result.begin() + 1);
    return result;
}

Value coin_value(const Coin& coin) {
    const auto encoded = codec::coin(coin);
    Value result{};
    std::copy(encoded.begin(), encoded.end(), result.begin());
    return result;
}

template<std::size_t N>
std::array<Byte, N> fixed(std::span<const Byte> bytes) {
    if (bytes.size() != N) corrupt("branch node has an invalid fixed-width field");
    std::array<Byte, N> value{};
    std::copy(bytes.begin(), bytes.end(), value.begin());
    return value;
}

struct Node {
    Key key{}; // complete leaf key, or canonical masked branch prefix
    std::size_t length = BRANCH_KEY_BITS;
    Value value{};
    Hash left{}, right{};
    bool leaf() const noexcept { return length == BRANCH_KEY_BITS; }
};

struct Bound {
    Key key{};
    std::size_t length = 0;
};

Bound child_bound(const Node& parent, bool right) noexcept {
    auto key = parent.key;
    if (right) key[parent.length / 8] |= static_cast<Byte>(0x80U >> (parent.length % 8));
    return {key, parent.length + 1};
}

Node read_node(const BranchNodeStore& store, const Hash& id, const Bound& bound) {
    if (is_zero(id)) corrupt("empty branch node reference");
    const auto bytes = store.read(id);
    if (bytes.empty() || bytes.size() > MAX_BRANCH_NODE_BYTES ||
        tagged_hash(NODE_TAG, bytes) != id)
        corrupt("branch node content hash mismatch");
    const std::span<const Byte> encoded(bytes);
    Node result;
    if (bytes.front() == LEAF) {
        if (bytes.size() < 1 + BRANCH_KEY_BYTES)
            corrupt("truncated branch leaf");
        result.key = fixed<BRANCH_KEY_BYTES>(encoded.subspan(1, BRANCH_KEY_BYTES));
        const auto payload = encoded.subspan(1 + BRANCH_KEY_BYTES);
        if (result.key.front() == COIN_KEY) {
            result.value = fixed<Value{}.size()>(payload);
            // Check key and value canonicality even on a nonmatching leaf.
            try {
                (void)codec::outpoint(std::span(result.key).subspan(1));
                (void)codec::coin(result.value);
            } catch (const Error&) { corrupt("branch coin leaf is invalid"); }
        } else if (result.key.front() == HISTORY_KEY) {
            if (!payload.empty() ||
                std::any_of(result.key.end() - 4, result.key.end(), [](Byte b) { return b != 0; }))
                corrupt("branch history leaf is invalid");
        } else corrupt("unknown branch leaf domain");
    } else if (bytes.front() == BRANCH) {
        if (bytes.size() != MAX_BRANCH_NODE_BYTES) corrupt("invalid branch node length");
        result.length = static_cast<std::size_t>(bytes[1]) |
                        (static_cast<std::size_t>(bytes[2]) << 8);
        if (result.length >= BRANCH_KEY_BITS) corrupt("invalid branch split");
        result.key = fixed<BRANCH_KEY_BYTES>(encoded.subspan(3, BRANCH_KEY_BYTES));
        result.left = fixed<Hash{}.size()>(encoded.subspan(3 + BRANCH_KEY_BYTES, Hash{}.size()));
        result.right = fixed<Hash{}.size()>(encoded.last(Hash{}.size()));
        if (prefix(result.key, result.length) != result.key ||
            is_zero(result.left) || is_zero(result.right) || result.left == result.right)
            corrupt("noncanonical branch node");
    } else corrupt("unknown branch node type");
    if (result.length < bound.length || common(result.key, bound.key, bound.length) != bound.length)
        corrupt("branch child does not match its authenticated prefix");
    return result;
}

Hash emit(BranchNodeStore& store, std::span<const Byte> encoded) {
    const auto id = tagged_hash(NODE_TAG, encoded);
    if (is_zero(id)) corrupt("branch node collides with empty root");
    store.put(id, encoded);
    return id;
}

Hash leaf(BranchNodeStore& store, const Key& key, const Value& value) {
    std::array<Byte, 1 + BRANCH_KEY_BYTES + Value{}.size()> encoded{};
    encoded[0] = LEAF;
    std::copy(key.begin(), key.end(), encoded.begin() + 1);
    if (key.front() == COIN_KEY) {
        std::copy(value.begin(), value.end(), encoded.begin() + 1 + BRANCH_KEY_BYTES);
        return emit(store, encoded);
    }
    return emit(store, std::span(encoded).first(1 + BRANCH_KEY_BYTES));
}

Hash branch(BranchNodeStore& store, const Key& key, std::size_t length,
            const Hash& left, const Hash& right) {
    if (is_zero(left)) return right;
    if (is_zero(right)) return left;
    if (left == right || length >= BRANCH_KEY_BITS)
        corrupt("branch construction has invalid children");
    std::array<Byte, MAX_BRANCH_NODE_BYTES> encoded{};
    encoded[0] = BRANCH;
    encoded[1] = static_cast<Byte>(length);
    encoded[2] = static_cast<Byte>(length >> 8);
    const auto masked = prefix(key, length);
    std::copy(masked.begin(), masked.end(), encoded.begin() + 3);
    std::copy(left.begin(), left.end(), encoded.begin() + 3 + BRANCH_KEY_BYTES);
    std::copy(right.begin(), right.end(), encoded.end() - static_cast<std::ptrdiff_t>(right.size()));
    return emit(store, encoded);
}

std::optional<Value> lookup(const BranchNodeStore& store, Hash root, const Key& key) {
    Bound bound;
    while (!is_zero(root)) {
        const auto node = read_node(store, root, bound);
        if (common(node.key, key, node.length) != node.length) return std::nullopt;
        if (node.leaf()) return node.value;
        const bool right = bit(key, node.length);
        bound = child_bound(node, right);
        root = right ? node.right : node.left;
    }
    return std::nullopt;
}

void read_ledger_leaves(const BranchNodeStore& store, const Hash& root, const Bound& bound,
                        Ledger& ledger) {
    const auto node = read_node(store, root, bound);
    if (!node.leaf()) {
        read_ledger_leaves(store, node.left, child_bound(node, false), ledger);
        read_ledger_leaves(store, node.right, child_bound(node, true), ledger);
    } else if (node.key.front() == COIN_KEY) {
        if (!ledger.coins.emplace(codec::outpoint(std::span(node.key).subspan(1)),
                                  codec::coin(node.value)).second)
            corrupt("duplicate authenticated coin leaf");
    } else {
        Hash id{};
        std::copy_n(node.key.begin() + 1, id.size(), id.begin());
        if (!ledger.transaction_ids.insert(id).second) corrupt("duplicate authenticated history leaf");
    }
}

bool visit_ledger_leaves(const BranchNodeStore& store, const Hash& root, const Bound& bound,
    const std::function<bool(const OutPoint&, const Coin&)>& coin,
    const std::function<bool(const Hash&)>& history, const std::function<void()>& charge) {
    if (charge) charge();
    const auto node = read_node(store, root, bound);
    // Once the first byte is known, an omitted domain needs no further reads.
    if (node.length >= 8 && ((node.key.front() == COIN_KEY && !coin) ||
                             (node.key.front() == HISTORY_KEY && !history))) return true;
    if (!node.leaf())
        return visit_ledger_leaves(store, node.left, child_bound(node, false), coin, history, charge) &&
               visit_ledger_leaves(store, node.right, child_bound(node, true), coin, history, charge);
    if (node.key.front() == COIN_KEY)
        return !coin || coin(codec::outpoint(std::span(node.key).subspan(1)), codec::coin(node.value));
    Hash id{};
    std::copy_n(node.key.begin() + 1, id.size(), id.begin());
    return !history || history(id);
}

struct Mutation {
    Key key;
    std::optional<Value> before, after;
};
using Mutations = std::span<const Mutation>;

std::size_t divide(Mutations values, std::size_t position) {
    const auto mid = std::partition_point(values.begin(), values.end(),
        [position](const Mutation& value) { return !bit(value.key, position); });
    return static_cast<std::size_t>(mid - values.begin());
}

Hash build(BranchNodeStore& store, Mutations values) {
    if (values.empty()) return {};
    if (values.size() == 1) {
        const auto& value = values.front();
        if (value.before || !value.after) corrupt("branch delta removes an absent key");
        return leaf(store, value.key, *value.after);
    }
    const auto length = common(values.front().key, values.back().key, BRANCH_KEY_BITS);
    if (length == BRANCH_KEY_BITS) corrupt("duplicate branch delta key");
    const auto middle = divide(values, length);
    const auto left = build(store, values.first(middle));
    const auto right = build(store, values.subspan(middle));
    return branch(store, values.front().key, length, left, right);
}

Hash update(BranchNodeStore& store, const Hash& root, const Bound& bound, Mutations values);

Hash update_node(BranchNodeStore& store, const Hash& root, const Node& node, Mutations values) {
    if (values.empty()) return root;
    const auto length = std::min(common(node.key, values.front().key, node.length),
                                 common(node.key, values.back().key, node.length));
    if (length < node.length) {
        const auto middle = divide(values, length);
        // The existing subtree occupies exactly one side of this new split.
        const bool right_side = bit(node.key, length);
        const auto left = right_side ? build(store, values.first(middle)) :
            update_node(store, root, node, values.first(middle));
        const auto right = right_side ? update_node(store, root, node, values.subspan(middle)) :
            build(store, values.subspan(middle));
        return branch(store, node.key, length, left, right);
    }
    if (node.leaf()) {
        if (values.size() != 1 || values.front().before != std::optional<Value>(node.value))
            corrupt("branch delta disagrees with the authenticated parent value");
        if (!values.front().after) return {};
        return leaf(store, node.key, *values.front().after);
    }
    const auto middle = divide(values, node.length);
    const auto left = update(store, node.left, child_bound(node, false), values.first(middle));
    const auto right = update(store, node.right, child_bound(node, true), values.subspan(middle));
    // When a split collapses, explicitly read the previously shared survivor
    // before promoting it to a new root. It must still match its old prefix.
    if (is_zero(left) && right == node.right)
        (void)read_node(store, right, child_bound(node, true));
    if (is_zero(right) && left == node.left)
        (void)read_node(store, left, child_bound(node, false));
    return branch(store, node.key, node.length, left, right);
}

Hash update(BranchNodeStore& store, const Hash& root, const Bound& bound, Mutations values) {
    if (values.empty()) return root;
    if (is_zero(root)) return build(store, values);
    return update_node(store, root, read_node(store, root, bound), values);
}

void mark_tree(const BranchNodeStore& store, const Hash& id, const Bound& bound,
               const std::function<bool(const Hash&)>& mark) {
    const auto node = read_node(store, id, bound);
    if (!mark(id) || node.leaf()) return;
    mark_tree(store, node.left, child_bound(node, false), mark);
    mark_tree(store, node.right, child_bound(node, true), mark);
}
} // namespace

std::optional<Coin> PersistentBranchView::coin(const OutPoint& point) const {
    const auto value = lookup(store_, root_, coin_key(point));
    return value ? std::optional<Coin>(codec::coin(*value)) : std::nullopt;
}

bool PersistentBranchView::contains_transaction(const Hash& id) const {
    return lookup(store_, root_, history_key(id)).has_value();
}

bool PersistentBranchView::empty() const {
    if (is_zero(root_)) return true;
    (void)read_node(store_, root_, {});
    return false;
}

void mark_branch_tree(const BranchNodeStore& store, const Hash& root,
                      const std::function<bool(const Hash&)>& mark) {
    if (!is_zero(root)) mark_tree(store, root, {}, mark);
}

Hash apply_branch_delta(BranchNodeStore& store, const Hash& root, const LedgerDelta& delta,
                        BranchDeltaDirection direction) {
    if (direction != BranchDeltaDirection::forward && direction != BranchDeltaDirection::reverse)
        throw Error("unknown branch delta direction");
    std::vector<Mutation> changes;
    const auto limit = changes.max_size();
    if (delta.spent.size() > limit || delta.created.size() > limit - delta.spent.size() ||
        delta.transaction_ids.size() > limit - delta.spent.size() - delta.created.size())
        throw Error("branch delta mutation count exceeds capacity");
    changes.reserve(delta.spent.size() + delta.created.size() + delta.transaction_ids.size());
    for (const auto& [point, coin] : delta.spent) {
        const auto replacement = delta.created.find(point);
        changes.push_back({coin_key(point), coin_value(coin),
            replacement == delta.created.end() ? std::nullopt : std::optional<Value>(coin_value(replacement->second))});
    }
    for (const auto& [point, coin] : delta.created)
        if (!delta.spent.contains(point)) changes.push_back({coin_key(point), std::nullopt, coin_value(coin)});
    for (const auto& id : delta.transaction_ids)
        changes.push_back({history_key(id), std::nullopt, Value{}});
    if (direction == BranchDeltaDirection::reverse)
        for (auto& change : changes) std::swap(change.before, change.after);
    std::sort(changes.begin(), changes.end(), [](const auto& a, const auto& b) { return a.key < b.key; });
    return update(store, root, {}, changes);
}
Ledger read_branch_ledger(const BranchNodeStore& store, const Hash& root) {
    Ledger ledger;
    if (!is_zero(root)) read_ledger_leaves(store, root, Bound{}, ledger);
    return ledger;
}

bool visit_branch_ledger(const BranchNodeStore& store, const Hash& root,
    const std::function<bool(const OutPoint&, const Coin&)>& coin,
    const std::function<bool(const Hash&)>& history, const std::function<void()>& charge) {
    return is_zero(root) || visit_ledger_leaves(store, root, Bound{}, coin, history, charge);
}

} // namespace cupid::detail
