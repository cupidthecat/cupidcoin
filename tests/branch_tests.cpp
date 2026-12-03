// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <iostream>

// Count and fail ordinary C++ allocations in this executable only. SQLite and
// OpenSSL retain their C allocators; notification hooks do not execute SQL.
void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace branch_test;

void expected_forks(const std::filesystem::path& directory, const Forks& fixture) {
    std::optional<Coin> retained;
    const auto sequence = fixture.order();
    const std::array<const Block*, 10> selected{&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4,
        &fixture.a4, &fixture.a4, &fixture.a4, &fixture.b5, &fixture.b5, &fixture.a6};
    {
        StoredChain stored(directory);
        Database database(directory);
        for (std::size_t index = 0; index < sequence.size(); ++index) {
            const auto& block = *sequence[index];
            const auto accepted = id(block);
            const auto selected_id = id(*selected[index]);
            const auto& expected = fixture.states.at(selected_id);
            const auto old = stored.chain;
            bool called = false;
            const auto change = stored.add(block, [&](const ChainUpdate& update) {
                called = true;
                chain_is(stored.chain, old, accepted);
                require(update.id == accepted && update.previous_tip == old.tip() &&
                            update.entry.delta == fixture.deltas.at(accepted) &&
                            update.selected_height == selected[index]->header.height &&
                            update.tip_changed == (selected_id != old.tip()),
                        "policy receives the exact candidate delta and prospective selected height");
                fixture.view_is(update.selected_view, expected);
                if (&block == &fixture.b5) {
                    require(update.disconnect == std::vector<Hash>{id(fixture.a4), id(fixture.a3), id(fixture.a2)} &&
                                update.connect == std::vector<Hash>{id(fixture.b2), id(fixture.b3), id(fixture.b4)},
                            "winning branch disconnects tip-first and reconnects ancestor-first");
                    retained = update.selected_view.coin(point(fixture.p, 1));
                    require(retained && retained->height == 3 &&
                                old.ledger().coins.at(point(fixture.p, 1)).height == 2,
                            "same outpoint is replaced when the identical transaction moves to another height");
                }
                if (&block == &fixture.a6) {
                    require(update.disconnect == std::vector<Hash>{id(fixture.b5), id(fixture.b4), id(fixture.b3), id(fixture.b2)} &&
                                update.connect == std::vector<Hash>{id(fixture.a2), id(fixture.a3), id(fixture.a4), id(fixture.a5)},
                            "reverse reorganization uses the complete retained branch");
                    require(update.selected_view.coin(point(fixture.p, 1))->height == 2 &&
                                retained && retained->height == 3,
                            "owned selected results survive a later replacement at the same key");
                }
                require(database.tip() == old.tip(), "external SQL reader sees the old tip before acknowledgement");
            });
            require(called && change.added && change.tip_changed == (selected_id != old.tip()) &&
                        stored.chain.tip() == selected_id && stored.chain.ledger() == expected,
                    "published branch matches independently specified coins and transaction history");
            require(fixture.reference(selected_id) == expected,
                    "full materialized validation agrees with the independently specified branch state");
            require(stored.chain.entry(accepted).delta == fixture.deltas.at(accepted),
                    "retained undo preserves the exact per-block net changes");
            require(!stored.chain.ledger().coins.contains(point(fixture.p)),
                    "created-and-consumed intermediate output never enters the selected UTXO set");
            database.ledger(expected);
            require(database.tip() == selected_id && database.scalar("SELECT count(*) FROM blocks") ==
                        static_cast<sqlite3_int64>(index + 1),
                    "losing and tied bodies persist without changing durable selection");
            require(database.bytes("SELECT undo FROM blocks WHERE id=" + blob(accepted)) ==
                        stored_delta(fixture.deltas.at(accepted)),
                    "stored undo bytes match the independent per-block delta");
            require(encode_block(stored.storage.read_block(accepted, stored.chain.entry(accepted).body_hash)) ==
                        encode_block(block), "each retained branch body remains independently readable");
            stored.storage.with_coin_view(selected_id, [&](const CoinView& view) { fixture.view_is(view, expected); });
        }
        require(retained == fixture.states.at(id(fixture.b5)).coins.at(point(fixture.p, 1)),
                "retained coin does not alias either published ledger");
        retained->height = 99;
        require(stored.chain.ledger().coins.at(point(fixture.p, 1)).height == 2,
                "mutating an owned result cannot change the selected chain");
        bool called = false;
        const auto old = stored.chain;
        const auto known = stored.add(fixture.b5, [&](const ChainUpdate&) { called = true; });
        require(!called && !known.added && !known.tip_changed && stored.chain.ledger() == old.ledger() &&
                    stored.chain.arrival_order() == old.arrival_order(), "known side body remains an exact no-op");
        auto altered = fixture.b5;
        --altered.transactions.front().outputs.front().amount;
        rejects("different body behind a known side header", [&] { stored.add(altered); }, "different body");
        require(database.tip() == old.tip() && stored.chain.ledger() == old.ledger(),
                "altered known body cannot change live or durable selection");
    }
    {
        Node reopened(directory, params);
        require(reopened.loaded_chainstate() && reopened.chain().tip() == id(fixture.a6) &&
                    reopened.chain().ledger() == fixture.states.at(id(fixture.a6)),
                "ordinary reopen recovers all selected metadata replacements and history");
        for (const auto* block : sequence)
            require(reopened.chain().entry(id(*block)).delta == fixture.deltas.at(id(*block)),
                    "reopen retains undo for winning and losing branches");
        reopened.verify();
    }
    Node reindexed(directory, params, ChainstateMode::reindex);
    require(reindexed.chain().ledger() == fixture.states.at(id(fixture.a6)),
            "explicit reindex reproduces the same branch result");
    reindexed.verify();
}

void genesis_forks(const Hash& owner) {
    Chain chain(params);
    const auto genesis = genesis_block(params);
    const auto a1 = candidate(genesis.header, owner, 1);
    const auto a2 = candidate(a1.header, owner, 2);
    chain.add(a1, now);
    chain.add(a2, now);
    auto b1 = a1;
    ++b1.header.timestamp;
    remine(b1);
    const auto b2 = candidate(b1.header, owner, 12, {}, 0, std::vector<Amount>{});
    const auto b3 = candidate(b2.header, owner, 13, {}, 0, std::vector<Amount>{});
    require(transaction_id(b1.transactions.front()) == transaction_id(a1.transactions.front()) && id(b1) != id(a1),
            "genesis fork reuses the exact first coinbase in a distinct block");
    require(!chain.add(b1, now).tip_changed && !chain.add(b2, now).tip_changed,
            "genesis fork loses then ties while retaining its records");
    Ledger expected;
    for (const auto* block : std::array<const Block*, 3>{&b1, &b2, &b3})
        apply_expected(expected, reward_delta(*block));
    chain.add_persistent(b3, now, [&](const ChainUpdate& update) {
        require(update.disconnect == std::vector<Hash>{id(a2), id(a1)} &&
                    update.connect == std::vector<Hash>{id(b1), id(b2)},
                "branch reconstruction can disconnect all the way to configured genesis");
        require(update.selected_view.coin(point(a1.transactions.front())) == coin(a1.transactions.front(), 1) &&
                    update.selected_view.contains_transaction(transaction_id(a1.transactions.front())) &&
                    !update.selected_view.contains_transaction(transaction_id(a2.transactions.front())),
                "identical first coinbase survives while the disconnected suffix history is removed");
    });
    require(chain.ledger() == expected, "genesis reorganization retains exactly its shared coinbase output");

    std::array<Block, 4> empty;
    auto parent = genesis.header;
    for (std::size_t index = 0; index < empty.size(); ++index) {
        empty[index] = candidate(parent, owner, 31 + index, {}, 0, std::vector<Amount>{});
        parent = empty[index].header;
    }
    Ledger history_only;
    for (const auto& block : empty) {
        apply_expected(history_only, reward_delta(block));
        chain.add_persistent(block, now, [&](const ChainUpdate& update) {
            if (update.tip_changed) {
                require(!update.selected_view.empty() && !update.selected_view.coin(point(a1.transactions.front())),
                        "coinless selected branch remains nonempty because its coinbase history survives");
                for (const auto& transaction : history_only.transaction_ids)
                    require(update.selected_view.contains_transaction(transaction), "empty rewards still add history");
                require(!update.selected_view.contains_transaction(transaction_id(a1.transactions.front())),
                        "a second genesis reorganization removes the formerly shared identifier");
            }
        });
    }
    require(chain.ledger() == history_only && history_only.coins.empty() && history_only.transaction_ids.size() == 4,
            "genesis rollback and reconnection keep exact independent coin and history cardinalities");
}

