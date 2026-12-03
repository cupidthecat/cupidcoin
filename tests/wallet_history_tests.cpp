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

void pending_entry_is(const PendingHistoryEntry& entry, const Transaction& tx,
                      Amount received, Amount spent) {
    require(entry.txid == transaction_id(tx) && entry.received == received && entry.spent == spent,
            "pending history reports exact gross owner amounts");
}

void check_pending(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    {
        Node node(directory, params);
        require(node.pending_history(alice.owner()).entries.empty(), "empty pool has no pending history");
        rejects("zero pending owner", [&] { node.pending_history(Hash{}); });
        node.accept_block(fixture.funding, now);
        node.submit(fixture.p);
        const auto sender = node.pending_history(alice.owner());
        require(sender.tip == id(fixture.funding) && sender.tip_height == 1 && sender.entries.size() == 1,
                "pending sender snapshot is pinned to the selected tip");
        pending_entry_is(sender.entries[0], fixture.p, 13 * COIN - 1000, 20 * COIN);
        const auto recipient = node.pending_history(bob.owner());
        require(recipient.entries.size() == 1, "pending receipt appears before confirmation");
        pending_entry_is(recipient.entries[0], fixture.p, 7 * COIN, 0);
        require(node.pending_history(KeyPair::generate().owner()).entries.empty(), "unrelated owner has no activity");
        node.accept_block(fixture.a2, now);
        require(node.pending_history(bob.owner()).entries.empty(), "confirmed payment disappears from pending history");
        node.accept_block(fixture.a3, now);
        node.accept_block(fixture.a4, now);
        node.submit(fixture.t);
        for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4, &fixture.b5})
            node.accept_block(*block, now);
        const auto recovered = node.pending_history(bob.owner());
        require(recovered.tip == id(fixture.b5) && recovered.entries.size() == 2,
                "reorganization returns disconnected confirmed-input payment to pending history");
        pending_entry_is(recovered.entries[0], fixture.t, 10 * COIN - 5000, 0);
        pending_entry_is(recovered.entries[1], fixture.s, 20 * COIN - 4000, 0);
    }
    {
        Node node(directory, params);
        const auto restored = node.pending_history(bob.owner());
        require(restored.entries.size() == 2, "restart restores both pending entries");
        pending_entry_is(restored.entries[0], fixture.t, 10 * COIN - 5000, 0);
        pending_entry_is(restored.entries[1], fixture.s, 20 * COIN - 4000, 0);
        const auto conflict = spend(point(fixture.funding.transactions[0], 2),
                                    coin(fixture.funding.transactions[0], 1, 2),
                                    alice, alice.owner(), 6000);
        node.accept_block(candidate(fixture.b5.header, bob.owner(), 16, {conflict}, 6000), now);
        const auto remaining = node.pending_history(bob.owner());
        require(remaining.entries.size() == 1, "confirmed conflict removes reserved payment from history");
        pending_entry_is(remaining.entries[0], fixture.s, 20 * COIN - 4000, 0);
        Database database(directory);
        database.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(fixture.s.inputs[0].previous)));
        rejects("missing persistent pending input", [&] { node.pending_history(bob.owner()); });
    }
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

void check_watch_owners(const KeyPair& alice, const KeyPair& bob) {
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    const WatchOwners reverse(std::array{bob.owner(), alice.owner()});
    require(owners == reverse && std::is_sorted(owners.values().begin(), owners.values().end()),
            "watch owners have one canonical order");
    require(owners.contains(alice.owner()) && owners.contains(bob.owner()) && !owners.contains(Hash{}),
            "watch membership matches the supplied public commitments");
    rejects("empty watch set", [] { (void)WatchOwners(std::span<const Hash>{}); });
    rejects("duplicate watch owner", [&] {
        (void)WatchOwners(std::array{alice.owner(), bob.owner(), alice.owner()});
    }, "duplicate");
    rejects("zero watch owner", [&] { (void)WatchOwners(std::array{alice.owner(), Hash{}}); });
    std::vector<Hash> many(MAX_WATCH_OWNERS);
    for (std::size_t index = 0; index < many.size(); ++index) {
        many[index][0] = static_cast<Byte>(index);
        many[index][1] = 1;
    }
    require(WatchOwners(many).values().size() == MAX_WATCH_OWNERS, "maximum watch set is accepted");
    many.push_back(alice.owner());
    rejects("oversized watch set", [&] { (void)WatchOwners(many); }, "count");
}

