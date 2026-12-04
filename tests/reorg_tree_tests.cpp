// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/persistent_branch_tree.hpp"
#include "cupid/crypto.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <map>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace cupid;
using namespace cupid::detail;
constexpr auto reverse = BranchDeltaDirection::reverse;
std::size_t checks = 0;

void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action> void storage_failure(std::string_view label, Action action) {
    try { action(); }
    catch (const CoinViewError&) { ++checks; return; }
    throw Error("accepted invalid branch state: " + std::string(label));
}

class MemoryNodes final : public BranchNodeStore {
public:
    std::map<Hash, Bytes> nodes;
    Bytes read(const Hash& id) const override {
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw CoinViewError("fixture branch node is missing");
        return found->second;
    }
    void put(const Hash& id, std::span<const Byte> bytes) override {
        const auto [found, inserted] = nodes.try_emplace(id, bytes.begin(), bytes.end());
        if (!inserted && !std::ranges::equal(found->second, bytes))
            throw CoinViewError("fixture branch node has conflicting content");
    }
};

Hash identity(Byte family, std::uint32_t index) {
    Hash value{};
    value.front() = family;
    for (std::size_t i = 0; i < 4; ++i)
        value[value.size() - 4 + i] = static_cast<Byte>(index >> (8 * i));
    return value;
}
Coin value(Amount amount, std::uint64_t height, Byte owner, bool coinbase = false) {
    return {{amount, ML_DSA_65, identity(owner, 1)}, height, coinbase};
}
Hash snapshot(MemoryNodes& nodes, const Ledger& expected) {
    return apply_branch_delta(nodes, {}, LedgerDelta{{}, expected.coins, expected.transaction_ids});
}
Hash expected_root(const Ledger& expected) {
    MemoryNodes independent;
    return snapshot(independent, expected);
}
void check_state(const MemoryNodes& nodes, const Hash& root, const Ledger& expected) {
    require(read_branch_ledger(nodes, root) == expected, "complete tree equals the independently specified ledger");
    require(PersistentBranchView(nodes, root).empty() ==
                (expected.coins.empty() && expected.transaction_ids.empty()),
            "empty root agrees with both ledger domains");
}

void append_integer(Bytes& bytes, std::uint64_t number, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i)
        bytes.push_back(static_cast<Byte>(number >> (8 * i)));
}
Bytes coin_leaf(const OutPoint& point, const Coin& coin) {
    Bytes encoded{0, 0}; // Leaf, then coin domain.
    encoded.insert(encoded.end(), point.txid.begin(), point.txid.end());
    append_integer(encoded, point.index, 4);
    append_integer(encoded, coin.output.amount, 8);
    append_integer(encoded, coin.output.scheme, 2);
    encoded.insert(encoded.end(), coin.output.owner.begin(), coin.output.owner.end());
    append_integer(encoded, coin.height, 8);
    encoded.push_back(coin.coinbase ? 1 : 0);
    return encoded;
}
Bytes history_leaf(const Hash& id) {
    Bytes encoded{0, 1}; // Leaf, then history domain.
    encoded.insert(encoded.end(), id.begin(), id.end());
    encoded.resize(encoded.size() + 4, 0);
    return encoded;
}
Hash node_id(const Bytes& bytes) { return tagged_hash("CupidCoin/branch-node/v1", bytes); }

struct TwoLeaves {
    OutPoint point{identity(0x22, 7), 127};
    Coin coin = value(1200, 19, 0x91, true);
    Bytes coin_bytes = coin_leaf(point, coin);
    Bytes history_bytes = history_leaf(point.txid);
    Hash coin_id = node_id(coin_bytes);
    Hash history_id = node_id(history_bytes);
    Bytes branch_bytes = [] (const Hash& left, const Hash& right) {
        // Domain 0 and domain 1 first differ at bit 7; the shared prefix is zero.
        Bytes bytes{1, 7, 0};
        bytes.resize(3 + BRANCH_KEY_BYTES, 0);
        bytes.insert(bytes.end(), left.begin(), left.end());
        bytes.insert(bytes.end(), right.begin(), right.end());
        return bytes;
    }(coin_id, history_id);
    Hash root = node_id(branch_bytes);
    Ledger ledger{{{point, coin}}, {point.txid}};
    LedgerDelta delta{{}, {{point, coin}}, {point.txid}};
};