void node_recovery(const std::filesystem::path& directory, const Forks& fixture, const Hash& owner) {
    {
        Node node(directory, params);
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
            node.accept_block(*block, now);
        node.submit(fixture.t);
        const auto file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4}) {
            require(!node.accept_block(*block, now).tip_changed, "losing and tied branches leave Node selection unchanged");
            pending_is(node.pending(), {transaction_id(fixture.t)});
            require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == file,
                    "losing branches do not rewrite the pending file");
        }
        require(node.accept_block(fixture.b5, now).tip_changed, "stored side branch can later win");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        require(node.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "Node publishes height replacements and recovered confirmed inputs together");
        node.verify();
    }
    {
        Node node(directory, params);
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        require(!node.accept_block(fixture.a5, now).tip_changed && node.accept_block(fixture.a6, now).tip_changed,
                "reopened original branch can tie and win back selection");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.z)});
        require(node.chain().ledger() == fixture.states.at(id(fixture.a6)) &&
                    node.chain().ledger().coins.at(point(fixture.q)).height == 2,
                "reverse reorganization restores the exact old-height input for a recovered payment");
        Database database(directory);
        database.ledger(fixture.states.at(id(fixture.a6)));
        node.verify();
    }
    {
        Node node(directory, params);
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.z)});
        const auto mined = node.mine(owner, now);
        require(mined.transactions.size() == 3 && transaction_id(mined.transactions[1]) == transaction_id(fixture.z) &&
                    transaction_id(mined.transactions[2]) == transaction_id(fixture.t),
                "recovered payments remain mineable in the existing fee-rate order");
        auto expected = fixture.states.at(id(fixture.a6));
        expected.coins.erase(point(fixture.funding.transactions.front(), 2));
        expected.coins.erase(point(fixture.q));
        expected.coins.emplace(point(fixture.t), coin(fixture.t, 7));
        expected.coins.emplace(point(fixture.z), coin(fixture.z, 7));
        expected.transaction_ids.insert(transaction_id(fixture.t));
        expected.transaction_ids.insert(transaction_id(fixture.z));
        apply_expected(expected, reward_delta(mined));
        require(mined.transactions.front().outputs.front().amount == 50 * COIN + 11'000 &&
                    node.chain().ledger() == expected && node.pending().empty(),
                "mining conserves both recovered fees and the explicitly specified selected coins");
        Database database(directory);
        database.ledger(expected);
        node.verify();
    }
    Node reopened(directory, params);
    require(reopened.pending().empty() && reopened.chain().tip_header().height == 7,
            "successful recovered-payment mining survives another restart");
    reopened.verify();
}

void invalid_and_callback_failures(const Forks& fixture, const KeyPair& bob) {
    auto chain = fixture.before_win();
    const auto old = chain;
    const auto rejected = [&](const Block& block, std::string_view reason = {}) {
        bool called = false;
        rejects("invalid side candidate", [&] {
            chain.add_persistent(block, now, [&](const ChainUpdate&) { called = true; });
        }, reason);
        require(!called, "invalid side candidate never reaches persistence");
        chain_is(chain, old, id(block));
    };
    auto late = fixture.b3;
    late.transactions.back().inputs.front().signature.front() ^= 1;
    remine(late);
    rejected(late, "signature");
    auto forward = fixture.b3;
    std::swap(forward.transactions[1], forward.transactions[2]);
    remine(forward);
    rejected(forward, "missing or spent");
    auto duplicate = fixture.b3;
    duplicate.transactions.push_back(fixture.p);
    remine(duplicate);
    rejected(duplicate, "duplicate transaction");
    auto current_reward = fixture.b3;
    current_reward.transactions.push_back(spend(point(current_reward.transactions.front()),
        coin(current_reward.transactions.front(), 3), bob, bob.owner(), 1000));
    remine(current_reward);
    rejected(current_reward, "missing or spent");

    bool reached = false;
    rejects("callback failure after complete branch preparation", [&] {
        chain.add_persistent(fixture.b5, now, [&](const ChainUpdate& update) {
            reached = true;
            fixture.view_is(update.selected_view, fixture.states.at(id(fixture.b5)));
            throw Error("injected branch policy failure");
        });
    }, "injected branch policy failure");
    require(reached, "valid branch reaches its policy callback before publication");
    chain_is(chain, old, id(fixture.b5));
    struct PolicyFailure {};
    bool preserved = false;
    try {
        chain.add_persistent(fixture.b5, now, [](const ChainUpdate&) { throw PolicyFailure{}; });
    } catch (const PolicyFailure&) { preserved = true; }
    require(preserved, "non-Error policy exception retains its original type");
    chain_is(chain, old, id(fixture.b5));
    require(chain.add(fixture.b5, now).tip_changed && chain.ledger() == fixture.states.at(id(fixture.b5)),
            "same chain retries a branch after discarded speculative state");
}

void inactive_delta_preconditions(const Forks& fixture) {
    const auto valid = fixture.before_win();
    auto wrong = fixture.deltas.at(id(fixture.b3));
    ++wrong.spent.begin()->second.output.amount;
    Chain restored(params);
    restored.restore_cached([&](const CachedBlockConsumer& consume) {
        for (const auto& block_id : valid.arrival_order()) {
            const auto& entry = valid.entry(block_id);
            consume(CachedBlock{fixture.bodies.at(block_id), entry.work,
                block_id == id(fixture.b3) ? wrong : entry.delta});
        }
    }, valid.tip(), valid.ledger());
    const auto old = restored;
    auto bad_header = fixture.b5;
    bad_header.header.network ^= 1;
    bool called = false;
    rejects("invalid header precedes inactive undo reconstruction", [&] {
        restored.add_persistent(bad_header, now, [&](const ChainUpdate&) { called = true; });
    }, "wrong network");
    require(!called, "invalid header does not reach policy");
    chain_is(restored, old, id(bad_header));
    rejects("inactive cached undo must match the reconstructed parent coin", [&] {
        restored.add_persistent(fixture.b5, now, [&](const ChainUpdate&) { called = true; });
    });
    require(!called, "bad inactive delta is rejected before policy or publication");
    chain_is(restored, old, id(fixture.b5));
}