void check_watch_fork(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const Forks fixture(alice, bob);
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    {
        Node node(directory, params);
        const auto empty = watch_history(node, owners, 1, MAX_HISTORY_BLOCKS);
        require(empty.history.tip_height == 0 && empty.history.entries.empty() && !empty.continuation(),
                "watch set on genesis has a final empty page");
        const auto no_funds = node.watch_balance(owners);
        require(no_funds.tip == node.chain().tip() && no_funds.tip_height == 0 &&
                no_funds.confirmed == 0 && no_funds.mature_next_block == 0,
                "empty selected ledger has no watch balance");
        rejects("watch height zero", [&] { watch_history(node, owners, 0, 1); });
        rejects("watch count zero", [&] { watch_history(node, owners, 1, 0); });
        rejects("watch count exceeds bound", [&] { watch_history(node, owners, 1, MAX_HISTORY_BLOCKS + 1); });

        node.accept_block(fixture.funding, now);
        node.submit(fixture.p);
        const auto pending = node.pending_history(owners);
        require(pending.tip == id(fixture.funding) && pending.tip_height == 1 &&
                pending.entries.size() == 1, "multi-owner pending payment appears once");
        pending_entry_is(pending.entries[0], fixture.p, 20 * COIN - 1000, 20 * COIN);
        const auto reserved = node.watch_balance(owners);
        require(reserved.tip == pending.tip && reserved.confirmed == 50 * COIN &&
                reserved.mature_next_block == 50 * COIN,
                "watch balance includes reserved inputs but excludes pending receipts");
        node.accept_block(fixture.a2, now);
        require(node.pending_history(owners).entries.empty(), "confirmed multi-owner payment leaves pending history");
        node.accept_block(fixture.a3, now);
        node.accept_block(fixture.a4, now);
        node.submit(fixture.t);
        for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4}) node.accept_block(*block, now);

        const auto first = watch_history(node, owners, 1, 1);
        const auto cursor = first.continuation();
        require(first.history.entries.size() == 1 && cursor && cursor->owners == owners &&
                cursor->tip == id(fixture.a4) && cursor->next_height == 2,
                "watch continuation carries canonical owners, selected tip and next height");
        entry_is(first.history.entries[0], fixture.funding.transactions[0], fixture.funding, 4, 50 * COIN, 0);
        const auto middle = watch_history(node, *cursor, 1);
        require(middle.history.entries.size() == 3 && middle.continuation(),
                "a transfer between watched addresses occurs once in a confirmed page");
        entry_is(middle.history.entries[0], fixture.a2.transactions[0], fixture.a2, 3, 50 * COIN + 3000, 0);
        entry_is(middle.history.entries[1], fixture.p, fixture.a2, 3, 20 * COIN - 1000, 20 * COIN);
        entry_is(middle.history.entries[2], fixture.q, fixture.a2, 3, 7 * COIN - 2000, 7 * COIN);
        const auto tail = watch_history(node, *middle.continuation(), MAX_HISTORY_BLOCKS);
        require(tail.history.entries.size() == 3 && !tail.continuation(),
                "watch continuation excludes pending and losing-fork payments");
        entry_is(tail.history.entries[1], fixture.s, fixture.a3, 2, 20 * COIN - 4000, 20 * COIN);
        const auto before = node.watch_balance(owners);
        require(before.tip == id(fixture.a4) && before.tip_height == 4 && before.confirmed == 200 * COIN &&
                before.mature_next_block == before.confirmed, "aggregate balance includes both owners exactly once");

        node.accept_block(fixture.b5, now);
        rejects("watch cursor invalidated by reorganization", [&] { watch_history(node, *cursor, 1); }, "tip changed");
        const auto winning = watch_history(node, owners, 3, 1);
        require(winning.history.tip == id(fixture.b5) && winning.history.entries.size() == 3,
                "watch history follows winning branch");
        entry_is(winning.history.entries[1], fixture.p, fixture.b3, 3, 20 * COIN - 1000, 20 * COIN);
        entry_is(winning.history.entries[2], fixture.q, fixture.b3, 3, 7 * COIN - 2000, 7 * COIN);
        const auto recovered = node.pending_history(owners);
        require(recovered.tip == id(fixture.b5) && recovered.entries.size() == 2,
                "watch pending history includes disconnected payments at the new tip");
        pending_entry_is(recovered.entries[0], fixture.t, 10 * COIN - 5000, 10 * COIN);
        pending_entry_is(recovered.entries[1], fixture.s, 20 * COIN - 4000, 20 * COIN);
        const auto after = node.watch_balance(owners);
        require(after.tip == recovered.tip && after.tip_height == 5 && after.confirmed == 250 * COIN &&
                after.mature_next_block == after.confirmed, "watch balance follows the winning selected ledger");
        require(watch_history(node, owners, 6, 1).history.entries.empty(), "watch page one past tip is empty");
        rejects("watch page beyond end", [&] { watch_history(node, owners, 7, 1); });
    }
    {
        Node node(directory, params);
        require(node.watch_balance(owners).confirmed == 250 * COIN &&
                node.pending_history(owners).entries.size() == 2,
                "watch views survive node restart");
        Database database(directory);
        database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE id=" + blob(id(fixture.b3)));
        require(watch_history(node, owners, 1, 1).history.entries.size() == 1,
                "watch scan reads only the requested block range");
        rejects("corrupted block in watch history", [&] { watch_history(node, owners, 3, 1); });
        database.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(fixture.s.inputs[0].previous)));
        operational_rejection("corrupted pending input in watch history", [&] { node.pending_history(owners); });
    }
}

