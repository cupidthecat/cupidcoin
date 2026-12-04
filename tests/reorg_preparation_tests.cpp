// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <iostream>
#include <utility>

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

/** Track connection lifetime as well as SQL. A lazy workspace can open during
 * acceptance, and closing it after acknowledgement must not evade the guard.
 */
class Capture {
public:
    struct Entry { Capture* owner = nullptr; sqlite3* db = nullptr; };
    Capture() {
        require(!active_, "connection capture has one owner");
        active_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened)) != SQLITE_OK) {
            active_ = nullptr;
            throw Error("cannot capture reorganization connections");
        }
    }
    ~Capture() {
        for (auto& entry : entries_) if (entry.db) sqlite3_trace_v2(entry.db, 0, nullptr, nullptr);
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened));
        active_ = nullptr;
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    sqlite3* table(const char* name) const {
        for (const auto& entry : entries_) {
            if (!entry.db) continue;
            sqlite3_stmt* statement = nullptr;
            const auto status = sqlite3_prepare_v2(entry.db,
                "SELECT 1 FROM sqlite_schema WHERE name=?1", -1, &statement, nullptr);
            bool found = false;
            if (status == SQLITE_OK && sqlite3_bind_text(statement, 1, name, -1, SQLITE_STATIC) == SQLITE_OK)
                found = sqlite3_step(statement) == SQLITE_ROW;
            sqlite3_finalize(statement);
            if (status != SQLITE_OK) throw Error("cannot inspect captured connection");
            if (found) return entry.db;
        }
        return nullptr;
    }
    sqlite3* primary() const {
        const auto result = table("blocks");
        require(result != nullptr, "capture primary chainstate connection");
        return result;
    }
    std::size_t opened_count() const noexcept { return used_; }
    std::size_t live_count() const noexcept {
        return static_cast<std::size_t>(std::count_if(entries_.begin(), entries_.end(),
            [](const Entry& entry) { return entry.db != nullptr; }));
    }
    const auto& entries() const noexcept { return entries_; }
    bool after_ack = false;
    std::size_t late_closes = 0, late_statements = 0;
private:
    static int opened(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
        if (!active_ || active_->used_ == active_->entries_.size()) return SQLITE_ERROR;
        auto& entry = active_->entries_[active_->used_++];
        entry = {active_, db};
        return sqlite3_trace_v2(db, SQLITE_TRACE_CLOSE | SQLITE_TRACE_STMT, traced, &entry);
    }
    static int traced(unsigned event, void* context, void*, void*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        if (event == SQLITE_TRACE_CLOSE) {
            if (entry.owner->after_ack) ++entry.owner->late_closes;
            entry.db = nullptr;
        } else if (event == SQLITE_TRACE_STMT && entry.owner->after_ack) {
            ++entry.owner->late_statements;
        }
        return 0;
    }
    inline static Capture* active_ = nullptr;
    std::array<Entry, 16> entries_{};
    std::size_t used_ = 0;
};

class Combined {
public:
    explicit Combined(const std::filesystem::path& path, const ConsensusParams& rules = params)
        : chain(rules), legacy(path, chain.tip(), rules.network), storage(path, rules) {
        storage.load(chain, legacy, ChainstateMode::indexed_metadata, {}, true);
        require(chain.disk_selected() && chain.indexed_metadata(), "fixture uses both optional storage modes");
    }
    ChainChange add(const Block& block, const std::function<void(const ChainUpdate&)>& policy = {}) {
        return storage.accept_block(chain, block, now, policy);
    }
    Chain chain;
    BlockLog legacy;
    Chainstate storage;
};

void seed(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params, ChainstateMode::persistent_branches);
    fixture.before_win(node);
}