void chain_allocation_sweep(const Forks& fixture) {
    const auto old = fixture.before_win();
    bool complete = false;
    std::size_t failures = 0;
    for (std::size_t budget = 0; budget < 4096; ++budget) {
        auto trial = old;
        bool reached = false, failed = false;
        std::optional<Coin> retained;
        try {
            allocation_fault::Scope scope(budget);
            trial.add_persistent(fixture.b5, now, [&](const ChainUpdate& update) {
                fixture.view_is(update.selected_view, fixture.states.at(id(fixture.b5)));
                retained = update.selected_view.coin(point(fixture.p, 1));
                reached = true;
                allocation_fault::enabled = true;
                allocation_fault::remaining = 0;
            });
        } catch (const std::bad_alloc&) { failed = true; }
        if (failed) {
            ++failures;
            require(!reached, "all branch allocation failures precede acknowledgement");
            chain_is(trial, old, id(fixture.b5));
        } else {
            require(reached && retained && retained->height == 3 && trial.tip() == id(fixture.b5) &&
                        trial.ledger() == fixture.states.at(id(fixture.b5)) &&
                        trial.entry(id(fixture.b5)).delta == fixture.deltas.at(id(fixture.b5)),
                    "successful branch publication allocates nothing after its callback acknowledges");
            complete = true;
            break;
        }
    }
    require(complete && failures != 0, "bounded sweep covers branch preparation and its successful publication");
    std::cout << "branch: " << failures << " Chain prepublication allocation failures checked\n";
}

void stored_policy_failure(const std::filesystem::path& directory, const Forks& fixture) {
    ConnectionCapture capture;
    StoredChain stored(directory);
    for (const auto* block : fixture.order()) {
        if (block == &fixture.b5) break;
        stored.add(*block);
    }
    const auto old = stored.chain;
    Database database(directory);
    SqlAudit audit(capture.get());
    bool reached = false;
    rejects("stored branch policy failure", [&] {
        stored.add(fixture.b5, [&](const ChainUpdate& update) {
            reached = true;
            fixture.view_is(update.selected_view, fixture.states.at(id(fixture.b5)));
            throw Error("injected stored branch policy failure");
        });
    }, "injected stored branch policy failure");
    audit.stop();
    require(reached && audit.begins == 1 && audit.writes == 1 && audit.commits == 0 && audit.rollbacks == 1 &&
                audit.validation_coin_reads > 0 && audit.validation_history_reads > 0 &&
                audit.selected_reads > 0 && audit.exact_write,
            "parent and policy read the owned write transaction and a failed callback rolls back all changes");
    chain_is(stored.chain, old, id(fixture.b5));
    database.ledger(old.ledger());
    require(database.tip() == old.tip() && database.scalar("SELECT count(*) FROM blocks") == 7,
            "policy failure stores no candidate record or prospective selected state");
    require_closed(capture.get());
    require(stored.add(fixture.b5).tip_changed, "store remains retryable after a precommit policy failure");
    database.ledger(fixture.states.at(id(fixture.b5)));
}

void fork_parent_reads(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    for (std::string_view fault : {"undo", "spend", "history", "checksum"}) {
        const auto path = directory / fault;
        ConnectionCapture capture;
        StoredChain stored(path);
        const auto funding = candidate(stored.chain.tip_header(), alice.owner(), 1);
        stored.add(funding);
        const auto active = candidate(funding.header, alice.owner(), 2);
        stored.add(active);
        const auto& reward = funding.transactions.front();
        const auto payment = spend(point(reward), coin(reward, 1), alice, bob.owner(), 1000);
        const auto side = candidate(funding.header, bob.owner(), 3, {payment}, 1000);
        const auto changed = point(fault == "undo" ? active.transactions.front() : reward);
        const auto original = stored.chain.ledger().coins.at(changed);
        Database writer(path);
        if (fault == "history") {
            writer.execute("INSERT INTO transaction_ids(id) VALUES(" + blob(transaction_id(payment)) + ")");
        } else if (fault == "checksum") {
            writer.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + blob(stored_point(changed)));
        } else {
            auto damaged = original;
            --damaged.output.amount;
            writer.put_coin(changed, damaged);
        }
        SqlAudit audit(capture.get());
        operational_rejection("fork restoration and ordinary inputs must read their stored base", [&] {
            stored.add(side);
        });
        audit.stop();
        require(audit.validation_coin_reads > 0 && audit.exact_write && audit.rollbacks == 1 &&
                audit.writes == 0 && audit.commits == 0 && writer.tip() == id(active) &&
                !stored.chain.contains(id(side)) && writer.scalar("SELECT count(*) FROM blocks") == 2,
                "the equal-work side block is rejected before any candidate is recorded");
        require_closed(capture.get());
        if (fault == "checksum") {
            writer.put_coin(changed, original);
            const auto retry = stored.add(side);
            require(retry.added && !retry.tip_changed && writer.tip() == id(active),
                    "retry after repair records the equal-work branch and preserves selection");
        } else {
            rejects("fork parent disagreement requires reopen", [&] { stored.storage.require_usable(); }, "reopen");
        }
    }
}

void fork_selected_reads(const std::filesystem::path& path, const KeyPair& alice, const KeyPair& bob) {
    ConnectionCapture capture;
    StoredChain stored(path);
    const auto common = candidate(stored.chain.tip_header(), alice.owner(), 1);
    stored.add(common);
    const auto active = candidate(common.header, alice.owner(), 2);
    stored.add(active);
    const auto side = candidate(common.header, bob.owner(), 3);
    require(!stored.add(side).tip_changed, "equal-work sibling is retained");
    const auto winner = candidate(side.header, bob.owner(), 4);
    const auto point_in_common = point(common.transactions.front());
    const auto old = stored.chain.ledger();
    Database writer(capture.get());
    Database observer(path);
    bool reached = false;
    operational_rejection("selected policy checks untouched disk rows against the independent mirror", [&] {
        stored.add(winner, [&](const ChainUpdate& update) {
            require(writer.tip() == id(winner) && observer.tip() == id(active),
                    "only the owning connection sees the prospective fork during policy preparation");
            auto changed = old.coins.at(point_in_common);
            --changed.output.amount;
            writer.put_coin(point_in_common, changed);
            reached = true;
            (void)update.selected_view.coin(point_in_common);
        });
    });
    require(reached && stored.chain.tip() == id(active) && !stored.chain.contains(id(winner)) &&
            observer.tip() == id(active) && observer.scalar("SELECT count(*) FROM blocks") == 3,
            "selected-state disagreement rolls back the winning branch");
    observer.ledger(old);
    rejects("selected fork disagreement requires reopen", [&] { stored.storage.require_usable(); }, "reopen");
    require_closed(capture.get());
}