void check_watch_maturity(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    auto delayed = params;
    delayed.coinbase_maturity = 3;
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    const auto unrelated = KeyPair::generate().owner();
    Node node(directory, delayed);
    const auto a = candidate(node.chain().tip_header(), alice.owner(), 1);
    node.accept_block(a, now);
    const auto b = candidate(a.header, bob.owner(), 2);
    node.accept_block(b, now);
    const auto immature = node.watch_balance(owners);
    require(immature.confirmed == 100 * COIN && immature.mature_next_block == 0,
            "watch balance distinguishes immature rewards");
    node.accept_block(candidate(b.header, unrelated, 3), now);
    const auto mature = node.watch_balance(owners);
    require(mature.confirmed == 100 * COIN && mature.mature_next_block == 50 * COIN,
            "watch balance excludes unrelated rewards and reflects next-block maturity");
    Database database(directory);
    database.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(point(b.transactions[0]))));
    operational_rejection("watch balance rejects omitted indexed coin", [&] { node.watch_balance(owners); });
    rejects("watch balance detects inconsistent store", [&] { node.chain(); }, "unavailable");
}

void check_watch_utxos(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    auto delayed = params;
    delayed.coinbase_maturity = 3;
    const WatchOwners owners(std::array{alice.owner(), bob.owner()});
    const WatchOwners reverse(std::array{bob.owner(), alice.owner()});
    const auto unrelated = KeyPair::generate().owner();
    Node node(directory, delayed);
    const auto empty = node.watch_utxos(owners, 1);
    require(empty.tip_height == 0 && empty.entries.empty() && !empty.cursor,
            "watch UTXO inspection is empty at genesis");
    rejects("zero UTXO limit", [&] { node.watch_utxos(owners, 0); });
    rejects("oversized UTXO limit", [&] { node.watch_utxos(owners, MAX_WATCH_UTXOS + 1); });
    const auto a = candidate(node.chain().tip_header(), alice.owner(), 1, {}, 0,
                             std::vector<Amount>(MAX_OUTPUTS, 10'000));
    const auto b = candidate(a.header, bob.owner(), 2, {}, 0, std::vector<Amount>{7 * COIN, 9 * COIN});
    const auto c = candidate(b.header, unrelated, 3);
    for (const auto* block : {&a, &b, &c}) node.accept_block(*block, now);
    const auto reserved_point = point(a.transactions[0], 127);
    const auto tx = spend(reserved_point, coin(a.transactions[0], 1, 127), alice, bob.owner(), 1000);
    node.submit(tx);

    const auto first = node.watch_utxos(owners, MAX_WATCH_UTXOS);
    require(first.entries.size() == MAX_WATCH_UTXOS && first.cursor &&
            first.cursor->after == first.entries.back().key && first.cursor->tip == id(c) &&
            first.cursor->owner_set == owners.commitment(), "full UTXO page has a bound continuation");
    const auto tail = node.watch_utxos(reverse, MAX_WATCH_UTXOS, first.cursor);
    require(tail.entries.size() == 2 && !tail.cursor && tail.tip == first.tip &&
            tail.owner_set == first.owner_set, "remaining UTXOs form the final page");
    require(first.entries.back().key < tail.entries.front().key, "UTXO page ordering is strict across owners");
    std::set<OutPoint> points;
    Amount total = 0, mature = 0;
    std::size_t reserved = 0;
    for (const auto* page : {&first, &tail}) {
        std::optional<WatchUtxoKey> prior;
        for (const auto& entry : page->entries) {
            const auto& key = entry.key;
            const bool from_alice = key.owner == alice.owner();
            const auto& reward = from_alice ? a.transactions[0] : b.transactions[0];
            require(!prior || *prior < key, "watch UTXOs are strictly ordered");
            prior = key;
            require(points.insert(key.point).second && key.point.txid == transaction_id(reward) &&
                    key.point.index < reward.outputs.size() && entry.amount == reward.outputs[key.point.index].amount &&
                    entry.height == (from_alice ? 1U : 2U) && entry.coinbase &&
                    entry.mature_next_block == from_alice && entry.reserved == (key.point == reserved_point),
                    "each watched coin has its exact identity, amount, height, maturity and reservation");
            total += entry.amount;
            if (entry.mature_next_block) mature += entry.amount;
            if (entry.reserved) ++reserved;
        }
    }
    const auto balance = node.watch_balance(owners);
    require(points.size() == 130 && total == 16 * COIN + 128 * 10'000 &&
            total == balance.confirmed && mature == balance.mature_next_block && reserved == 1,
            "paginated UTXOs reconcile exactly with aggregate balance including one reserved coin");
    auto wrong = *first.cursor;
    wrong.owner_set[0] ^= 1;
    rejects("UTXO owner-set mismatch", [&] { node.watch_utxos(owners, 1, wrong); }, "owner set");
    wrong = *first.cursor;
    wrong.after.owner = unrelated;
    rejects("UTXO anchor owner outside set", [&] { node.watch_utxos(owners, 1, wrong); }, "anchor");
    wrong = *first.cursor;
    wrong.after.point.index = MAX_OUTPUTS;
    rejects("UTXO invalid anchor index", [&] { node.watch_utxos(owners, 1, wrong); }, "anchor");
    wrong = *first.cursor;
    wrong.after.point.txid[0] ^= 1;
    rejects("UTXO nonexistent anchor", [&] { node.watch_utxos(owners, 1, wrong); }, "anchor");

    const auto d = candidate(c.header, unrelated, 4, {tx}, 1000);
    node.accept_block(d, now);
    rejects("UTXO cursor after tip change", [&] { node.watch_utxos(owners, 1, first.cursor); }, "tip changed");
    const auto updated = node.watch_utxos(WatchOwners(std::array<Hash, 1>{bob.owner()}), 128);
    require(updated.entries.size() == 3 && !updated.cursor, "confirmed payment adds its actual output");
    const auto regular = std::find_if(updated.entries.begin(), updated.entries.end(), [](const auto& entry) {
        return !entry.coinbase;
    });
    require(regular != updated.entries.end() && regular->key.point == point(tx) &&
            regular->amount == 9000 && regular->height == 4 && regular->mature_next_block && !regular->reserved,
            "confirmed regular output has correct creation height and availability");
    const auto fresh = node.watch_utxos(owners, MAX_WATCH_UTXOS);
    const auto last = node.watch_utxos(owners, MAX_WATCH_UTXOS, fresh.cursor);
    require(last.entries.size() == 2, "confirmed transfer preserves watched UTXO count");
    Database database(directory);
    const auto corrupted = last.entries.back().key.point;
    database.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + blob(stored_point(corrupted)));
    operational_rejection("corrupted coin beyond requested UTXO page", [&] { node.watch_utxos(owners, 1); });
    database.put_coin(corrupted, node.chain().ledger().coins.at(corrupted));
    database.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(corrupted)));
    operational_rejection("missing coin beyond requested UTXO page", [&] { node.watch_utxos(owners, 1); });
    rejects("missing UTXO invalidates store", [&] { node.chain(); }, "unavailable");
}
} // namespace

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        check_fork(temporary.path / "confirmed", alice, bob);
        check_pending(temporary.path / "pending", alice, bob);
        check_watch_owners(alice, bob);
        check_watch_fork(temporary.path / "watch-fork", alice, bob);
        check_watch_maturity(temporary.path / "watch-maturity", alice, bob);
        check_watch_utxos(temporary.path / "watch-utxos", alice, bob);
        std::cout << checks << " wallet history checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
