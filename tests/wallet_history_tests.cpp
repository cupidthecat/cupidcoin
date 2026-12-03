// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/wallet_history.hpp"
#include <iostream>

namespace {
using namespace branch_test;

void entry_is(const HistoryEntry& entry, const Transaction& tx, const Block& block,
              std::uint64_t confirmations, Amount received, Amount spent) {
    require(entry.txid == transaction_id(tx) && entry.block == id(block) &&
            entry.height == block.header.height && entry.confirmations == confirmations &&
            entry.coinbase == tx.coinbase && entry.received == received && entry.spent == spent,
            "history reports exact transaction identity, selected block and gross owner amounts");
}

void check_fork(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    Hash old_tip{};
    {
        Node node(directory, params);
        auto empty = confirmed_history(node, alice.owner(), 1, 16);
        require(empty.tip_height == 0 && empty.entries.empty() && !empty.next_height,
                "empty ledger has a final empty history page");
        rejects("zero owner", [&] { confirmed_history(node, Hash{}, 1, 1); });
        rejects("height zero", [&] { confirmed_history(node, alice.owner(), 0, 1); });
        rejects("too many blocks", [&] { confirmed_history(node, alice.owner(), 1, 17); });
        fixture.before_win(node);
        old_tip = node.chain().tip();
        const auto funding = confirmed_history(node, alice.owner(), 1, 1);
        require(funding.entries.size() == 1 && funding.next_height == 2 && funding.tip == old_tip,
                "three reward outputs aggregate into one transaction entry");
        entry_is(funding.entries[0], fixture.funding.transactions[0], fixture.funding, 4, 50 * COIN, 0);
        const auto middle = confirmed_history(node, bob.owner(), 2, 1, old_tip);
        require(middle.entries.size() == 2 && middle.next_height == 3,
                "same-block receipt and spend are visible despite net UTXO cancellation");
        entry_is(middle.entries[0], fixture.p, fixture.a2, 3, 7 * COIN, 0);
        entry_is(middle.entries[1], fixture.q, fixture.a2, 3, 0, 7 * COIN);
        const auto outgoing = confirmed_history(node, alice.owner(), 2, 1, old_tip);
        require(outgoing.entries.size() == 3, "change and return payment remain distinct from the reward");
        entry_is(outgoing.entries[1], fixture.p, fixture.a2, 3, 13 * COIN - 1000, 20 * COIN);
        entry_is(outgoing.entries[2], fixture.q, fixture.a2, 3, 7 * COIN - 2000, 0);
        const auto rest = confirmed_history(node, bob.owner(), 3, 16, old_tip);
        require(rest.entries.size() == 1 && !rest.next_height, "pending and losing-fork payments are excluded");
        entry_is(rest.entries[0], fixture.s, fixture.a3, 2, 20 * COIN - 4000, 0);
        node.accept_block(fixture.b5, now);
        rejects("old cursor after reorganization", [&] {
            confirmed_history(node, bob.owner(), 3, 16, old_tip);
        }, "tip changed");
        const auto selected = confirmed_history(node, bob.owner(), 3, 1);
        require(selected.tip == id(fixture.b5) && selected.entries.size() == 3,
                "the winning branch replaces the old selected history");
        entry_is(selected.entries[1], fixture.p, fixture.b3, 3, 7 * COIN, 0);
        entry_is(selected.entries[2], fixture.q, fixture.b3, 3, 0, 7 * COIN);
        const auto tail = confirmed_history(node, bob.owner(), 4, 16, selected.tip);
        require(tail.entries.size() == 3 && !tail.next_height, "winning branch tail excludes disconnected payments");
        entry_is(tail.entries[1], fixture.z, fixture.b4, 2, 7 * COIN - 8000, 0);
        require(confirmed_history(node, bob.owner(), 6, 1).entries.empty(), "one past tip is empty");
        rejects("beyond end", [&] { confirmed_history(node, bob.owner(), 7, 1); });
    }
    {
        Node node(directory, params);
        const auto selected = confirmed_history(node, bob.owner(), 3, 1, id(fixture.b5));
        require(selected.entries.size() == 3, "restart preserves the selected transaction page");
        entry_is(selected.entries[2], fixture.q, fixture.b3, 3, 0, 7 * COIN);
        Database database(directory);
        database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE id=" + blob(id(fixture.b3)));
        require(confirmed_history(node, alice.owner(), 1, 1).entries.size() == 1,
                "a history page does not read bodies beyond its requested range");
        rejects("corrupted stored body commitment", [&] { confirmed_history(node, bob.owner(), 3, 1); });
    }
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        check_fork(temporary.path, alice, bob);
        std::cout << checks << " wallet history checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