struct BaseReads {
    std::size_t coins = 0;
    std::size_t history = 0;
    bool operator==(const BaseReads&) const = default;
    static int count(unsigned, void* context, void* statement, void*) noexcept {
        const char* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        auto& reads = *static_cast<BaseReads*>(context);
        const std::string_view text(sql);
        if (text == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") ++reads.coins;
        if (text == "SELECT id FROM transaction_ids WHERE id=?1") ++reads.history;
        return 0;
    }
};

void fork_lookup_cost(const std::filesystem::path& base, const Hash& owner) {
    for (const auto depth : {8U, 32U}) {
        std::optional<std::pair<BaseReads, BaseReads>> reference;
        for (const auto outputs : {1U, 128U}) {
            ConnectionCapture capture;
            BaseReads reads;
            StoredChain stored(base / (std::to_string(depth) + "-" + std::to_string(outputs)));
            for (unsigned i = 0; i < 8; ++i)
                stored.add(candidate(stored.chain.tip_header(), owner, 0, {}, 0, std::vector<Amount>(outputs, 1)));
            auto alternate = stored.chain.tip_header();
            for (unsigned i = 0; i < depth; ++i) stored.add(candidate(stored.chain.tip_header(), owner, 1));
            require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, BaseReads::count, &reads) == SQLITE_OK,
                    "observe persistent base queries");
            for (unsigned i = 0; i < depth; ++i) {
                const auto block = candidate(alternate, owner, 2);
                require(!stored.add(block).tip_changed, "shorter and equal-work branches preserve selection");
                alternate = block.header;
            }
            const auto losing = reads;
            reads = {};
            require(stored.add(candidate(alternate, owner, 2)).tip_changed, "the next competing block wins");
            sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
            require(losing.coins > 0 && losing.history > 0 && reads.coins > 0 && reads.history > 0,
                    "fork imports query both persistent coins and transaction history");
            require(losing.coins <= depth * 5 && losing.history <= depth * 5,
                    "consecutive losing branches reuse checked prefix work");
            const auto result = std::pair{losing, reads};
            if (reference) require(result == *reference, "unrelated UTXOs do not add fork base lookups");
            reference = result;
            std::cout << "fork depth " << depth << ", common outputs " << 8 * outputs
                      << ", losing coin/history reads " << losing.coins << "/" << losing.history
                      << ", winner " << reads.coins << "/" << reads.history << '\n';
        }
    }
}

void warmed_fork_parent_reads(const std::filesystem::path& base, const Forks& fixture) {
    for (const auto* fault : {"other-coin", "same-coin", "other-history", "checksum"}) {
        const auto path = base / fault;
        ConnectionCapture capture;
        StoredChain stored(path);
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4, &fixture.b2})
            stored.add(*block);
        // The earlier side block already reconstructed this selected output.
        const auto changed = point(fixture.a4.transactions.front());
        const auto original = stored.chain.ledger().coins.at(changed);
        Database external(path);
        Database same(capture.get());
        auto& writer = std::string_view(fault) == "same-coin" ? same : external;
        if (std::string_view(fault) == "other-history") {
            writer.execute("DELETE FROM transaction_ids WHERE id=" + blob(changed.txid));
        } else if (std::string_view(fault) == "checksum") {
            writer.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + blob(stored_point(changed)));
        } else {
            auto damaged = original;
            --damaged.output.amount;
            writer.put_coin(changed, damaged);
        }
        operational_rejection("a previously checked prefix must not hide stored changes", [&] {
            stored.add(fixture.b3);
        });
        require(!stored.chain.contains(id(fixture.b3)) && external.tip() == id(fixture.a4) &&
                    external.scalar("SELECT count(*) FROM blocks") == 5,
                "the damaged base cannot publish a subsequent losing block");
        require_closed(capture.get());
        if (std::string_view(fault) == "checksum") {
            external.put_coin(changed, original);
            require(stored.add(fixture.b3).added, "a repaired checksum permits fresh branch reconstruction");
        }
    }
}

BaseReads counted_add(StoredChain& stored, sqlite3* database, const Block& block) {
    BaseReads reads;
    require(sqlite3_trace_v2(database, SQLITE_TRACE_STMT, BaseReads::count, &reads) == SQLITE_OK,
            "observe branch reconstruction reads");
    try {
        require(stored.add(block).added, "candidate is retained");
    } catch (...) {
        sqlite3_trace_v2(database, 0, nullptr, nullptr);
        throw;
    }
    sqlite3_trace_v2(database, 0, nullptr, nullptr);
    return reads;
}

void fork_reuse_invalidation(const std::filesystem::path& base, const Forks& fixture) {
    BaseReads warm;
    for (const auto* mode : {"warm", "rollback", "replacement", "failed-policy"}) {
        ConnectionCapture capture;
        StoredChain stored(base / mode);
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4, &fixture.b2})
            stored.add(*block);
        const std::string_view action(mode);
        if (action == "rollback") {
            Database writer(capture.get());
            writer.execute("BEGIN IMMEDIATE");
            writer.execute("UPDATE coins SET checksum=zeroblob(48)");
            writer.execute("ROLLBACK");
        } else if (action == "replacement") {
            const Chain copy = stored.chain;
            stored.chain = copy;
        } else if (action == "failed-policy") {
            const auto old = stored.chain;
            rejects("failed losing-block policy", [&] {
                stored.add(fixture.b3, [](const ChainUpdate&) { throw Error("injected losing policy"); });
            }, "injected losing policy");
            chain_is(stored.chain, old, id(fixture.b3));
        }
        const auto reads = counted_add(stored, capture.get(), fixture.b3);
        if (action == "warm") warm = reads;
        else require(reads.coins > warm.coins && reads.history > warm.history,
                     "changed connection, replaced chain or failed import discards the checked prefix");
        require(stored.chain.entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)),
                "retained payment delta is independent of prefix reuse");
        const auto sibling = candidate(fixture.b2.header, fixture.a2.transactions.front().outputs.front().owner, 99);
        require(!stored.add(sibling).tip_changed, "competing sibling is retained without selection");
        require(!stored.add(fixture.b4).tip_changed && stored.chain.entry(id(fixture.b4)).delta ==
                    fixture.deltas.at(id(fixture.b4)), "switching back to a sibling resolves the signed spend correctly");
        require(stored.add(fixture.b5).tip_changed && stored.chain.ledger() == fixture.states.at(id(fixture.b5)),
                "winning reorganization matches the independent ledger after cache churn");
        Database database(base / mode);
        database.ledger(fixture.states.at(id(fixture.b5)));
    }
}

void fork_reuse_limit(const std::filesystem::path& path, const Hash& owner) {
    constexpr unsigned depth = 20;
    const std::vector<Amount> outputs(128, 1);
    BlockHeader alternate;
    BaseReads initial, warm, cold_after_restart;
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        stored.add(candidate(stored.chain.tip_header(), owner, 0));
        alternate = stored.chain.tip_header();
        for (unsigned i = 0; i < depth; ++i)
            stored.add(candidate(stored.chain.tip_header(), owner, 1, {}, 0, outputs));
        auto first = candidate(alternate, owner, 2, {}, 0, outputs);
        initial = counted_add(stored, capture.get(), first);
        auto second = candidate(first.header, owner, 2, {}, 0, outputs);
        warm = counted_add(stored, capture.get(), second);
        alternate = second.header;
        require(initial.coins > warm.coins * 4, "small enough fork prefix is reused");
    }
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        auto third = candidate(alternate, owner, 2, {}, 0, outputs);
        cold_after_restart = counted_add(stored, capture.get(), third);
        require(cold_after_restart.coins >= initial.coins, "ordinary reopen starts without a retained overlay");
        alternate = third.header;
        bool evicted = false;
        for (unsigned i = 3; i < depth; ++i) {
            const auto block = candidate(alternate, owner, 2, {}, 0, outputs);
            const auto reads = counted_add(stored, capture.get(), block);
            if (reads.coins >= initial.coins) evicted = true;
            require(stored.chain.tip_header().height == depth + 1, "losing or tied block preserves the selected height");
            alternate = block.header;
        }
        require(evicted, "oversize overlay falls back to uncached reconstruction");
        const auto winner = candidate(alternate, owner, 2);
        require(stored.add(winner).tip_changed, "oversize fork still wins under the ordinary consensus rule");
        Database database(path);
        database.ledger(stored.chain.ledger());
        std::cout << "fork retention: first/warm/reopen coin reads " << initial.coins << '/'
                  << warm.coins << '/' << cold_after_restart.coins << ", oversize fallback observed\n";
    }
}