Block transient_winner(Forks& fixture, const KeyPair& alice, const KeyPair& bob) {
    const auto& funding = fixture.funding.transactions.front();
    const auto first = fixture.t;
    const auto second = spend(point(first), coin(first, 5), bob, alice.owner(), 7000);
    auto block = candidate(fixture.b4.header, bob.owner(), 915, {first, second}, 12000);
    auto delta = reward_delta(block);
    delta.spent.emplace(point(funding, 2), coin(funding, 1, 2));
    delta.created.emplace(point(second), coin(second, 5));
    delta.transaction_ids.insert(transaction_id(first));
    delta.transaction_ids.insert(transaction_id(second));
    require(!delta.spent.contains(point(first)) && !delta.created.contains(point(first)),
            "transient candidate output is absent from both net-delta maps");
    fixture.record(block, delta);
    require(fixture.reference(id(block)) == fixture.states.at(id(block)),
            "signed transient winner agrees with independently specified changes");
    return block;
}

void unchanged(const Chain& chain, const Chain& old, const Hash& rejected) {
    require(chain.tip() == old.tip() && chain.work() == old.work() &&
            chain.selected_counts() == old.selected_counts() && chain.same_arrivals(old) &&
            !chain.contains(rejected), "refusal preserves tip, work, counts and complete arrival history");
    for (std::uint64_t height = 0; height <= old.tip_header().height; ++height)
        require(chain.active_id(height) == old.active_id(height), "refusal preserves every active height");
}

void check_state(Combined& stored, const Forks& fixture, const Hash& selected,
                 const std::array<Hash, 2>& owners) {
    const auto& expected = fixture.states.at(selected);
    require(stored.chain.tip() == selected, "combined storage selects the independently expected tip");
    stored.storage.with_coin_view(stored.chain, [&](const CoinView& view) { fixture.view_is(view, expected); });
    Ledger observed;
    const auto counts = stored.storage.visit_selected_state(stored.chain,
        [&](const OutPoint& point, const Coin& value) {
            require(observed.coins.emplace(point, value).second, "complete selected traversal has distinct coins");
        }, [&](const Hash& transaction) {
            require(observed.transaction_ids.insert(transaction).second, "complete selected traversal has distinct history");
        });
    require(observed == expected && counts == stored.chain.selected_counts() &&
            counts == SelectedStateCounts{expected.coins.size(), expected.transaction_ids.size()},
            "selected roots, SQL materialization and independent ledger agree completely");
    for (const auto& owner : owners) {
        Utxos actual, wanted;
        for (const auto& [point, value] : expected.coins)
            if (value.output.owner == owner) wanted.emplace(point, value);
        stored.storage.for_owner_coins(stored.chain, owner,
            [&](const OutPoint& point, const Coin& value) { actual.emplace(point, value); });
        require(actual == wanted, "owner publication has the exact independently expected range");
    }
}

void callback_retry(const std::filesystem::path& path, const Forks& fixture, const Block& winner,
                    const std::array<Hash, 2>& owners) {
    seed(path, fixture);
    {
        Capture capture;
        Combined stored(path);
        const auto old = stored.chain;
        const auto original = id(fixture.a4);
        unsigned callbacks = 0;
        const auto inspect = [&](const ChainUpdate& update) {
            ++callbacks;
            require(update.tip_changed && update.previous_tip == original && update.id == id(winner),
                    "winning callback binds old and prospective tips");
            const std::array disconnected{id(fixture.a4), id(fixture.a3), id(fixture.a2)};
            const std::array connected{id(fixture.b2), id(fixture.b3), id(fixture.b4)};
            require(update.disconnect.size() == disconnected.size() && update.connect.size() == connected.size(),
                    "indexed plan exposes complete divergent suffix lengths");
            for (std::size_t i = 0; i < disconnected.size(); ++i) {
                require(update.disconnect.at(i) == disconnected[i], "disconnect path runs tip to ancestor");
                require(update.connect.at(i) == connected[i], "connect path runs ancestor to parent");
            }
            fixture.view_is(update.selected_view, fixture.states.at(id(winner)));
        };
        rejects("policy refusal abandons a sealed scratch attempt", [&] {
            stored.add(winner, [&](const ChainUpdate& update) {
                inspect(update);
                throw Error("deliberate reorganization policy refusal");
            });
        }, "deliberate reorganization policy refusal");
        require(callbacks == 1 && capture.table("reorg_nodes"), "refusal reached policy after scratch preparation");
        require_closed(capture.primary());
        unchanged(stored.chain, old, id(winner));
        stored.storage.require_usable();
        check_state(stored, fixture, original, owners);
        bool allocation_refused = false;
        try {
            stored.add(winner, [&](const ChainUpdate& update) { inspect(update); throw std::bad_alloc(); });
        } catch (const std::bad_alloc&) { allocation_refused = true; }
        require(allocation_refused && callbacks == 2, "caller allocation failure retains its type");
        require_closed(capture.primary());
        stored.storage.require_usable();
        unchanged(stored.chain, old, id(winner));
        require(stored.add(winner, inspect).tip_changed && callbacks == 3,
                "cleanly refused scratch attempts permit immediate acceptance retry");
        check_state(stored, fixture, id(winner), owners);
        require(old.tip() == original && !old.contains(id(winner)) && old.active_id(4) == original,
                "copied metadata snapshot survives successful publication");
        stored.add(fixture.a5);
        require(stored.add(fixture.a6).tip_changed, "same workspace prepares a reverse winning reorganization");
        check_state(stored, fixture, id(fixture.a6), owners);
    }
    Node reopened(path, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.a6)),
            "ordinary reopen independently reproduces both reorganizations");
    reopened.verify();
}

