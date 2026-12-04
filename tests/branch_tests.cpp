// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <initializer_list>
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

bool path_is(const BlockPath& path, std::initializer_list<Hash> expected) {
    if (path.size() != expected.size()) return false;
    std::uint64_t ordinal = 0;
    for (const auto& id : expected)
        if (path.at(ordinal++) != id) return false;
    return true;
}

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
                            update.entry.resident_delta() == fixture.deltas.at(accepted) &&
                            update.selected_height == selected[index]->header.height &&
                            update.tip_changed == (selected_id != old.tip()),
                        "policy receives the exact candidate delta and prospective selected height");
                fixture.view_is(update.selected_view, expected);
                if (&block == &fixture.b5) {
                    require(path_is(update.disconnect, {id(fixture.a4), id(fixture.a3), id(fixture.a2)}) &&
                                path_is(update.connect, {id(fixture.b2), id(fixture.b3), id(fixture.b4)}),
                            "winning branch disconnects tip-first and reconnects ancestor-first");
                    retained = update.selected_view.coin(point(fixture.p, 1));
                    require(retained && retained->height == 3 &&
                                old.ledger().coins.at(point(fixture.p, 1)).height == 2,
                            "same outpoint is replaced when the identical transaction moves to another height");
                }
                if (&block == &fixture.a6) {
                    require(path_is(update.disconnect, {id(fixture.b5), id(fixture.b4), id(fixture.b3), id(fixture.b2)}) &&
                                path_is(update.connect, {id(fixture.a2), id(fixture.a3), id(fixture.a4), id(fixture.a5)}),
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
            require(*stored.chain.delta(accepted) == fixture.deltas.at(accepted),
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
            require(*reopened.chain().delta(id(*block)) == fixture.deltas.at(id(*block)),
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
        require(path_is(update.disconnect, {id(a2), id(a1)}) &&
                    path_is(update.connect, {id(b1), id(b2)}),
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
                block_id == id(fixture.b3) ? wrong : *valid.delta(block_id)});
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
                        *trial.delta(id(fixture.b5)) == fixture.deltas.at(id(fixture.b5)),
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
    std::size_t coin_statements = 0;
    std::size_t history_statements = 0;
    std::size_t reprepares = 0;
    std::size_t peak_statements = 0;
    std::size_t peak_statement_bytes = 0;
    bool operator==(const BaseReads& other) const {
        return coins == other.coins && history == other.history &&
               coin_statements == other.coin_statements && history_statements == other.history_statements;
    }
    static bool point_query(std::string_view sql) noexcept {
        return sql == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1" ||
               sql == "SELECT id FROM transaction_ids WHERE id=?1";
    }
    static int count(unsigned event, void* context, void* statement, void*) noexcept {
        const char* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        auto& reads = *static_cast<BaseReads*>(context);
        const std::string_view text(sql);
        if (!point_query(text)) return 0;
        if (event == SQLITE_TRACE_PROFILE) {
            const auto count = sqlite3_stmt_status(static_cast<sqlite3_stmt*>(statement),
                                                   SQLITE_STMTSTATUS_REPREPARE, 1);
            if (count > 0) reads.reprepares += static_cast<std::size_t>(count);
            return 0;
        }
        // A statement's run counter starts at one on its first step. It
        // distinguishes a fresh statement from a subsequent execution even
        // when the allocator reuses the same sqlite3_stmt address.
        const auto first = sqlite3_stmt_status(static_cast<sqlite3_stmt*>(statement),
                                                SQLITE_STMTSTATUS_RUN, 0) == 1;
        if (text == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") {
            ++reads.coins;
            if (first) ++reads.coin_statements;
        }
        if (text == "SELECT id FROM transaction_ids WHERE id=?1") {
            ++reads.history;
            if (first) ++reads.history_statements;
        }
        std::size_t live = 0, bytes = 0;
        auto* database = sqlite3_db_handle(static_cast<sqlite3_stmt*>(statement));
        for (auto* query = sqlite3_next_stmt(database, nullptr); query;
             query = sqlite3_next_stmt(database, query)) {
            const auto* query_sql = sqlite3_sql(query);
            if (!query_sql || !point_query(query_sql)) continue;
            ++live;
            const auto memory = sqlite3_stmt_status(query, SQLITE_STMTSTATUS_MEMUSED, 0);
            if (memory > 0) bytes += static_cast<std::size_t>(memory);
        }
        reads.peak_statements = std::max(reads.peak_statements, live);
        reads.peak_statement_bytes = std::max(reads.peak_statement_bytes, bytes);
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
            require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
                                     BaseReads::count, &reads) == SQLITE_OK,
                    "observe persistent base queries");
            for (unsigned i = 0; i < depth; ++i) {
                const auto block = candidate(alternate, owner, 2);
                require(!stored.add(block).tip_changed, "shorter and equal-work branches preserve selection");
                require_closed(capture.get());
                alternate = block.header;
            }
            const auto losing = reads;
            reads = {};
            require(stored.add(candidate(alternate, owner, 2)).tip_changed, "the next competing block wins");
            sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
            require(losing.coins > 0 && losing.history > 0 && reads.coins > 0 && reads.history > 0,
                    "fork imports query both persistent coins and transaction history");
            // All prefix keys must still be read, including absent keys.
            // Only SQL compilation work is reused within the pinned view.
            require(losing.coins == (depth * (3 * depth + 1)) / 2 &&
                    losing.history == losing.coins + depth &&
                    reads.coins == 2 * depth + 2 && reads.history == reads.coins + 1,
                    "each fork import checks the complete persistent read set");
            require(losing.coin_statements == depth && losing.history_statements == depth &&
                    reads.coin_statements == 1 && reads.history_statements == 1,
                    "only one fresh point statement of each kind per parent view");
            require(losing.peak_statements == 2 && reads.peak_statements == 2,
                    "point statement retention is bounded independently of fork depth");
            require_closed(capture.get());
            const auto result = std::pair{losing, reads};
            if (reference) require(result == *reference, "unrelated UTXOs do not add fork base lookups");
            reference = result;
            std::cout << "fork depth " << depth << ", common outputs " << 8 * outputs
                      << ", losing coin/history reads " << losing.coins << "/" << losing.history
                      << ", winner " << reads.coins << "/" << reads.history
                      << ", losing coin/history statements " << losing.coin_statements << "/"
                      << losing.history_statements << ", winner statements " << reads.coin_statements
                      << "/" << reads.history_statements << ", automatic reprepares "
                      << losing.reprepares + reads.reprepares << '\n';
        }
    }
}