void warm_losing_read_failures(const std::filesystem::path& base, const Forks& fixture) {
    for (const bool history : {false, true}) {
        const auto directory = base / (history ? "history" : "coin");
        ConnectionCapture capture;
        Node node(directory, params);
        fixture.before_losing(node);
        const Snapshot old(node);
        Database owned(capture.get());
        Database observer(directory);
        const auto version = owned.scalar("PRAGMA data_version");
        const auto changes = sqlite3_total_changes64(capture.get());
        // B2 disconnected P and its funding spend from the selected A branch.
        // B3 requests both cached keys again when validating the same P payment.
        const auto query = history ?
            "SELECT id FROM transaction_ids WHERE id=" + blob(transaction_id(fixture.p)) :
            "SELECT outpoint,value,checksum FROM coins WHERE outpoint=" +
                blob(stored_point(point(fixture.funding.transactions.front())));
        SqlAudit audit(capture.get());
        PointReadInterruption fault(capture.get(), query);
        operational_rejection("a requested cached base key propagates its SQL read failure", [&] {
            node.accept_block(fixture.b3, now);
        });
        fault.stop();
        audit.stop();
        require(fault.calls == 1 && !fault.expansion_failed && audit.begins == 1 &&
                    audit.writes == 0 && audit.commits == 0,
                "the exact cached-key query fails before any losing block is written");
        require(owned.scalar("PRAGMA data_version") == version &&
                    sqlite3_total_changes64(capture.get()) == changes,
                "read interruption does not invalidate reuse through either SQLite change counter");
        require_closed(capture.get());
        old.unchanged(node.chain(), node.pending(), directory, id(fixture.b3));
        require(observer.tip() == id(fixture.a4) && observer.scalar("SELECT count(*) FROM blocks") == 5,
                "failed cached-key lookup leaves every accepted block durable and the candidate absent");
        observer.ledger(old.chain.ledger());
        const auto retried = node.accept_block(fixture.b3, now);
        require(retried.added && !retried.tip_changed &&
                    node.chain().entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)),
                "the discarded warm overlay can be reconstructed for a valid losing-block retry");
        require(!node.accept_block(fixture.b4, now).tip_changed &&
                    node.accept_block(fixture.b5, now).tip_changed &&
                    node.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "recovered cached-key reads preserve the later signed spend and winning branch");
        node.verify();
    }
}

void warm_losing_commit_failures(const std::filesystem::path& base, const Forks& fixture) {
    for (const bool after_commit : {false, true}) {
        const auto directory = base / (after_commit ? "wal-acknowledgement" : "commit-veto");
        {
            ConnectionCapture capture;
            Node node(directory, params);
            fixture.before_losing(node);
            const auto& held_chain = node.chain();
            const auto& held_pending = node.pending();
            const Snapshot old(node);
            std::size_t reached = 0;
            if (after_commit) {
                WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                rejects("warm losing-block WAL acknowledgement failure", [&] {
                    node.accept_block(fixture.b3, now);
                });
                reached = hook.calls;
            } else {
                CommitHook hook(capture.get(), true);
                rejects("warm losing-block COMMIT veto", [&] { node.accept_block(fixture.b3, now); });
                reached = hook.calls;
            }
            require(reached == 1, "warm losing candidate reaches the intended commit boundary");
            old.unchanged(held_chain, held_pending, directory, id(fixture.b3));
            require_closed(capture.get());
            rejects("failed losing acknowledgement prevents chain access", [&] { (void)node.chain(); }, "reopen");
            rejects("failed losing acknowledgement prevents pending access", [&] { (void)node.pending(); }, "reopen");
            rejects("known side-block retry cannot bypass uncertain storage", [&] {
                node.accept_block(fixture.b2, now);
            }, "reopen");
            Database database(directory);
            require(database.tip() == id(fixture.a4) && database.scalar("SELECT count(*) FROM blocks") ==
                        (after_commit ? 6 : 5),
                    "both failures preserve selection while only failed acknowledgement may retain the candidate");
            database.ledger(old.chain.ledger());
            if (after_commit) {
                require(database.bytes("SELECT body FROM blocks WHERE id=" + blob(id(fixture.b3))) ==
                            encode_block(fixture.b3) &&
                            database.bytes("SELECT undo FROM blocks WHERE id=" + blob(id(fixture.b3))) ==
                                stored_delta(fixture.deltas.at(id(fixture.b3))),
                        "the unacknowledged losing body and undo are complete in SQLite");
            }
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == id(fixture.a4) &&
                    reopened.chain().ledger() == fixture.states.at(id(fixture.a4)) &&
                    reopened.chain().contains(id(fixture.b3)) == after_commit,
                "restart recovers the exact durable losing-branch outcome");
        pending_is(reopened.pending(), {transaction_id(fixture.t)});
        const auto retried = reopened.accept_block(fixture.b3, now);
        require(retried.added == !after_commit && !retried.tip_changed &&
                    reopened.chain().entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)),
                "losing retry distinguishes a persisted candidate from a vetoed commit");
        require(!reopened.accept_block(fixture.b4, now).tip_changed &&
                    reopened.accept_block(fixture.b5, now).tip_changed &&
                    reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "reopened losing branch still reorganizes to the independently specified ledger");
        pending_is(reopened.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        reopened.verify();
    }
}