void fixed_roots() {
    const TwoLeaves fixture;
    MemoryNodes nodes;
    const auto root = apply_branch_delta(nodes, {}, fixture.delta);
    require(root == fixture.root, "forward root matches independently encoded leaves and split");
    check_state(nodes, root, fixture.ledger);

    const LedgerDelta history_only{{}, {}, {fixture.point.txid}};
    const auto coin_root = apply_branch_delta(nodes, root, history_only, reverse);
    require(coin_root == fixture.coin_id, "undoing history promotes the exact independently encoded coin leaf");
    check_state(nodes, coin_root, Ledger{{{fixture.point, fixture.coin}}, {}});
    require(apply_branch_delta(nodes, coin_root, history_only) == root, "history membership can be reintroduced");

    const LedgerDelta coin_only{{}, {{fixture.point, fixture.coin}}, {}};
    const auto history_root = apply_branch_delta(nodes, root, coin_only, reverse);
    require(history_root == fixture.history_id, "undoing the last coin preserves its history leaf");
    check_state(nodes, history_root, Ledger{{}, {fixture.point.txid}});
    require(is_zero(apply_branch_delta(nodes, root, fixture.delta, reverse)),
            "undoing both domains restores the empty root");
    require(is_zero(apply_branch_delta(nodes, {}, LedgerDelta{}, reverse)), "empty undo preserves genesis state");
    require(apply_branch_delta(nodes, root, LedgerDelta{}, reverse) == root, "empty undo preserves a nonempty root");
    require(apply_branch_delta(nodes, {}, fixture.delta, BranchDeltaDirection::forward) == root,
            "explicit and default forward directions agree");
    check_state(nodes, root, fixture.ledger);
}

struct Transition {
    OutPoint removed{identity(0x01, 1), 0};
    OutPoint replaced{identity(0x01, 2), 127};
    OutPoint retained{identity(0x80, 3), 127};
    OutPoint created{identity(0xf0, 4), 1};
    Coin old_removed = value(5000, 2, 0x91);
    Coin old_replaced = value(7000, 3, 0x91, true);
    Coin new_replaced = value(6500, 20, 0x92);
    Coin untouched = value(9000, 4, 0x93);
    Coin added = value(5500, 20, 0x92);
    Ledger before{{{removed, old_removed}, {replaced, old_replaced}, {retained, untouched}},
                  {removed.txid, replaced.txid, retained.txid}};
    Ledger after{{{replaced, new_replaced}, {retained, untouched}, {created, added}},
                 {removed.txid, replaced.txid, retained.txid, created.txid}};
    LedgerDelta delta{{{removed, old_removed}, {replaced, old_replaced}},
                      {{replaced, new_replaced}, {created, added}}, {created.txid}};
};

void replacement_and_branches() {
    const Transition fixture;
    MemoryNodes nodes;
    const auto old_root = snapshot(nodes, fixture.before);
    const auto new_root = apply_branch_delta(nodes, old_root, fixture.delta);
    require(new_root == expected_root(fixture.after), "mixed transition matches a complete independent snapshot");
    check_state(nodes, new_root, fixture.after);
    require(apply_branch_delta(nodes, new_root, fixture.delta, reverse) == old_root,
            "undo restores exact amounts, owners, heights and coinbase flags");
    check_state(nodes, old_root, fixture.before);

    // The same transactions can occur at different heights on competing branches.
    auto sibling = fixture.delta;
    auto sibling_ledger = fixture.after;
    for (auto& [point, coin] : sibling.created) {
        ++coin.height;
        sibling_ledger.coins.at(point).height = coin.height;
    }
    const auto sibling_root = apply_branch_delta(nodes,
        apply_branch_delta(nodes, new_root, fixture.delta, reverse), sibling);
    require(sibling_root != new_root && sibling_root == expected_root(sibling_ledger),
            "reintroduced identifiers preserve the sibling branch's coin metadata");
    check_state(nodes, sibling_root, sibling_ledger);
    const auto restored = apply_branch_delta(nodes,
        apply_branch_delta(nodes, sibling_root, sibling, reverse), fixture.delta);
    require(restored == new_root, "reverse reorganization returns to the exact prior root");
    check_state(nodes, new_root, fixture.after);

    const LedgerDelta unchanged{{{fixture.retained, fixture.untouched}},
                                {{fixture.retained, fixture.untouched}}, {}};
    require(apply_branch_delta(nodes, old_root, unchanged) == old_root &&
                apply_branch_delta(nodes, old_root, unchanged, reverse) == old_root,
            "equal original and replacement values cancel in either direction");
}