void alternating_fork_lookup_cost(const std::filesystem::path& path, const Hash& owner) {
    constexpr unsigned depth = 16;
    Chain reference(params);
    std::array<BlockHeader, 2> alternate{};
    BaseReads total;
    auto run = [&](StoredChain& stored, sqlite3* connection, unsigned first, unsigned last) {
        for (unsigned i = first; i < last; ++i) {
            for (unsigned branch = 0; branch < alternate.size(); ++branch) {
                const auto block = candidate(alternate[branch], owner, 2 + branch);
                BaseReads reads;
                require(sqlite3_trace_v2(connection, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
                                         BaseReads::count, &reads) == SQLITE_OK,
                        "observe alternating fork point lookups");
                const auto change = stored.add(block);
                sqlite3_trace_v2(connection, 0, nullptr, nullptr);
                const auto expected = reference.add(block, now);
                require(change.added && !change.tip_changed && expected.added && !expected.tip_changed &&
                        stored.chain.ledger() == reference.ledger() && stored.chain.tip() == reference.tip(),
                        "alternating losing or tied branches preserve selection");
                require(reads.coins == depth + i + 1 && reads.history == depth + i + 2 &&
                        reads.coin_statements == 1 && reads.history_statements == 1 && reads.peak_statements == 2,
                        "branch churn preserves every lookup with bounded statement retention");
                require_closed(connection);
                total.coins += reads.coins;
                total.history += reads.history;
                total.coin_statements += reads.coin_statements;
                total.history_statements += reads.history_statements;
                total.reprepares += reads.reprepares;
                total.peak_statement_bytes = std::max(total.peak_statement_bytes, reads.peak_statement_bytes);
                alternate[branch] = block.header;
            }
        }
    };
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        alternate.fill(stored.chain.tip_header());
        for (unsigned i = 0; i < depth; ++i) {
            const auto block = candidate(stored.chain.tip_header(), owner, 1);
            stored.add(block);
            reference.add(block, now);
        }
        run(stored, capture.get(), 0, depth / 2);
    }
    {
        ConnectionCapture capture;
        StoredChain stored(path);
        require(stored.chain.tip() == reference.tip() && stored.chain.ledger() == reference.ledger() &&
                stored.chain.arrival_order() == reference.arrival_order(),
                "reopen restores alternating branches without retained statements");
        run(stored, capture.get(), depth / 2, depth);
        const auto winner = candidate(alternate.front(), owner, 2);
        require(stored.add(winner).tip_changed && reference.add(winner, now).tip_changed &&
                stored.chain.tip() == reference.tip() && stored.chain.ledger() == reference.ledger(),
                "the next block on a tied branch wins after churn and restart");
        require_closed(capture.get());
        Database database(path);
        database.ledger(reference.ledger());
    }
    std::cout << "alternating fork depth " << depth << ", losing coin/history reads "
              << total.coins << "/" << total.history << ", statements " << total.coin_statements
              << "/" << total.history_statements << ", peak point statement bytes "
              << total.peak_statement_bytes << ", automatic reprepares " << total.reprepares << '\n';
}