void warm_losing_allocation_sweep(const std::filesystem::path& base, const Forks& fixture) {
    const auto source = base / "closed-source";
    {
        Node node(source, params);
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
            node.accept_block(*block, now);
        node.submit(fixture.t);
    }
    bool acknowledged = false;
    std::size_t failures = 0;
    for (std::size_t budget = 0; budget < 4096 && !acknowledged; ++budget) {
        const auto directory = base / ("trial-" + std::to_string(budget));
        std::filesystem::copy(source, directory, std::filesystem::copy_options::recursive);
        {
            ConnectionCapture capture;
            Node node(directory, params);
            // Reopening never warms reuse. Accept B2 in this same live instance.
            const auto warm = node.accept_block(fixture.b2, now);
            require(warm.added && !warm.tip_changed, "allocation trial starts with a live losing-parent overlay");
            const Snapshot old(node);
            WalHook hook(capture.get(), WalAction::deny_allocation);
            bool failed = false;
            ChainChange result;
            {
                allocation_fault::Scope scope(budget);
                try { result = node.accept_block(fixture.b3, now); }
                catch (const std::bad_alloc&) { failed = true; }
            }
            hook.stop();
            acknowledged = hook.calls == 1;
            require(hook.calls <= 1 && failed != acknowledged,
                    "every warm allocation trial either fails before commit or publishes without further allocation");
            require_closed(capture.get());
            Database database(directory);
            if (acknowledged) {
                require(result.added && !result.tip_changed && node.chain().tip() == old.chain.tip() &&
                            node.chain().ledger() == old.chain.ledger() &&
                            node.chain().arrival_order().size() == old.chain.arrival_order().size() + 1 &&
                            node.chain().entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)),
                        "acknowledged losing publication installs its complete entry without changing selection");
                require(encoded(node.pending()) == old.pending &&
                            read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old.file,
                        "losing publication needs no pending-state allocation or file write");
            } else {
                ++failures;
                old.unchanged(node.chain(), node.pending(), directory, id(fixture.b3));
            }
            require(database.tip() == id(fixture.a4) && database.scalar("SELECT count(*) FROM blocks") ==
                        (acknowledged ? 6 : 5),
                    "warm allocation failure has one complete durable losing-branch outcome");
            database.ledger(old.chain.ledger());
            const auto retried = node.accept_block(fixture.b3, now);
            require(retried.added == !acknowledged && !retried.tip_changed &&
                        node.chain().entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)),
                    "every failed warm allocation permits exact retry without duplicate publication");
            const auto next = node.accept_block(fixture.b4, now);
            require(next.added && !next.tip_changed &&
                        node.chain().entry(id(fixture.b4)).delta == fixture.deltas.at(id(fixture.b4)),
                    "the next signed spend validates after failed or acknowledged cache publication");
            pending_is(node.pending(), {transaction_id(fixture.t)});
        }
        {
            Node reopened(directory, params);
            require(reopened.chain().tip() == id(fixture.a4) &&
                        reopened.chain().ledger() == fixture.states.at(id(fixture.a4)) &&
                        reopened.chain().entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)) &&
                        reopened.chain().entry(id(fixture.b4)).delta == fixture.deltas.at(id(fixture.b4)),
                    "each allocation trial reopens with both exact losing-block deltas");
            pending_is(reopened.pending(), {transaction_id(fixture.t)});
            if (acknowledged) reopened.verify();
        }
        std::filesystem::remove_all(directory);
    }
    require(acknowledged && failures != 0, "warm losing sweep reaches acknowledgement after testing allocation failures");
    std::cout << "warm losing branch: " << failures << " precommit allocation failures checked\n";
}

void warm_losing_failures(const std::filesystem::path& base, const Forks& fixture) {
    warm_losing_read_failures(base / "reads", fixture);
    warm_losing_commit_failures(base / "commit", fixture);
    warm_losing_allocation_sweep(base / "allocation", fixture);
}