void invalid_before_preparation(const std::filesystem::path& path, const Forks& fixture, const Block& winner,
                                const std::array<Hash, 2>& owners) {
    seed(path, fixture);
    Capture capture;
    Combined stored(path);
    const auto old = stored.chain;
    const auto connections = capture.opened_count();
    require(!capture.table("reorg_nodes"), "reorganization workspace starts lazy");
    auto* metadata = capture.table("metadata_nodes");
    require(metadata != nullptr, "capture immutable metadata workspace");
    const auto metadata_changes = sqlite3_total_changes64(metadata);
    const auto primary_changes = sqlite3_total_changes64(capture.primary());
    auto signature = winner;
    signature.transactions.at(1).inputs.at(0).signature.front() ^= 1;
    remine(signature);
    auto reward = winner;
    reward.transactions.front().outputs.front().amount += COIN;
    remine(reward);
    unsigned policies = 0;
    for (const auto* invalid : {&signature, &reward}) {
        consensus_rejection("body-invalid winner is rejected before path preparation", [&] {
            stored.add(*invalid, [&](const ChainUpdate&) { ++policies; });
        });
        require(policies == 0 && capture.opened_count() == connections && !capture.table("reorg_nodes") &&
                sqlite3_total_changes64(metadata) == metadata_changes &&
                sqlite3_total_changes64(capture.primary()) == primary_changes,
                "invalid body opens no scratch state and writes no speculative metadata or primary rows");
        unchanged(stored.chain, old, id(*invalid));
        require_closed(capture.primary());
        stored.storage.require_usable();
    }
    require(stored.add(winner).tip_changed, "valid winner succeeds after both ordinary body rejections");
    check_state(stored, fixture, id(winner), owners);
}

template<class Action> void mirror_rejection(Action&& action) {
    bool rejected = false;
    try { std::forward<Action>(action)(); }
    catch (const CoinViewError& error) {
        require(std::string_view(error.what()).find("persistent coin view differs") != std::string_view::npos,
                "affected-key value guard rejects corruption before mutation-count accounting");
        rejected = true;
    }
    require(rejected, "a checksum-valid transient SQL coin cannot pass the authenticated comparison");
}