void malformed_undo() {
    const Transition fixture;
    const auto reject = [&](const Ledger& current, const LedgerDelta& delta, std::string_view label) {
        MemoryNodes nodes;
        const auto root = snapshot(nodes, current);
        storage_failure(label, [&] { (void)apply_branch_delta(nodes, root, delta, reverse); });
        check_state(nodes, root, current);
    };
    auto delta = fixture.delta;
    ++delta.created.at(fixture.created).output.amount;
    reject(fixture.after, delta, "undo cannot remove a different created value");
    delta = fixture.delta;
    ++delta.created.at(fixture.replaced).height;
    reject(fixture.after, delta, "undo replacement must match the current metadata");
    auto current = fixture.after;
    current.coins.erase(fixture.created);
    reject(current, fixture.delta, "undo cannot remove an absent created coin");
    current = fixture.after;
    current.coins.emplace(fixture.removed, fixture.old_removed);
    reject(current, fixture.delta, "undo cannot restore over an occupied outpoint");
    current = fixture.after;
    current.transaction_ids.erase(fixture.created.txid);
    reject(current, fixture.delta, "undo cannot remove absent transaction history");
    delta = fixture.delta;
    delta.transaction_ids.insert(identity(0xff, 91));
    reject(fixture.after, delta, "extra undo history must already exist");
    delta = {{{fixture.retained, fixture.untouched}}, {{fixture.retained, fixture.untouched}}, {}};
    current = fixture.before;
    ++current.coins.at(fixture.retained).height;
    reject(current, delta, "cancelling replacements still authenticate the current value");

    MemoryNodes nodes;
    const auto root = snapshot(nodes, fixture.before);
    storage_failure("forward application still rejects a missing spent value", [&] {
        (void)apply_branch_delta(nodes, root, LedgerDelta{{{fixture.created, fixture.added}}, {}, {}});
    });
    storage_failure("forward application still rejects duplicate history", [&] {
        (void)apply_branch_delta(nodes, root, LedgerDelta{{}, {}, {fixture.retained.txid}});
    });
    check_state(nodes, root, fixture.before);

    // Omitted keys have no local precondition to fail. The caller must compare
    // the reconstructed root with its independently authenticated parent root.
    const auto after_root = snapshot(nodes, fixture.after);
    auto incomplete = fixture.delta;
    incomplete.spent.erase(fixture.removed);
    require(apply_branch_delta(nodes, after_root, incomplete, reverse) != root,
            "omitting a restored coin cannot reproduce the authenticated parent root");
    incomplete = fixture.delta;
    incomplete.transaction_ids.clear();
    require(apply_branch_delta(nodes, after_root, incomplete, reverse) != root,
            "omitting history removal cannot reproduce the authenticated parent root");
    check_state(nodes, after_root, fixture.after);
}