/** Interrupt the second execution of a point query. The failure happens while
 * SQLite is reading, without changing the database or its connection counters.
 */
class RepeatedReadFailure {
public:
    RepeatedReadFailure(sqlite3* database, bool history) : database_(database),
        sql_(history ? "SELECT id FROM transaction_ids WHERE id=?1" :
                       "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") {
        require(sqlite3_trace_v2(database_, SQLITE_TRACE_STMT, observe, this) == SQLITE_OK,
                "install repeated point query observation");
        sqlite3_progress_handler(database_, 1, interrupt, this);
    }
    ~RepeatedReadFailure() { stop(); }
    void stop() noexcept {
        if (!database_) return;
        sqlite3_progress_handler(database_, 0, nullptr, nullptr);
        sqlite3_trace_v2(database_, 0, nullptr, nullptr);
        database_ = nullptr;
    }
    bool reused = false, fired = false;
private:
    static int observe(unsigned, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<RepeatedReadFailure*>(context);
        auto* query = static_cast<sqlite3_stmt*>(statement);
        const auto* sql = sqlite3_sql(query);
        if (sql && self.sql_ == sql && !self.armed_ &&
            sqlite3_stmt_status(query, SQLITE_STMTSTATUS_RUN, 0) > 1) {
            self.reused = true;
            self.armed_ = true;
        }
        return 0;
    }
    static int interrupt(void* context) noexcept {
        auto& self = *static_cast<RepeatedReadFailure*>(context);
        if (!self.armed_ || self.fired) return 0;
        self.fired = true;
        return 1;
    }
    sqlite3* database_;
    std::string_view sql_;
    bool armed_ = false;
};