void affected_keys(const std::filesystem::path& path, const Forks& fixture, const Block& winner,
                   bool after_original) {
    seed(path, fixture);
    {
        Capture capture;
        Combined stored(path);
        auto* primary = capture.primary();
        Database database(primary);
        const auto old = stored.chain;
        const auto transient = point(winner.transactions.at(1));
        const auto value = coin(winner.transactions.at(1), winner.header.height);
        const auto bytes = stored_coin(value);
        unsigned injected = 0, policies = 0;
        if (after_original) {
            const auto reached = +[](sqlite3_context* context, int, sqlite3_value**) noexcept {
                ++*static_cast<unsigned*>(sqlite3_user_data(context));
                sqlite3_result_null(context);
            };
            require(sqlite3_create_function_v2(primary, "reorg_fault_reached", 0,
                    SQLITE_UTF8 | SQLITE_INNOCUOUS, &injected, reached, nullptr, nullptr, nullptr) == SQLITE_OK,
                    "install reached transient-output fault counter");
            database.execute("CREATE TEMP TRIGGER reorg_transient AFTER UPDATE OF value ON metadata "
                "WHEN NEW.key='tip' AND NEW.value=" + blob(id(winner)) + " BEGIN "
                "INSERT INTO coins(outpoint,value,checksum) VALUES(" + blob(stored_point(transient)) + "," +
                blob(bytes) + "," + blob(coin_checksum(transient, bytes)) + ");"
                "SELECT reorg_fault_reached(); END");
        } else {
            database.put_coin(transient, value);
            injected = 1;
        }
        SqlAudit audit(primary);
        mirror_rejection([&] { stored.add(winner, [&](const ChainUpdate&) { ++policies; }); });
        require(injected == 1 && policies == 0,
                "transient-row fault was reached and rejected before ordinary policy or row-count checks");
        require(after_original ? audit.writes == 1 && audit.selected : audit.writes == 0,
                "original and final key checks reject at their distinct transaction boundaries");
        audit.stop();
        require_closed(primary);
        unchanged(stored.chain, old, id(winner));
        rejects("proved SQL disagreement requires reopen", [&] { stored.storage.require_usable(); });
        if (after_original) {
            database.execute("DROP TRIGGER reorg_transient");
            require(sqlite3_create_function_v2(primary, "reorg_fault_reached", 0, SQLITE_UTF8,
                    nullptr, nullptr, nullptr, nullptr, nullptr) == SQLITE_OK, "remove fixture SQL function");
        } else database.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(transient)));
        database.ledger(fixture.states.at(id(fixture.a4)));
        require(database.tip() == id(fixture.a4), "failed key comparison rolls back all candidate publication");
    }
    Node reopened(path, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.a4)),
            "cleaned fixture reopens at the old independently checked state");
    reopened.verify();
}

class PublicationGuard {
public:
    PublicationGuard(Capture& capture, sqlite3* primary) : capture_(capture), primary_(primary) {
        sqlite3_wal_hook(primary_, committed, this);
    }
    ~PublicationGuard() { stop(); }
    void stop() noexcept {
        if (!primary_) return;
        capture_.after_ack = false;
        for (const auto& entry : capture_.entries())
            if (entry.db) sqlite3_set_authorizer(entry.db, nullptr, nullptr);
        sqlite3_wal_hook(primary_, nullptr, nullptr);
        sqlite3_wal_autocheckpoint(primary_, 1000);
        primary_ = nullptr;
    }
    std::size_t calls = 0, guarded = 0, late_sql = 0;
    int status = SQLITE_OK;
private:
    static int deny(void* context, int, const char*, const char*, const char*, const char*) noexcept {
        ++static_cast<PublicationGuard*>(context)->late_sql;
        return SQLITE_DENY;
    }
    static int committed(void* context, sqlite3*, const char*, int) noexcept {
        auto& self = *static_cast<PublicationGuard*>(context);
        ++self.calls;
        for (const auto& entry : self.capture_.entries()) {
            if (!entry.db) continue;
            ++self.guarded;
            const auto status = sqlite3_set_authorizer(entry.db, deny, &self);
            if (status != SQLITE_OK) { self.status = status; return status; }
        }
        self.capture_.after_ack = true;
        allocation_fault::enabled = true;
        allocation_fault::remaining = 0;
        return SQLITE_OK;
    }
    Capture& capture_;
    sqlite3* primary_;
};