void damaged_nodes() {
    const TwoLeaves fixture;
    MemoryNodes pristine;
    require(snapshot(pristine, fixture.ledger) == fixture.root, "damaged-node fixture uses the fixed root");
    const LedgerDelta history_only{{}, {}, {fixture.point.txid}};
    {
        auto nodes = pristine;
        nodes.nodes.erase(fixture.root);
        storage_failure("missing undo source root is an operational failure", [&] {
            (void)apply_branch_delta(nodes, fixture.root, history_only, reverse);
        });
    }
    for (const auto& id : {fixture.coin_id, fixture.history_id}) {
        auto missing = pristine;
        missing.nodes.erase(id);
        storage_failure("undo requires both the changed path and promoted survivor", [&] {
            (void)apply_branch_delta(missing, fixture.root, history_only, reverse);
        });
        auto corrupt = pristine;
        corrupt.nodes.at(id).back() ^= 1;
        storage_failure("undo rejects changed content even in a promoted survivor", [&] {
            (void)apply_branch_delta(corrupt, fixture.root, history_only, reverse);
        });
    }
    {
        auto nodes = pristine;
        auto bytes = fixture.branch_bytes;
        std::swap_ranges(bytes.end() - 96, bytes.end() - 48, bytes.end() - 48);
        const auto wrong_prefix = node_id(bytes);
        nodes.put(wrong_prefix, bytes);
        storage_failure("valid content hashes do not excuse swapped child prefixes", [&] {
            (void)apply_branch_delta(nodes, wrong_prefix, history_only, reverse);
        });
    }
    {
        auto nodes = pristine;
        auto old_coin = fixture.coin;
        --old_coin.height;
        const auto old_bytes = coin_leaf(fixture.point, old_coin);
        const auto old_id = node_id(old_bytes);
        nodes.nodes.emplace(old_id, Bytes{0});
        const LedgerDelta replacement{{{fixture.point, old_coin}}, {{fixture.point, fixture.coin}}, {}};
        storage_failure("restoring a coin rejects conflicting content at its computed hash", [&] {
            (void)apply_branch_delta(nodes, fixture.root, replacement, reverse);
        });
    }
}

void differential_transitions() {
    struct Version { Hash root; Ledger ledger; };
    MemoryNodes nodes;
    std::vector<Version> versions{{{}, {}}};
    std::array<OutPoint, 48> points{};
    constexpr std::array<std::uint32_t, 3> indices{0, 1, 127};
    for (std::size_t i = 0; i < points.size(); ++i)
        points[i] = {identity(i % 3 == 0 ? 0x80 : 0x01, static_cast<std::uint32_t>(i / 3)),
                     indices[i % indices.size()]};
    std::mt19937 random(0x72766f31);
    for (std::uint32_t step = 1; step <= 128; ++step) {
        const auto& previous = versions[random() % versions.size()];
        const auto before_root = previous.root;
        const auto before = previous.ledger;
        auto expected = before;
        LedgerDelta delta;
        for (unsigned pick = 0; pick < 6; ++pick) {
            const auto& point = points[random() % points.size()];
            if (delta.spent.contains(point) || delta.created.contains(point)) continue;
            const auto found = before.coins.find(point);
            if (found != before.coins.end()) {
                delta.spent.emplace(*found);
                expected.coins.erase(point);
            }
            if (found == before.coins.end() || random() % 2 == 0) {
                const auto coin = value(1000 + step, 50 + step, static_cast<Byte>(0x90 + step % 7), step % 5 == 0);
                delta.created.emplace(point, coin);
                expected.coins.emplace(point, coin);
            }
        }
        const auto history = identity(0xf1, step);
        delta.transaction_ids.insert(history);
        expected.transaction_ids.insert(history);
        const auto forward = apply_branch_delta(nodes, before_root, delta);
        require(forward == expected_root(expected), "forward branch equals independently assembled map root");
        check_state(nodes, forward, expected);
        const auto undone = apply_branch_delta(nodes, forward, delta, reverse);
        require(undone == before_root, "random undo restores the independently retained parent root");
        check_state(nodes, undone, before);
        require(apply_branch_delta(nodes, undone, delta) == forward, "reapplying the same delta restores its child");
        versions.push_back({forward, std::move(expected)});
    }
    for (const auto& version : versions) check_state(nodes, version.root, version.ledger);
}
} // namespace

int main() {
    try {
        require_crypto();
        fixed_roots();
        replacement_and_branches();
        malformed_undo();
        damaged_nodes();
        differential_transitions();
        std::cout << "reorg tree: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