void repeated_parent_reads(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    StoredChain stored(path);
    for (const auto* block : fixture.order()) {
        if (block == &fixture.b3) break;
        stored.add(*block);
    }
    const auto old = stored.chain;
    Database database(path);
    for (const auto history : {false, true}) {
        const auto changes = sqlite3_total_changes64(capture.get());
        RepeatedReadFailure fault(capture.get(), history);
        try {
            stored.add(fixture.b3);
            throw Error("accepted interrupted prefix read");
        } catch (const CoinViewError& error) {
            require(std::string_view(error.what()).find("interrupt") != std::string_view::npos,
                    "reused lookup propagates SQLite interruption as a storage error");
        }
        fault.stop();
        require(fault.reused, "interrupted point statement has already executed once");
        require(fault.fired, "progress handler interrupts the second point execution");
        require(sqlite3_total_changes64(capture.get()) == changes,
                "interrupted prefix read precedes every write");
        require_closed(capture.get());
        chain_is(stored.chain, old, id(fixture.b3));
        require(database.tip() == old.tip() && database.scalar("SELECT count(*) FROM blocks") == 5,
                "failed warm prefix lookup records no block");
        database.ledger(old.ledger());
    }

    // This active-prefix reward was checked on the previous losing import.
    // The next block does not spend it, but reconstructing its parent must
    // still discover its damaged checksum before recording the candidate.
    const auto prefix = point(fixture.a3.transactions.front());
    const auto original = old.ledger().coins.at(prefix);
    database.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + blob(stored_point(prefix)));
    operational_rejection("warm losing import checks untouched prefix keys", [&] {
        stored.add(fixture.b3);
    });
    require_closed(capture.get());
    chain_is(stored.chain, old, id(fixture.b3));
    require(database.tip() == old.tip() && database.scalar("SELECT count(*) FROM blocks") == 5,
            "damaged warm prefix prevents candidate persistence");
    database.put_coin(prefix, original);
    const auto retry = stored.add(fixture.b3);
    require(retry.added && !retry.tip_changed && stored.chain.tip() == old.tip(),
            "repair allows exact losing candidate retry");
    require_closed(capture.get());
    require(!stored.add(fixture.b4).tip_changed && stored.add(fixture.b5).tip_changed,
            "repaired branch can tie and then win");
    database.ledger(fixture.states.at(id(fixture.b5)));
    require_closed(capture.get());
}

void losing_commit_boundaries(const std::filesystem::path& base, const Forks& fixture) {
    for (const bool acknowledged : {false, true}) {
        const auto path = base / (acknowledged ? "wal" : "veto");
        {
            ConnectionCapture capture;
            StoredChain stored(path);
            for (const auto* block : fixture.order()) {
                if (block == &fixture.b3) break;
                stored.add(*block);
            }
            const auto old = stored.chain;
            if (acknowledged) {
                WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                rejects("losing block WAL acknowledgement failure", [&] { stored.add(fixture.b3); });
                require(hook.calls == 1, "losing block reached WAL acknowledgement");
            } else {
                CommitHook hook(capture.get(), true);
                rejects("losing block COMMIT veto", [&] { stored.add(fixture.b3); });
                require(hook.calls == 1, "losing block reached COMMIT veto");
            }
            require_closed(capture.get());
            chain_is(stored.chain, old, id(fixture.b3));
            rejects("ambiguous losing commit requires reopening", [&] { stored.storage.require_usable(); }, "reopen");
            Database database(path);
            require(database.tip() == old.tip() &&
                    database.scalar("SELECT count(*) FROM blocks") == (acknowledged ? 6 : 5),
                    "independent reader distinguishes complete losing commit outcomes");
            database.ledger(old.ledger());
        }
        StoredChain reopened(path);
        require(reopened.chain.contains(id(fixture.b3)) == acknowledged &&
                reopened.chain.tip() == id(fixture.a4), "reopen follows the durable losing-block outcome");
        require(reopened.add(fixture.b3).added != acknowledged &&
                !reopened.add(fixture.b4).tip_changed && reopened.add(fixture.b5).tip_changed,
                "retry preserves the known-block result and permits the later winner");
        require(reopened.chain.ledger() == fixture.states.at(id(fixture.b5)),
                "winning branch retains the independently specified ledger after reopen");
    }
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
        require(*reopened.chain().delta(id(fixture.b3)) == wrong,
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
        require(*reindexed.chain().delta(id(fixture.b3)) == fixture.deltas.at(id(fixture.b3)),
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
                        update.entry.resident_delta().spent.empty() && update.entry.resident_delta().created.empty() &&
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
            alternating_fork_lookup_cost(temporary.path / "alternating", alice.owner());
            return 0;
        }
        if (argc != 1) throw Error("usage: branch_tests [--allocation-bound | --fork-reads]");
        const auto bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        expected_forks(temporary.path / "expected", fixture);
        fork_parent_reads(temporary.path / "disk-parent", alice, bob);
        fork_selected_reads(temporary.path / "disk-selected", alice, bob);
        fork_lookup_cost(temporary.path / "depth", alice.owner());
        alternating_fork_lookup_cost(temporary.path / "alternating", alice.owner());
        repeated_parent_reads(temporary.path / "repeated-parent", fixture);
        losing_commit_boundaries(temporary.path / "losing-commit", fixture);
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