void publication_boundary(const std::filesystem::path& path, const Forks& fixture, const Block& winner,
                          const std::array<Hash, 2>& owners) {
    seed(path, fixture);
    Capture capture;
    Combined stored(path);
    const auto old = stored.chain;
    PublicationGuard guard(capture, capture.primary());
    ChainChange change;
    {
        allocation_fault::Scope scope;
        change = stored.add(winner);
    }
    const auto live = capture.live_count();
    guard.stop();
    require(change.tip_changed && guard.calls == 1 && guard.status == SQLITE_OK &&
            guard.guarded == live && live >= 5 && guard.late_sql == 0 && capture.late_closes == 0 &&
            capture.late_statements == 0,
            "all primary and scratch publication paths return without allocation, SQL or connection closure after ACK");
    require(capture.table("metadata_nodes") && capture.table("owner_nodes") &&
            capture.table("verified") && capture.table("reorg_nodes"),
            "WAL guard covered metadata, owner, root authority and reorganization workspaces");
    require_closed(capture.primary());
    check_state(stored, fixture, id(winner), owners);
    require(old.tip() == id(fixture.a4) && !old.contains(id(winner)), "guarded publication preserves copied metadata");
}

void commit_outcomes(const std::filesystem::path& path, const Forks& fixture, const Block& winner,
                     bool durable) {
    seed(path, fixture);
    {
        Capture capture;
        Combined stored(path);
        const auto old = stored.chain;
        if (durable) {
            WalHook hook(capture.primary(), WalAction::fail_acknowledgement);
            rejects("lost winning-reorg acknowledgement withholds publication", [&] { stored.add(winner); });
            require(hook.calls == 1, "lost acknowledgement follows a reached primary WAL commit");
        } else {
            CommitHook hook(capture.primary(), true);
            rejects("winning-reorg commit veto withholds publication", [&] { stored.add(winner); });
            require(hook.calls == 1, "veto reaches the primary commit after scratch preparation");
        }
        require(capture.table("reorg_nodes"), "commit failure exercised combined scratch reconstruction");
        require_closed(capture.primary());
        unchanged(stored.chain, old, id(winner));
        rejects("uncertain winning publication requires reopen", [&] { stored.storage.require_usable(); });
    }
    Node reopened(path, params);
    const auto selected = durable ? id(winner) : id(fixture.a4);
    require(reopened.chain().tip() == selected && reopened.chain().ledger() == fixture.states.at(selected),
            "reopen follows the independently expected durable outcome");
    reopened.verify();
}

void pending_order(const std::filesystem::path& path, const Forks& fixture) {
    seed(path, fixture);
    Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
    require(node.accept_block(fixture.b5, now).tip_changed, "Node publishes a combined-mode winning fork");
    pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
    Database database(path);
    database.ledger(fixture.states.at(id(fixture.b5)));
    node.accept_block(fixture.a5, now);
    require(node.accept_block(fixture.a6, now).tip_changed, "Node publishes the reverse combined-mode fork");
    pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.z)});
    database.ledger(fixture.states.at(id(fixture.a6)));
    node.verify();
}

