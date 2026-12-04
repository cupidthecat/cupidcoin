// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/fee_estimate.hpp"
#include "cupid/history_archive.hpp"
#include <iostream>
#include <utility>

namespace {
using namespace branch_test;

Node open_disk(const std::filesystem::path& path, std::optional<RestartAnchor> anchor = {},
               ChainstateMode mode = ChainstateMode::normal) {
    return Node(path, params, mode, {}, unix_time, anchor, true);
}

void check_state(const Node& node, const Forks& fixture, const Hash& expected_tip,
                 const Hash& alice, const Hash& bob) {
    const auto& expected = fixture.states.at(expected_tip);
    require(node.chain().disk_selected() && node.chain().tip() == expected_tip,
            "disk-selected chain has the exact tip");
    rejects("resident ledger is unavailable in disk-selected mode", [&] { (void)node.chain().ledger(); });
    auto coin = expected.coins.begin();
    auto tx = expected.transaction_ids.begin();
    const auto counts = node.visit_selected_state([&](const OutPoint& point, const Coin& value) {
        require(coin != expected.coins.end() && coin->first == point && coin->second == value,
                "streamed authenticated coin matches independent fixture");
        ++coin;
    }, [&](const Hash& id) {
        require(tx != expected.transaction_ids.end() && *tx == id, "streamed history ID matches independent fixture");
        ++tx;
    });
    require(coin == expected.coins.end() && tx == expected.transaction_ids.end() &&
            counts == SelectedStateCounts{expected.coins.size(), expected.transaction_ids.size()} &&
            counts == node.chain().selected_counts(), "streamed state is complete and cardinalities agree");
    for (const auto& id : fixture.transactions) {
        const auto observed = node.transaction_status(id).status;
        require((observed == TransactionStatus::confirmed) == expected.transaction_ids.contains(id),
                "transaction status is authenticated against the selected branch");
    }
    const std::array owners{alice, bob};
    const WatchOwners watched(owners);
    Amount expected_balance = 0;
    for (const auto& [point, value] : expected.coins) {
        (void)point;
        expected_balance += value.output.amount;
    }
    require(node.watch_balance(watched).confirmed == expected_balance, "watch balance includes every authenticated coin");
    std::size_t seen = 0;
    std::optional<WatchUtxoCursor> cursor;
    do {
        const auto page = node.watch_utxos(watched, 2, cursor);
        for (const auto& entry : page.entries) {
            const auto& value = expected.coins.at(entry.key.point);
            require(value.output.owner == entry.key.owner && value.output.amount == entry.amount &&
                    value.height == entry.height, "owner page has exact authenticated coin metadata");
            ++seen;
        }
        cursor = page.cursor;
    } while (cursor);
    require(seen == expected.coins.size(), "owner pagination is complete");
}

void forks_and_wallet(const std::filesystem::path& path, const Forks& fixture,
                      const KeyPair& alice, const KeyPair& bob,
                      ChainstateMode mode = ChainstateMode::normal) {
    RestartAnchor anchor;
    { Node seed(path, params, ChainstateMode::persistent_branches); }
    {
        auto node = open_disk(path, {}, mode);
        require(node.chain().indexed_metadata() == (mode == ChainstateMode::indexed_metadata),
                "requested metadata representation accompanies disk-selected state");
        require(node.chain().selected_counts() == SelectedStateCounts{}, "empty disk-selected ledger");
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
            require(node.accept_block(*block, now).tip_changed, "direct signed extension");
        node.submit(fixture.t);
        require(!node.accept_block(fixture.b2, now).tip_changed, "losing branch does not publish selected state");
        const std::array losing{fixture.b3, fixture.b4};
        require(node.try_accept_losing_batch(losing, now) == 2, "staged authenticated losing fork");
        check_state(node, fixture, id(fixture.a4), alice.owner(), bob.owner());
        require(node.transaction_status(transaction_id(fixture.t)).status == TransactionStatus::pending,
                "pending transaction survives staged import");
        anchor = node.restart_anchor();
    }
    {
        auto node = open_disk(path, anchor, mode);
        require(node.startup_storage_report()->anchored_blocks == 7, "anchored disk-selected restart");
        require(node.accept_block(fixture.b5, now).tip_changed, "winning fork changes disk-selected state");
        check_state(node, fixture, id(fixture.b5), alice.owner(), bob.owner());
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        require(observe_fee_rate(node, 5).total_fee > 0, "fee observation resolves authenticated history membership");
        auto payment = node.payment(alice, bob.owner(), COIN, 1000);
        node.validate_payment(payment);
        node.verify();
        const auto exported = export_history_archive(node, path.parent_path() / (path.filename().string() + ".cuphis"));
        require(exported.tip == node.chain().tip(), "archive export verifies disk-selected state against independent replay");
        node.accept_block(fixture.a5, now);
        require(node.accept_block(fixture.a6, now).tip_changed, "reverse reorganization changes disk-selected state");
        check_state(node, fixture, id(fixture.a6), alice.owner(), bob.owner());
        node.verify();
    }
    {
        auto node = open_disk(path, anchor, mode);
        check_state(node, fixture, id(fixture.a6), alice.owner(), bob.owner());
        require(node.startup_storage_report()->branch_roots_verified == 3, "stale anchor validates entire suffix");
        const auto gc = node.collect_branch_garbage();
        require(gc.roots_verified == 10, "offline garbage collection works without resident ledger");
        node.verify();
    }
    { Node ordinary(path, params); require(ordinary.chain().ledger() == fixture.states.at(id(fixture.a6)),
          "ordinary reopen agrees with all disk-selected updates"); ordinary.verify(); }
}

void corruption(const std::filesystem::path& path, const Forks& fixture, const Hash& owner) {
    RestartAnchor anchor;
    { Node seed(path, params, ChainstateMode::persistent_branches); seed.accept_block(fixture.funding, now);
      anchor = seed.restart_anchor(); }
    const auto coin_key = blob(stored_point(point(fixture.funding.transactions.front())));
    {
        auto node = open_disk(path, anchor);
        Database db(path);
        db.execute("DELETE FROM coins WHERE outpoint=" + coin_key);
        rejects("owner query cannot omit a missing authenticated coin", [&] { (void)node.balance(owner); });
    }
    rejects("startup rejects incomplete selected materialization", [&] { (void)open_disk(path, anchor); });
    { Node repair(path, params, ChainstateMode::reindex); repair.verify(); }
    {
        auto node = open_disk(path, anchor);
        Database db(path);
        const auto& original = fixture.funding.transactions.front();
        Hash forged = transaction_id(original);
        forged.front() ^= 1;
        db.put_coin({forged, 0}, coin(original, 1));
        rejects("owner query rejects a well-formed extra SQL coin absent from the root",
                [&] { (void)node.balance(owner); });
    }
    rejects("startup rejects extra materialized coin", [&] { (void)open_disk(path, anchor); });
    { Node repair(path, params, ChainstateMode::reindex); repair.verify(); }
    {
        auto node = open_disk(path, anchor);
        Database db(path);
        const auto txid = transaction_id(fixture.funding.transactions.front());
        db.execute("DELETE FROM transaction_ids WHERE id=" + blob(txid));
        rejects("selected history lookup detects absent materialized ID", [&] { (void)node.transaction_status(txid); });
    }
    rejects("ordinary replay also rejects incomplete history", [&] { (void)open_disk(path); });
}

void commit_boundary(const std::filesystem::path& path, const Forks& fixture) {
    { Node seed(path, params, ChainstateMode::persistent_branches); seed.accept_block(fixture.funding, now); }
    {
        ConnectionCapture capture;
        auto node = open_disk(path);
        const auto before = node.chain().selected_counts();
        const auto& held = node.chain();
        CommitHook veto(capture.get(), true);
        rejects("commit veto prevents disk-selected publication", [&] { node.accept_block(fixture.a2, now); });
        require(veto.calls == 1 && held.tip() == id(fixture.funding) && held.selected_counts() == before &&
                !held.contains(id(fixture.a2)), "failed commit leaves metadata and cardinalities unchanged");
    }
    {
        auto node = open_disk(path);
        require(node.accept_block(fixture.a2, now).tip_changed, "retry after reopen commits normally");
        node.verify();
    }
}

void owner_work(const std::filesystem::path& path, const KeyPair& alice, const KeyPair& bob) {
    {
        Node seed(path, params, ChainstateMode::persistent_branches);
        for (std::uint64_t i = 1; i <= 64; ++i)
            seed.accept_block(candidate(seed.chain().tip_header(), alice.owner(), i), now);
    }
    auto node = open_disk(path);
    require(node.balance(bob.owner()) == 0, "authenticated absent owner");
    const auto before = node.chain().selected_counts();
    const auto pending_before = encoded(node.pending());
    PaymentPreparationLimits budget;
    budget.coin_rows = 0;
    const auto pages = [&] {
        return [&, sent = false]() mutable -> std::optional<WatchOwners> {
            if (std::exchange(sent, true)) return std::nullopt;
            const auto owner = bob.owner();
            return WatchOwners(std::span(&owner, 1));
        };
    };
    const auto missing = bob.owner();
    rejects("fixed payment charges the owner absence proof", [&] {
        (void)node.prepare_payment_batches(pages(), missing, alice.owner(), COIN, 1000, budget);
    }, "payment preparation coin-row budget exceeded");
    rejects("rate payment charges the owner absence proof", [&] {
        (void)node.prepare_payment_batches_at_rate(pages(), missing, alice.owner(), COIN, 1000, budget);
    }, "payment preparation coin-row budget exceeded");
    rejects("economical payment charges the owner absence proof", [&] {
        (void)node.prepare_payment_batches_economical(pages(), missing, alice.owner(), COIN,
            EconomicalPaymentPolicy{1000, 2000, 100000, 0, 2, false}, budget);
    }, "payment preparation coin-row budget exceeded");
    budget.coin_rows = 1;
    rejects("fixed payment proves absent funds with exactly one source read", [&] {
        (void)node.prepare_payment_batches(pages(), missing, alice.owner(), COIN, 1000, budget);
    }, "insufficient mature, unreserved funds");
    rejects("rate payment proves absent funds with exactly one source read", [&] {
        (void)node.prepare_payment_batches_at_rate(pages(), missing, alice.owner(), COIN, 1000, budget);
    }, "no exact fee-rate payment found");
    rejects("economical payment proves absent funds with exactly one source read", [&] {
        (void)node.prepare_payment_batches_economical(pages(), missing, alice.owner(), COIN,
            EconomicalPaymentPolicy{1000, 2000, 100000, 0, 2, false}, budget);
    }, "no economical payment found");
    std::vector<Hash> owners;
    for (std::size_t i = 0; i < MAX_WATCH_OWNERS; ++i) {
        Hash owner{};
        owner.front() = 1;
        owner.back() = static_cast<Byte>(i);
        if (owner == alice.owner()) owner[1] = 1;
        owners.push_back(owner);
    }
    const WatchOwners watched(owners);
    require(node.watch_balance(watched).confirmed == 0,
            "all watched absent owners fit the shared authenticated-query budget");
    const auto empty_page = node.watch_utxos(watched, 1);
    require(empty_page.entries.empty() && !empty_page.cursor,
            "watch pagination proves a complete empty owner range without unrelated scans");
    require(node.chain().selected_counts() == before && encoded(node.pending()) == pending_before,
            "budget refusal and absent-owner queries leave selected state and pending pool usable and unchanged");
    node.verify();
}

void reorg_commit_boundary(const std::filesystem::path& base, const Forks& fixture,
                           ChainstateMode mode = ChainstateMode::normal) {
    for (const bool reverse : {false, true}) {
        for (const bool durable : {false, true}) {
            const auto path = base / (std::string(reverse ? "reverse-" : "forward-") +
                                      (durable ? "wal" : "veto"));
            const auto& block = reverse ? fixture.a6 : fixture.b5;
            const auto old_tip = id(reverse ? fixture.b5 : fixture.a4);
            {
                Node seed(path, params, ChainstateMode::persistent_branches);
                for (const auto* next : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4,
                                         &fixture.b2, &fixture.b3, &fixture.b4})
                    seed.accept_block(*next, now);
                if (reverse) {
                    seed.accept_block(fixture.b5, now);
                    seed.accept_block(fixture.a5, now);
                }
            }
            {
                ConnectionCapture capture;
                auto node = open_disk(path, {}, mode);
                const auto& held = node.chain();
                const auto before = held.selected_counts();
                const auto order = arrival_ids(held);
                const auto old_chain = held;
                const auto& pending = node.pending();
                const auto pending_before = encoded(pending);
                if (durable) {
                    WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                    rejects("reorganization WAL acknowledgement fails", [&] { node.accept_block(block, now); });
                    require(hook.calls == 1, "reorganization reached WAL acknowledgement");
                } else {
                    CommitHook hook(capture.get(), true);
                    rejects("reorganization commit veto", [&] { node.accept_block(block, now); });
                    require(hook.calls == 1, "reorganization reached commit veto");
                }
                require(held.tip() == old_tip && held.selected_counts() == before &&
                        arrival_ids(held) == order && !held.contains(id(block)) &&
                        encoded(pending) == pending_before,
                        "failed reorganization publishes neither state counts nor metadata nor pending changes");
                for (std::uint64_t height = 0; height <= old_chain.tip_header().height; ++height)
                    require(held.active_id(height) == old_chain.active_id(height),
                            "failed reorganization preserves every authenticated active binding");
                rejects("ambiguous reorganization requires reopen", [&] { (void)node.chain(); }, "reopen");
                require_closed(capture.get());
            }
            auto reopened = open_disk(path, {}, mode);
            const auto expected = durable ? id(block) : old_tip;
            const auto& state = fixture.states.at(expected);
            require(reopened.chain().tip() == expected &&
                    reopened.chain().selected_counts() == SelectedStateCounts{state.coins.size(), state.transaction_ids.size()},
                    "restart observes the actual durable reorganization outcome");
            Database db(path);
            db.ledger(state);
            require(reopened.accept_block(block, now).added != durable, "reorganization retry is idempotent");
            reopened.verify();
        }
    }
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temp;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        forks_and_wallet(temp.path / "forks", fixture, alice, bob);
        forks_and_wallet(temp.path / "indexed-forks", fixture, alice, bob, ChainstateMode::indexed_metadata);
        corruption(temp.path / "corruption", fixture, alice.owner());
        commit_boundary(temp.path / "commit", fixture);
        owner_work(temp.path / "work", alice, bob);
        reorg_commit_boundary(temp.path / "reorg", fixture);
        reorg_commit_boundary(temp.path / "indexed-reorg", fixture, ChainstateMode::indexed_metadata);
        const auto missing = temp.path / "missing";
        rejects("disk-selected startup cannot initialize a new directory", [&] { (void)open_disk(missing); });
        require(!std::filesystem::exists(missing), "invalid startup leaves missing directory absent");
        rejects("indexed metadata cannot initialize a new directory", [&] {
            Node node(missing, params, ChainstateMode::indexed_metadata);
        });
        require(!std::filesystem::exists(missing), "indexed startup leaves missing directory absent");
        std::cout << "disk selected: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