void disconnected_body_failure(const std::filesystem::path& directory, const Forks& fixture) {
    {
        ConnectionCapture capture;
        Node node(directory, params);
        fixture.before_win(node);
        const Snapshot old(node);
        Database database(directory);
        const auto original = node.chain().entry(id(fixture.a2)).body_hash;
        database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE id=" + blob(id(fixture.a2)));
        SqlAudit audit(capture.get());
        rejects("winning branch checks disconnected bodies before commit", [&] {
            node.accept_block(fixture.b5, now);
        }, "block checksum");
        audit.stop();
        old.unchanged(node.chain(), node.pending(), directory, id(fixture.b5));
        require(audit.begins == 1 && audit.writes == 1 && audit.commits == 0 && audit.rollbacks == 1 &&
                    database.tip() == old.chain.tip() &&
                    database.scalar("SELECT count(*) FROM blocks") == 7,
                "failed disconnected-body read rolls back the staged branch and selected state");
        database.ledger(old.chain.ledger());
        database.execute("UPDATE blocks SET body_hash=" + blob(original) + " WHERE id=" + blob(id(fixture.a2)));
        require(node.accept_block(fixture.b5, now).tip_changed,
                "same node retries the winning branch after the damaged body checksum is repaired");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        node.verify();
    }
    Node reopened(directory, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
            "body-failure retry persists the complete replacement ledger");
    pending_is(reopened.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
    reopened.verify();
}

void cached_delta_repair(const std::filesystem::path& directory, const Forks& fixture) {
    {
        Node node(directory, params);
        fixture.before_win(node);
    }
    auto wrong = fixture.deltas.at(id(fixture.b3));
    ++wrong.spent.begin()->second.output.amount;
    {
        Database database(directory);
        const auto body_id = id(fixture.b3);
        const auto undo = stored_delta(wrong);
        const auto work = database.bytes("SELECT work FROM blocks WHERE id=" + blob(body_id));
        Bytes transcript(body_id.begin(), body_id.end());
        transcript.insert(transcript.end(), work.begin(), work.end());
        transcript.insert(transcript.end(), undo.begin(), undo.end());
        const auto checksum = tagged_hash("CupidCoin/chainstate-record/v1", transcript);
        database.execute("UPDATE blocks SET undo=" + blob(undo) + ",state_hash=" + blob(checksum) +
                         " WHERE id=" + blob(body_id));
    }
    {
        Node reopened(directory, params);
        const Snapshot old(reopened);
        require(reopened.chain().entry(id(fixture.b3)).delta == wrong,
                "locally cached inactive undo reaches reconstruction with its well-formed wrong coin value");
        rejects("cached inactive undo cannot drive a branch extension", [&] {
            reopened.accept_block(fixture.b5, now);
        });
        old.unchanged(reopened.chain(), reopened.pending(), directory, id(fixture.b5));
        rejects("full verification detects the inactive undo disagreement", [&] { reopened.verify(); }, "delta");
        Database database(directory);
        database.ledger(old.chain.ledger());
        require(database.tip() == old.chain.tip() && database.scalar("SELECT count(*) FROM blocks") == 7,
                "invalid cached branch does not alter selected SQL state");
    }
    {
        Node reindexed(directory, params, ChainstateMode::reindex);
        require(reindexed.chain().entry(id(fixture.b3)).delta == fixture.deltas.at(id(fixture.b3)),
                "reindex repairs derived inactive undo from independently validated bodies");
        require(reindexed.accept_block(fixture.b5, now).tip_changed &&
                    reindexed.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "repaired branch becomes usable without changing transaction or work rules");
        pending_is(reindexed.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        reindexed.verify();
    }
    Node reopened(directory, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
            "repaired undo and subsequent branch publication survive ordinary restart");
    reopened.verify();
}

void commit_failure_boundaries(const std::filesystem::path& base, const Forks& fixture) {
    for (const bool after_commit : {false, true}) {
        const auto directory = base / (after_commit ? "wal-acknowledgement" : "commit-veto");
        {
            ConnectionCapture capture;
            Node node(directory, params);
            fixture.before_win(node);
            const auto& held_chain = node.chain();
            const auto& held_pending = node.pending();
            const Snapshot old(node);
            std::size_t reached = 0;
            if (after_commit) {
                WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                rejects("postcommit branch WAL error", [&] { node.accept_block(fixture.b5, now); });
                reached = hook.calls;
            } else {
                CommitHook hook(capture.get(), true);
                rejects("vetoed branch COMMIT", [&] { node.accept_block(fixture.b5, now); });
                reached = hook.calls;
            }
            require(reached == 1, "actual SQLite commit notification reaches the selected failure boundary");
            old.unchanged(held_chain, held_pending, directory, id(fixture.b5));
            rejects("failed acknowledgement requires reopening chain access", [&] { (void)node.chain(); }, "reopen");
            rejects("failed acknowledgement requires reopening pending access", [&] { (void)node.pending(); }, "reopen");
            rejects("known-body retry cannot bypass unavailable storage", [&] { node.accept_block(fixture.a4, now); }, "reopen");
            Database database(directory);
            const auto selected = after_commit ? id(fixture.b5) : id(fixture.a4);
            require(database.tip() == selected && database.scalar("SELECT count(*) FROM blocks") == (after_commit ? 8 : 7),
                    "independent reader distinguishes committed WAL error from vetoed old state");
            database.ledger(fixture.states.at(selected));
        }
        Node reopened(directory, params);
        require(reopened.chain().tip() == (after_commit ? id(fixture.b5) : id(fixture.a4)),
                "reopen follows SQLite's complete old or new branch outcome");
        pending_is(reopened.pending(), {transaction_id(fixture.t)});
        if (after_commit) {
            require(!reopened.accept_block(fixture.b5, now).added,
                    "recovered committed body retains the known-block no-op behavior");
            require(reopened.submit(fixture.s) == transaction_id(fixture.s),
                    "disconnected payment can be rebroadcast after unacknowledged publication");
        } else {
            require(reopened.accept_block(fixture.b5, now).tip_changed,
                    "vetoed branch can be retried after recovery");
        }
        pending_is(reopened.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        reopened.verify();
    }
}

void publication_after_acknowledgement(const std::filesystem::path& base, const Forks& fixture) {
    {
        ConnectionCapture capture;
        StoredChain stored(base / "chain");
        for (const auto* block : fixture.order()) {
            if (block == &fixture.b5) break;
            stored.add(*block);
        }
        WalHook hook(capture.get(), WalAction::deny_allocation);
        bool failed = false;
        ChainChange result;
        {
            allocation_fault::Scope scope;
            try { result = stored.add(fixture.b5); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        hook.stop();
        require(hook.calls == 1 && !failed && result.added && result.tip_changed &&
                    stored.chain.tip() == id(fixture.b5) && stored.chain.ledger() == fixture.states.at(id(fixture.b5)) &&
                    stored.chain.arrival_order().size() == 8 && stored.chain.active_id(3) == id(fixture.b3),
                "acknowledged sparse branch publishes all map replacements and indexes without ordinary allocation");
        require_closed(capture.get());
        Database database(base / "chain");
        database.ledger(fixture.states.at(id(fixture.b5)));
    }
    const auto directory = base / "node";
    {
        ConnectionCapture capture;
        Node node(directory, params);
        fixture.before_win(node);
        const Snapshot old(node);
        WalHook hook(capture.get(), WalAction::deny_allocation);
        bool failed = false;
        {
            allocation_fault::Scope scope;
            try { node.accept_block(fixture.b5, now); }
            catch (const std::bad_alloc&) { failed = true; }
        }
        hook.stop();
        require(hook.calls == 1 && failed && node.chain().tip() == id(fixture.b5) &&
                    node.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "later pending-file serialization failure follows complete acknowledged branch publication");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old.file,
                "postcommit serialization failure preserves the older complete pending file");
        require_closed(capture.get());
        Database database(directory);
        require(database.tip() == id(fixture.b5), "allocation-free Node publication agrees with durable selection");
        database.ledger(fixture.states.at(id(fixture.b5)));
        require(!node.accept_block(fixture.b5, now).added, "known-body retry does not recreate the discarded serialization");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old.file,
                "known body does not promise to repair the separate pending file");
    }
    Node reopened(directory, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
            "acknowledged sparse branch survives the subsequent file failure");
    pending_is(reopened.pending(), {transaction_id(fixture.t)});
    require(reopened.submit(fixture.s) == transaction_id(fixture.s), "unsaved disconnected payment remains valid for rebroadcast");
    reopened.verify();
}

void node_allocation_sweep(const std::filesystem::path& base, const Forks& fixture) {
    const auto source = base / "closed-source";
    {
        Node node(source, params);
        fixture.before_win(node);
    }
    bool acknowledged = false;
    std::size_t failures = 0;
    for (std::size_t budget = 0; budget < 4096 && !acknowledged; ++budget) {
        const auto directory = base / ("trial-" + std::to_string(budget));
        std::filesystem::copy(source, directory, std::filesystem::copy_options::recursive);
        {
            ConnectionCapture capture;
            Node node(directory, params);
            const auto& held_chain = node.chain();
            const auto& held_pending = node.pending();
            const Snapshot old(node);
            WalHook hook(capture.get(), WalAction::deny_allocation);
            bool failed = false;
            {
                allocation_fault::Scope scope(budget);
                try { node.accept_block(fixture.b5, now); }
                catch (const std::bad_alloc&) { failed = true; }
            }
            hook.stop();
            require(failed && hook.calls <= 1, "allocation sweep reaches exactly one enabled failure");
            acknowledged = hook.calls == 1;
            Database database(directory);
            if (acknowledged) {
                require(held_chain.tip() == id(fixture.b5) && held_chain.ledger() == fixture.states.at(id(fixture.b5)) &&
                            held_chain.arrival_order().size() == old.chain.arrival_order().size() + 1,
                        "first acknowledged allocation trial has the complete prepared selected state");
                pending_is(held_pending, {transaction_id(fixture.t), transaction_id(fixture.s)});
                database.ledger(fixture.states.at(id(fixture.b5)));
            } else {
                ++failures;
                old.unchanged(held_chain, held_pending, directory, id(fixture.b5));
                database.ledger(old.chain.ledger());
            }
            require(database.tip() == (acknowledged ? id(fixture.b5) : old.chain.tip()) &&
                        database.scalar("SELECT count(*) FROM blocks") == (acknowledged ? 8 : 7),
                    "allocation failure leaves one complete SQL branch outcome");
            require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == old.file,
                    "ordinary allocation sweep preserves the prior file before and after acknowledgement");
        }
        {
            Node reopened(directory, params);
            require(reopened.chain().tip() == (acknowledged ? id(fixture.b5) : id(fixture.a4)) &&
                        reopened.chain().ledger() == fixture.states.at(reopened.chain().tip()),
                    "every allocation-failed attempt reopens with complete expected state");
            pending_is(reopened.pending(), {transaction_id(fixture.t)});
        }
        std::filesystem::remove_all(directory);
    }
    require(acknowledged && failures != 0, "bounded Node sweep covers partial branch and policy preparation through acknowledgement");
    std::cout << "branch: " << failures << " Node precommit allocation failures checked\n";
}

void separate_pending_file_failure(const std::filesystem::path& directory, const Forks& fixture) {
    {
        Node node(directory, params);
        fixture.before_win(node);
        const auto file = directory / "mempool.dat";
        const auto preserved = directory / "preserved-mempool.dat";
        const auto bytes = read_file(file, MAX_MEMPOOL_BYTES);
        std::filesystem::rename(file, preserved);
        std::filesystem::create_directory(file);
        rejects("pending rename error reports the committed branch", [&] { node.accept_block(fixture.b5, now); },
                "block was saved, but mempool persistence failed");
        require(node.chain().ledger() == fixture.states.at(id(fixture.b5)) &&
                    std::filesystem::is_directory(file) && read_file(preserved, MAX_MEMPOOL_BYTES) == bytes,
                "file failure preserves the occupied destination and complete acknowledged branch");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        std::filesystem::remove(file);
        std::filesystem::rename(preserved, file);
        require(!node.accept_block(fixture.b5, now).added && read_file(file, MAX_MEMPOOL_BYTES) == bytes,
                "known-body retry remains separate from pending-file recovery");
    }
    Node reopened(directory, params);
    require(reopened.chain().tip() == id(fixture.b5), "file failure does not undo the durable winning branch");
    pending_is(reopened.pending(), {transaction_id(fixture.t)});
    reopened.verify();
}

Chain synthetic_parent(std::size_t coin_count, std::size_t history_count, const Hash& owner) {
    // This synthetic cache workload has only coinbase transactions. Its first
    // 64 blocks create the unrelated coins; later empty rewards grow history.
    // Cache construction and the retained reference state are outside the count.
    require(coin_count >= 64 && coin_count % 64 == 0 && coin_count / 64 <= MAX_OUTPUTS && history_count >= 64,
            "synthetic fixture respects output bounds and fixed funding depth");
    std::vector<CachedBlock> records;
    records.reserve(history_count);
    auto parent = genesis_block(params).header;
    auto work = block_work(parent.bits);
    Ledger expected;
    for (std::size_t height = 1; height <= history_count; ++height) {
        std::vector<Amount> amounts;
        if (height <= 64) amounts.assign(coin_count / 64, subsidy(height, params) / (coin_count / 64));
        auto block = candidate(parent, owner, height, {}, 0, std::move(amounts));
        auto delta = reward_delta(block);
        apply_expected(expected, delta);
        parent = block.header;
        work = add_work(work, block_work(block.header.bits));
        records.push_back(CachedBlock{std::move(block), work, std::move(delta)});
    }
    Chain chain(params);
    chain.restore_cached([&](const CachedBlockConsumer& consume) {
        for (const auto& record : records) consume(record);
    }, block_id(parent), expected);
    require(chain.ledger().coins.size() == coin_count && chain.ledger().transaction_ids.size() == history_count,
            "synthetic parent has the requested independent coin and history sizes");
    return chain;
}

void unrelated_state_allocation_bound() {
    Hash owner{};
    owner.back() = 1;
    constexpr std::size_t limit = 2048;
    for (const auto& [coin_count, history_count] :
         {std::pair<std::size_t, std::size_t>{64, 64}, {8192, 64}, {64, 8192}}) {
        auto chain = synthetic_parent(coin_count, history_count, owner);
        const auto parent = chain.tip_header();
        const auto a1 = candidate(parent, owner, 101, {}, 0, std::vector<Amount>{});
        const auto a2 = candidate(a1.header, owner, 102, {}, 0, std::vector<Amount>{});
        chain.add(a1, now);
        chain.add(a2, now);
        const auto b1 = candidate(parent, owner, 201, {}, 0, std::vector<Amount>{});
        const auto b2 = candidate(b1.header, owner, 202, {}, 0, std::vector<Amount>{});
        const auto b3 = candidate(b2.header, owner, 203, {}, 0, std::vector<Amount>{});
        const auto a1_transaction = transaction_id(a1.transactions.front());
        const auto a2_transaction = transaction_id(a2.transactions.front());
        const auto b1_transaction = transaction_id(b1.transactions.front());
        const auto b2_transaction = transaction_id(b2.transactions.front());
        const auto b3_transaction = transaction_id(b3.transactions.front());
        const auto untouched = *chain.ledger().coins.begin();
        const auto last = *chain.ledger().coins.rbegin();
        auto expected_win = chain.ledger();
        expected_win.transaction_ids.erase(a1_transaction);
        expected_win.transaction_ids.erase(a2_transaction);
        expected_win.transaction_ids.insert(b1_transaction);
        expected_win.transaction_ids.insert(b2_transaction);
        expected_win.transaction_ids.insert(b3_transaction);
        std::size_t stage = 0;
        for (const auto* block : {&b1, &b2, &b3}) {
            ++stage;
            const auto accepted = id(*block);
            const auto old_tip = chain.tip();
            const auto old_ledger = chain.ledger();
            const auto old_arrivals = chain.arrival_order();
            const bool winning = block == &b3;
            const auto& expected = winning ? expected_win : old_ledger;
            const auto selected_height = winning ? b3.header.height : a2.header.height;
            bool failed = false, selected_matches = false;
            std::size_t used = limit;
            ChainChange result;
            try {
                // The touched suffix and candidate body stay fixed as unrelated
                // coin/history state grows. This measures ordinary C++ new calls,
                // not C allocations, RSS, total memory or elapsed performance.
                allocation_fault::Scope scope(limit);
                result = chain.add_persistent(*block, now, [&](const ChainUpdate& update) {
                    selected_matches = update.tip_changed == winning && update.selected_height == selected_height &&
                        update.entry.delta.spent.empty() && update.entry.delta.created.empty() &&
                        update.selected_view.coin(untouched.first) == untouched.second &&
                        update.selected_view.coin(last.first) == last.second && !update.selected_view.empty() &&
                        update.selected_view.contains_transaction(a1_transaction) == !winning &&
                        update.selected_view.contains_transaction(b3_transaction) == winning;
                });
                used = limit - allocation_fault::remaining;
            } catch (const std::bad_alloc&) { failed = true; }
            std::cout << "branch allocation: coins=" << coin_count << " history=" << history_count
                      << " stage=" << stage << " ordinary_new=" << used << '/' << limit
                      << " failed=" << failed << '\n';
            if (failed) {
                require(chain.tip() == old_tip && chain.ledger() == old_ledger &&
                            chain.arrival_order() == old_arrivals && !chain.contains(accepted),
                        "bounded allocation rejection leaves the synthetic selected state unchanged");
            }
            require(!failed && selected_matches && result.added && result.tip_changed == winning &&
                        chain.tip() == (winning ? accepted : old_tip) && chain.ledger() == expected,
                    "side-branch validation does not copy unrelated resident coin/history nodes");
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    try {
        require_crypto();
        if (argc == 2 && std::string_view(argv[1]) == "--allocation-bound") {
            unrelated_state_allocation_bound();
            std::cout << "branch allocation control: " << checks << " checks passed\n";
            return 0;
        }
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        if (argc == 2 && std::string_view(argv[1]) == "--fork-reads") {
            fork_lookup_cost(temporary.path, alice.owner());
            return 0;
        }
        const bool warm_only = argc == 2 && std::string_view(argv[1]) == "--warm-fork";
        if (argc != 1 && !warm_only)
            throw Error("usage: branch_tests [--allocation-bound | --fork-reads | --warm-fork]");
        const auto bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        if (warm_only) {
            warm_losing_failures(temporary.path / "warm", fixture);
            std::cout << "warm losing branch: " << checks << " checks passed\n";
            return 0;
        }
        expected_forks(temporary.path / "expected", fixture);
        fork_parent_reads(temporary.path / "disk-parent", alice, bob);
        fork_selected_reads(temporary.path / "disk-selected", alice, bob);
        fork_lookup_cost(temporary.path / "depth", alice.owner());
        warmed_fork_parent_reads(temporary.path / "warmed-parent", fixture);
        fork_reuse_invalidation(temporary.path / "reuse-invalidation", fixture);
        fork_reuse_limit(temporary.path / "reuse-limit", alice.owner());
        warm_losing_failures(temporary.path / "warm", fixture);
        genesis_forks(alice.owner());
        node_recovery(temporary.path / "node", fixture, alice.owner());
        invalid_and_callback_failures(fixture, bob);
        inactive_delta_preconditions(fixture);
        chain_allocation_sweep(fixture);
        stored_policy_failure(temporary.path / "policy", fixture);
        disconnected_body_failure(temporary.path / "body", fixture);
        cached_delta_repair(temporary.path / "cached-delta", fixture);
        commit_failure_boundaries(temporary.path / "commit", fixture);
        publication_after_acknowledgement(temporary.path / "publication", fixture);
        node_allocation_sweep(temporary.path / "node-allocation", fixture);
        separate_pending_file_failure(temporary.path / "pending-file", fixture);
        unrelated_state_allocation_bound();
        std::cout << "branch: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