void shorter_reorganization(const std::filesystem::path& path) {
    auto rules = params;
    rules.no_retarget = false;
    rules.retarget_interval = 2;
    rules.target_spacing = 10;
    Hash slow_owner{}, fast_owner{};
    slow_owner.back() = 2;
    fast_owner.back() = 3;
    Chain expected(rules);
    const auto dated = [&](const Hash& parent, std::uint64_t timestamp, const Hash& owner) {
        auto block = candidate(expected.header(parent), owner, timestamp);
        block.header.timestamp = timestamp;
        block.header.bits = required_bits(expected.validation_ancestry(parent), rules);
        block.header.nonce = 0;
        mine_header(block.header, rules);
        return block;
    };
    const auto compare = [&](Combined& stored) {
        const auto& actual = stored.chain;
        require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
                actual.genesis_id() == expected.genesis_id() && actual.same_arrivals(expected) &&
                actual.tip_header().height == expected.tip_header().height,
                "shorter combined fork has exact reference tip, work, genesis, height and arrival order");
        for (std::uint64_t height = 0; height <= expected.tip_header().height; ++height)
            require(actual.active_id(height) == expected.active_id(height), "shorter fork has every exact active binding");
        expected.visit_arrivals([&](const Hash& id) {
            const auto left = actual.entry(id), right = expected.entry(id);
            require(encode_header(left.header) == encode_header(right.header) &&
                    left.body_hash == right.body_hash && left.work == right.work &&
                    actual.is_active(id) == expected.is_active(id),
                    "shorter fork retains exact accepted metadata and active membership");
        });
        Ledger observed;
        const auto counts = stored.storage.visit_selected_state(actual,
            [&](const OutPoint& point, const Coin& value) {
                require(observed.coins.emplace(point, value).second, "shorter fork streams each selected coin once");
            }, [&](const Hash& id) {
                require(observed.transaction_ids.insert(id).second, "shorter fork streams each selected history ID once");
            });
        require(observed == expected.ledger() && counts == expected.selected_counts() &&
                counts == actual.selected_counts(), "shorter fork has the complete reference ledger and cardinalities");
        for (const auto& owner : {slow_owner, fast_owner}) {
            Utxos observed_owner, expected_owner;
            for (const auto& [point, value] : expected.ledger().coins)
                if (value.output.owner == owner) expected_owner.emplace(point, value);
            stored.storage.for_owner_coins(actual, owner, [&](const OutPoint& point, const Coin& value) {
                require(observed_owner.emplace(point, value).second, "shorter fork owner range has no duplicates");
            });
            require(observed_owner == expected_owner, "shorter fork publishes complete owner ranges including absence");
        }
    };
    std::array<Hash, 4> slow{expected.genesis_id()};
    {
        Node initial(path, rules, ChainstateMode::persistent_branches);
        for (std::uint64_t height = 1; height <= 3; ++height) {
            const auto block = dated(slow[height - 1], rules.genesis_timestamp + height * 80, slow_owner);
            initial.accept_block(block, now);
            expected.add(block, now);
            slow[height] = id(block);
        }
    }
    {
        Capture capture;
        Combined stored(path, rules);
        const auto old = stored.chain;
        const auto first = dated(slow.front(), rules.genesis_timestamp + 1, fast_owner);
        require(!stored.add(first).tip_changed && !expected.add(first, now).tip_changed,
                "genesis-adjacent shorter prefix remains a losing import");
        compare(stored);
        require(!capture.table("reorg_nodes"), "losing prefix does not create reorganization state");
        const auto second = dated(id(first), rules.genesis_timestamp + 2, fast_owner);
        require(stored.add(second).tip_changed && expected.add(second, now).tip_changed &&
                expected.tip_header().height == 2 && expected.work() > old.work() && capture.table("reorg_nodes"),
                "shorter higher-work winner reconstructs through the combined scratch path");
        compare(stored);
        rejects("shorter combined winner removes the former highest binding", [&] {
            (void)stored.chain.active_id(3);
        }, "outside");
        require(old.tip() == slow[3] && old.arrival_count() == 3 && old.active_id(3) == slow[3] &&
                !old.contains(id(first)) && !old.contains(id(second)),
                "copied snapshot retains its removed height and original arrival generation");
        for (std::size_t height = 0; height < slow.size(); ++height)
            require(old.active_id(height) == slow[height], "shorter replacement preserves all copied active heights");
        require_closed(capture.primary());
    }
    Combined reopened(path, rules);
    compare(reopened);
    rejects("durable shorter fork has no stale height after reopen", [&] { (void)reopened.chain.active_id(3); }, "outside");
    reopened.storage.verify_branch_state(expected);
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        Forks fixture(alice, bob);
        const auto winner = transient_winner(fixture, alice, bob);
        const std::array owners{alice.owner(), bob.owner()};
        callback_retry(temporary.path / "retry", fixture, winner, owners);
        invalid_before_preparation(temporary.path / "invalid", fixture, winner, owners);
        affected_keys(temporary.path / "original", fixture, winner, false);
        affected_keys(temporary.path / "final", fixture, winner, true);
        publication_boundary(temporary.path / "publication", fixture, winner, owners);
        commit_outcomes(temporary.path / "veto", fixture, winner, false);
        commit_outcomes(temporary.path / "lost-ack", fixture, winner, true);
        pending_order(temporary.path / "pending", fixture);
        shorter_reorganization(temporary.path / "shorter");
        std::cout << "reorg preparation: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
