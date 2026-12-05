// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "persistent_branch_tree.hpp"
#include <iostream>
#include <random>

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

namespace {
using namespace branch_test;
using namespace cupid::detail;

class MemoryNodes final : public BranchNodeStore {
public:
    std::map<Hash, Bytes> nodes;
    mutable std::size_t reads = 0;
    Bytes read(const Hash& id) const override {
        ++reads;
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw CoinViewError("test node missing");
        return found->second;
    }
    void put(const Hash& id, std::span<const Byte> bytes) override {
        const auto [it, inserted] = nodes.try_emplace(id, bytes.begin(), bytes.end());
        require(inserted || std::ranges::equal(it->second, bytes), "hash-addressed nodes deduplicate identical bytes");
    }
};

void check_view(const PersistentBranchView& view, const Ledger& expected,
                std::span<const OutPoint> points, std::span<const Hash> ids) {
    for (const auto& point : points) {
        const auto found = expected.coins.find(point);
        const auto value = found == expected.coins.end() ? std::nullopt : std::optional<Coin>(found->second);
        require(view.coin(point) == value, "tree coin lookup matches reference map");
    }
    for (const auto& id : ids)
        require(view.contains_transaction(id) == expected.transaction_ids.contains(id),
                "tree history lookup matches reference set");
    require(view.empty() == (expected.coins.empty() && expected.transaction_ids.empty()), "tree emptiness is exact");
}

void tree_oracle(const Hash& owner) {
    MemoryNodes store;
    std::array<OutPoint, 64> points{};
    std::array<Hash, 32> ids{};
    // Many keys share nearly all their bits; others differ at early bits.
    for (std::size_t i = 0; i < ids.size(); ++i) {
        ids[i][0] = static_cast<Byte>((i % 4) << 5);
        ids[i].back() = static_cast<Byte>(i);
        points[2 * i] = {ids[i], 0};
        points[2 * i + 1] = {ids[i], 127};
    }
    std::mt19937 random(0x91b10a0);
    Ledger expected;
    Hash root{};
    std::vector<std::pair<Hash, Ledger>> versions{{root, expected}};
    for (unsigned step = 0; step < 120; ++step) {
        // Alternate between retained versions to exercise true sibling roots.
        if (step % 11 == 0) {
            const auto& prior = versions[random() % versions.size()];
            root = prior.first;
            expected = prior.second;
        }
        LedgerDelta change;
        for (unsigned j = 0; j < 5; ++j) {
            const auto& key = points[random() % points.size()];
            if (change.spent.contains(key) || change.created.contains(key)) continue;
            const auto found = expected.coins.find(key);
            if (found != expected.coins.end()) {
                change.spent.emplace(key, found->second);
                if (random() % 2 == 0) change.created.emplace(key, Coin{{step + 1, ML_DSA_65, owner}, step, false});
            } else change.created.emplace(key, Coin{{step + 1, ML_DSA_65, owner}, step, false});
        }
        const auto& history = ids[random() % ids.size()];
        if (!expected.transaction_ids.contains(history)) change.transaction_ids.insert(history);
        const auto old_nodes = store.nodes.size();
        root = apply_branch_delta(store, root, change);
        const auto items = change.spent.size() + change.created.size() + change.transaction_ids.size();
        require(store.nodes.size() - old_nodes <= items * (BRANCH_KEY_BITS + 1),
                "bulk copy creates at most one bounded path per changed key");
        apply_expected(expected, change);
        check_view(PersistentBranchView(store, root), expected, points, ids);
        MemoryNodes rebuilt;
        const LedgerDelta all{{}, expected.coins, expected.transaction_ids};
        require(apply_branch_delta(rebuilt, {}, all) == root,
                "incremental path-copy root equals independent complete map construction");
        const auto& prior = versions[random() % versions.size()];
        check_view(PersistentBranchView(store, prior.first), prior.second, points, ids);
        versions.emplace_back(root, expected);
    }
    for (const auto& [version, ledger] : versions)
        check_view(PersistentBranchView(store, version), ledger, points, ids);
    // Every persisted node is reachable from at least one accepted version.
    std::set<Hash> visited;
    auto walk = [&](auto&& self, const Hash& node) -> void {
        if (is_zero(node) || !visited.insert(node).second) return;
        const auto& bytes = store.nodes.at(node);
        if (bytes.front() == 1) {
            Hash left{}, right{};
            std::copy_n(bytes.end() - 96, 48, left.begin());
            std::copy_n(bytes.end() - 48, 48, right.begin());
            self(self, left); self(self, right);
        }
    };
    for (const auto& [version, ledger] : versions) { (void)ledger; walk(walk, version); }
    require(visited.size() == store.nodes.size(), "bulk update retains no unreachable intermediate versions");
    std::set<Hash> marked;
    const auto mark = [&](const Hash& id) { return marked.insert(id).second; };
    for (const auto& [version, ledger] : versions) {
        (void)ledger;
        mark_branch_tree(store, version, mark);
    }
    require(marked == visited, "authenticated marking agrees with independent reachability walk");
    auto swapped = store.nodes.at(root);
    require(swapped.front() == 1, "fixture root has two children");
    std::swap_ranges(swapped.end() - 96, swapped.end() - 48, swapped.end() - 48);
    const auto wrong_prefix = tagged_hash("CupidCoin/branch-node/v1", swapped);
    store.put(wrong_prefix, swapped);
    operational_rejection("already marked children still require correct incoming prefixes", [&] {
        mark_branch_tree(store, wrong_prefix, mark);
    });

    LedgerDelta missing;
    OutPoint absent{};
    absent.txid.front() = 255;
    missing.spent.emplace(absent, Coin{{1, ML_DSA_65, owner}, 1, false});
    operational_rejection("cannot delete absent authenticated coin", [&] {
        (void)apply_branch_delta(store, root, missing);
    });
    const auto& last = versions.back();
    if (!last.second.transaction_ids.empty()) {
        LedgerDelta duplicate;
        duplicate.transaction_ids.insert(*last.second.transaction_ids.begin());
        operational_rejection("cannot add duplicate historical identifier", [&] {
            (void)apply_branch_delta(store, root, duplicate);
        });
    }
}

class Store {
public:
    explicit Store(const std::filesystem::path& path, ChainstateMode mode = ChainstateMode::persistent_branches)
        : chain(params), log(path, chain.tip(), params.network), storage(path, params) {
        storage.load(chain, log, mode);
    }
    ChainChange add(const Block& block, const std::function<void(const ChainUpdate&)>& policy = {}) {
        return storage.accept_block(chain, block, now, policy);
    }
    Chain chain;
    BlockLog log;
    Chainstate storage;
};

void selected(Node& node, const Forks& fixture) {
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
        require(node.accept_block(*block, now).tip_changed, "establish selected signed branch");
    node.submit(fixture.t);
}

Bytes root_of(Database& database, const Hash& block) {
    return database.bytes("SELECT root FROM branch_roots WHERE block_id=" + blob(block));
}

void schema_and_roots(Database& db, const Chain& chain) {
    require(db.scalar("PRAGMA user_version") == 3 &&
            db.scalar("SELECT count(*) FROM branch_roots") ==
                static_cast<sqlite3_int64>(chain.arrival_order().size()),
            "persistent schema stores exactly one root per non-genesis block");
    db.ledger(chain.ledger());
    for (const auto& id : chain.arrival_order()) {
        const auto& entry = chain.entry(id);
        require(!entry.has_resident_delta() && entry.undo_hash().has_value(),
                "authenticated branch entries retain checked undo metadata, not decoded deltas");
    }
}

struct StartupTrace {
    static constexpr std::string_view ordered =
        "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival";
    static constexpr std::string_view node = "SELECT node FROM branch_nodes WHERE hash=?1";
    std::size_t ordered_scans = 0, completed_scans = 0, body_reads = 0, undo_reads = 0, root_reads = 0;
    std::size_t selected_nodes = 0;
    bool pinned = true;
    static int trace(unsigned event, void* opaque, void* statement, void*) noexcept {
        auto& self = *static_cast<StartupTrace*>(opaque);
        auto* query = static_cast<sqlite3_stmt*>(statement);
        const auto* sql = sqlite3_sql(query);
        if (!sql) return 0;
        const std::string_view text(sql);
        if (event == SQLITE_TRACE_PROFILE) {
            if (text == ordered) ++self.completed_scans;
            return 0;
        }
        if (event != SQLITE_TRACE_STMT) return 0;
        if (text == ordered)
            ++self.ordered_scans;
        else if (text == "SELECT body,body_hash FROM blocks WHERE id=?1") ++self.body_reads;
        else if (text == "SELECT work,undo,state_hash FROM blocks WHERE id=?1") ++self.undo_reads;
        else if (text == "SELECT root FROM branch_roots WHERE block_id=?1") ++self.root_reads;
        else if (text == node) {
            if (self.completed_scans != 0) ++self.selected_nodes;
        }
        else return 0;
        auto* database = sqlite3_db_handle(query);
        self.pinned &= sqlite3_get_autocommit(database) == 0 &&
                       sqlite3_txn_state(database, "main") == SQLITE_TXN_READ;
        return 0;
    }
};

void startup_replays_ordered_records(const std::filesystem::path& path, const Forks& fixture) {
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        fixture.before_win(node);
    }
    const auto expected = fixture.before_win();
    const auto& ledger = fixture.states.at(id(fixture.a4));
    const auto leaves = ledger.coins.size() + ledger.transaction_ids.size();
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::indexed_metadata}) {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(path, chain.tip(), params.network);
        Chainstate store(path, params);
        StartupTrace trace;
        require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
                                StartupTrace::trace, &trace) == SQLITE_OK,
                "observe authenticated startup record and root queries");
        store.load(chain, log, mode);
        sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
        require(trace.pinned && trace.ordered_scans == 1 && trace.completed_scans == 1 &&
                    trace.body_reads == 0 && trace.undo_reads == 0 &&
                    trace.root_reads >= expected.arrival_count() && trace.selected_nodes == 2 * leaves - 1,
                "startup verifies history once and materializes the complete selected tree without a second undo pass");
        const auto report = store.startup_storage_report();
        require(report && report->block_records == expected.arrival_count() &&
                    report->branch_roots_verified == expected.arrival_count() &&
                    report->selected_coins == ledger.coins.size() &&
                    report->selected_transaction_ids == ledger.transaction_ids.size() && chain.ledger() == ledger &&
                    chain.indexed_metadata() == (mode == ChainstateMode::indexed_metadata) && !chain.disk_selected(),
                "streamed replay verifies every branch and preserves the selected ledger");
        chain_is(chain, expected, Hash{});
        require_closed(capture.get());
    }
    {
        Database db(path);
        auto wrong = fixture.deltas.at(id(fixture.b3));
        ++wrong.spent.begin()->second.output.amount;
        const auto bytes = stored_delta(wrong);
        const auto block = id(fixture.b3);
        const auto work = db.bytes("SELECT work FROM blocks WHERE id=" + blob(block));
        const auto hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {block, work, bytes});
        db.execute("UPDATE blocks SET undo=" + blob(bytes) + ",state_hash=" + blob(hash) +
                   " WHERE id=" + blob(block));
    }
    rejects("streamed consensus replay rejects a checksummed but false inactive undo", [&] {
        Node node(path, params);
    }, "delta");
    { Node repaired(path, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Node reopened(path, params, ChainstateMode::indexed_metadata);
        require(reopened.accept_block(fixture.b5, now).tip_changed &&
                    reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
                "restored indexed resident state supports the independently specified winning fork");
        require(!reopened.accept_block(fixture.a5, now).tip_changed &&
                    reopened.accept_block(fixture.a6, now).tip_changed &&
                    reopened.chain().ledger() == fixture.states.at(id(fixture.a6)),
                "restored indexed resident state supports reverse reorganization");
        reopened.verify();
    }
    Node reopened(path, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.a6)),
            "ordinary restart preserves the indexed resident reorganization");
    reopened.verify();
}

void startup_genesis_and_v2(const std::filesystem::path& base, const Forks& fixture) {
    const auto empty = base / "genesis";
    { Store initial(empty); }
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::indexed_metadata}) {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(empty, chain.tip(), params.network);
        Chainstate store(empty, params);
        StartupTrace trace;
        require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
                                StartupTrace::trace, &trace) == SQLITE_OK,
                "observe empty authenticated restoration");
        store.load(chain, log, mode);
        sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
        const auto report = store.startup_storage_report();
        require(trace.pinned && trace.ordered_scans == 1 && trace.completed_scans == 1 &&
                    trace.body_reads == 0 && trace.undo_reads == 0 && trace.selected_nodes == 0 &&
                    chain.tip() == id(fixture.genesis) && chain.arrival_count() == 0 && chain.ledger() == Ledger{} &&
                    report && report->block_records == 0 && report->branch_roots_verified == 0 &&
                    report->selected_coins == 0 && report->selected_transaction_ids == 0,
                "genesis restoration authenticates the empty root without inventing tree reads");
        require_closed(capture.get());
    }

    const auto legacy = base / "v2";
    { Node initial(legacy, params); fixture.before_win(initial); }
    ConnectionCapture capture;
    Chain chain(params);
    BlockLog log(legacy, chain.tip(), params.network);
    Chainstate store(legacy, params);
    StartupTrace trace;
    require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE,
                            StartupTrace::trace, &trace) == SQLITE_OK,
            "observe schema-v2 restoration");
    store.load(chain, log, ChainstateMode::normal);
    sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
    const auto expected = fixture.before_win();
    require(trace.pinned && trace.ordered_scans == 1 && trace.completed_scans == 1 && trace.body_reads == 0 &&
                trace.undo_reads == expected.tip_header().height && trace.root_reads == 0 &&
                trace.selected_nodes == 0 && !store.persistent_branches() &&
                Database(capture.get()).scalar("PRAGMA user_version") == 2,
            "schema-v2 keeps its existing selected undo restoration");
    chain_is(chain, expected, Hash{});
    require_closed(capture.get());
}

struct StartupRows {
    sqlite3_int64 version = 0;
    std::array<std::vector<Bytes>, 6> tables;
    explicit StartupRows(const Database& database) : version(database.scalar("PRAGMA user_version")) {
        const std::array queries{
            std::pair{"SELECT CAST(key AS BLOB),value FROM metadata ORDER BY key", 2},
            std::pair{"SELECT CAST(arrival AS BLOB),id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival", 7},
            std::pair{"SELECT outpoint,value,checksum FROM coins ORDER BY outpoint", 3},
            std::pair{"SELECT id FROM transaction_ids ORDER BY id", 1},
            std::pair{"SELECT block_id,root FROM branch_roots ORDER BY block_id", 2},
            std::pair{"SELECT hash,node FROM branch_nodes ORDER BY hash", 2}};
        for (std::size_t index = 0; index < queries.size(); ++index) {
            Query query(database.handle, queries[index].first);
            while (query.row())
                for (int column = 0; column < queries[index].second; ++column)
                    tables[index].push_back(query.bytes(column));
        }
    }
    bool operator==(const StartupRows&) const = default;
};

enum class StartupFailure { allocation, read, cleanup, allocation_and_cleanup };

class StartupMaterializationFault {
public:
    StartupMaterializationFault(sqlite3* database, StartupFailure failure)
        : database_(database), failure_(failure) {
        require(sqlite3_trace_v2(database_, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE, trace, this) == SQLITE_OK,
                "observe final selected-tree materialization");
        if (sqlite3_set_authorizer(database_, authorize, this) != SQLITE_OK) {
            sqlite3_trace_v2(database_, 0, nullptr, nullptr);
            throw Error("cannot install startup cleanup fault");
        }
    }
    ~StartupMaterializationFault() { stop(); }
    void stop() noexcept {
        if (!database_) return;
        sqlite3_trace_v2(database_, 0, nullptr, nullptr);
        sqlite3_progress_handler(database_, 0, nullptr, nullptr);
        sqlite3_set_authorizer(database_, nullptr, nullptr);
        database_ = nullptr;
    }
    StartupTrace observed;
    bool reached = false, read_failed = false;
    unsigned denied_rollbacks = 0;
private:
    static int trace(unsigned event, void* opaque, void* statement, void* detail) noexcept {
        auto& self = *static_cast<StartupMaterializationFault*>(opaque);
        StartupTrace::trace(event, &self.observed, statement, detail);
        if (event != SQLITE_TRACE_STMT || self.reached || self.observed.completed_scans != 1) return 0;
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql || std::string_view(sql) != StartupTrace::node) return 0;
        self.reached = true;
        if (self.failure_ == StartupFailure::allocation || self.failure_ == StartupFailure::allocation_and_cleanup) {
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
        } else if (self.failure_ == StartupFailure::read) {
            // Interrupt this node's VM, once. Cleanup must remain executable.
            sqlite3_progress_handler(self.database_, 1, progress, &self);
        }
        return 0;
    }
    static int progress(void* opaque) noexcept {
        auto& self = *static_cast<StartupMaterializationFault*>(opaque);
        if (self.read_failed) return 0;
        self.read_failed = true;
        return 1;
    }
    static int authorize(void* opaque, int action, const char* verb,
                         const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<StartupMaterializationFault*>(opaque);
        if (self.reached && action == SQLITE_TRANSACTION && verb && std::string_view(verb) == "ROLLBACK" &&
            (self.failure_ == StartupFailure::cleanup || self.failure_ == StartupFailure::allocation_and_cleanup)) {
            ++self.denied_rollbacks;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    sqlite3* database_;
    StartupFailure failure_;
};

void startup_materialization_failures(const std::filesystem::path& path, const Forks& fixture) {
    { Node initial(path, params, ChainstateMode::persistent_branches); fixture.before_win(initial); }
    const auto expected = fixture.before_win();
    Database witness(path);
    const StartupRows before(witness);
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::indexed_metadata}) {
        for (const auto failure : {StartupFailure::allocation, StartupFailure::read,
                                   StartupFailure::cleanup, StartupFailure::allocation_and_cleanup}) {
            const bool allocation = failure == StartupFailure::allocation || failure == StartupFailure::allocation_and_cleanup;
            const bool cleanup = failure == StartupFailure::cleanup || failure == StartupFailure::allocation_and_cleanup;
            ConnectionCapture capture;
            Chain chain(params);
            BlockLog log(path, chain.tip(), params.network);
            Chainstate store(path, params);
            const auto changes = sqlite3_total_changes64(capture.get());
            StartupMaterializationFault fault(capture.get(), failure);
            bool bad_allocation = false, storage_error = false;
            {
                allocation_fault::Scope reset;
                try { store.load(chain, log, mode); }
                catch (const std::bad_alloc&) { bad_allocation = true; }
                catch (const CoinViewError&) { storage_error = true; }
            }
            fault.stop();
            require(fault.reached && fault.observed.completed_scans == 1 && fault.observed.pinned &&
                        fault.observed.selected_nodes > 0 && fault.observed.undo_reads == 0 &&
                        bad_allocation == allocation && storage_error == !allocation &&
                        (failure != StartupFailure::read || fault.read_failed),
                    "startup failure is reached after history validation and preserves its exception type");
            require(chain.tip() == id(fixture.genesis) && chain.arrival_count() == 0 && chain.ledger() == Ledger{} &&
                        !chain.indexed_metadata() && !store.loaded_cache() &&
                        sqlite3_total_changes64(capture.get()) == changes && StartupRows(witness) == before,
                    "failed selected materialization publishes no Chain and changes no primary row");
            if (cleanup) {
                require(fault.denied_rollbacks > 0 && sqlite3_get_autocommit(capture.get()) == 0 &&
                            sqlite3_txn_state(capture.get(), "main") == SQLITE_TXN_READ,
                        "denied startup cleanup leaves a real unresolved read transaction");
                rejects("unresolved startup cleanup requires reopen", [&] { store.load(chain, log, mode); }, "reopen");
                require(sqlite3_exec(capture.get(), "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK,
                        "test releases its denied startup transaction");
                require_closed(capture.get());
                rejects("manual cleanup does not clear startup failure", [&] { store.load(chain, log, mode); }, "reopen");
            } else {
                require_closed(capture.get());
                store.load(chain, log, mode);
                chain_is(chain, expected, Hash{});
                require(chain.ledger() == fixture.states.at(id(fixture.a4)) && store.loaded_cache(),
                        "clean startup rollback permits exact retry on the same store");
                require_closed(capture.get());
            }
        }
        Node reopened(path, params, mode);
        chain_is(reopened.chain(), expected, Hash{});
        reopened.verify();
    }
    require(StartupRows(witness) == before, "all failed and successful read-only restores preserve exact primary rows");
}

void startup_selected_snapshot(const std::filesystem::path& path, const Hash& owner) {
    const auto funding = candidate(genesis_block(params).header, owner, 71, {}, 0,
                                   std::vector<Amount>(MAX_OUTPUTS, 2));
    Ledger expected;
    apply_expected(expected, reward_delta(funding));
    { Node initial(path, params, ChainstateMode::persistent_branches); initial.accept_block(funding, now); }
    Database writer(path);
    {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(path, chain.tip(), params.network);
        Chainstate store(path, params);
        struct Observation { sqlite3* writer; bool pinned = false; int result = SQLITE_ERROR; } observation{writer.handle};
        const auto trace = [](unsigned, void* opaque, void* statement, void*) noexcept -> int {
            const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
            if (sql && std::string_view(sql) == "SELECT id FROM transaction_ids ORDER BY id") {
                auto& value = *static_cast<Observation*>(opaque);
                auto* reader = sqlite3_db_handle(static_cast<sqlite3_stmt*>(statement));
                value.pinned = sqlite3_get_autocommit(reader) == 0 &&
                               sqlite3_txn_state(reader, "main") == SQLITE_TXN_READ;
                value.result = sqlite3_exec(value.writer, "DELETE FROM transaction_ids", nullptr, nullptr, nullptr);
            }
            return 0;
        };
        require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, trace, &observation) == SQLITE_OK,
                "observe v3 selected SQL comparison during a separate WAL commit");
        store.load(chain, log, ChainstateMode::normal);
        sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
        require(observation.pinned && observation.result == SQLITE_OK && chain.tip() == id(funding) &&
                    chain.ledger() == expected && expected.coins.size() == MAX_OUTPUTS && store.loaded_cache(),
                "v3 tree materialization and complete SQL comparison share the original pinned snapshot");
        require_closed(capture.get());
    }
    ConnectionCapture capture;
    Chain chain(params);
    BlockLog log(path, chain.tip(), params.network);
    Chainstate store(path, params);
    const auto reject = [&](std::string_view reason) {
        rejects("damaged v3 selected state cannot publish a restored Chain", [&] {
            store.load(chain, log, ChainstateMode::normal);
        }, reason);
        require(chain.tip() == id(genesis_block(params)) && chain.arrival_count() == 0 &&
                    chain.ledger() == Ledger{} && !store.loaded_cache(),
                "rejected v3 restoration keeps its destination unpublished");
        require_closed(capture.get());
    };
    reject("transaction history");
    writer.execute("INSERT INTO transaction_ids VALUES(zeroblob(48))");
    reject("transaction history");
    writer.execute("DELETE FROM transaction_ids");
    writer.execute("INSERT INTO transaction_ids VALUES(" + blob(*expected.transaction_ids.begin()) + ")");
    Hash trailing{};
    trailing.fill(0xff);
    require(expected.transaction_ids.size() == 1 && *expected.transaction_ids.rbegin() < trailing,
            "surplus history identifier is distinct and sorts after the retained correct identifier");
    writer.execute("INSERT INTO transaction_ids VALUES(" + blob(trailing) + ")");
    reject("transaction history");
    writer.execute("DELETE FROM transaction_ids WHERE id=" + blob(trailing));
    const auto& [point, original] = *expected.coins.rbegin();
    auto changed = original;
    ++changed.output.amount;
    writer.put_coin(point, changed);
    reject("UTXO");
    writer.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(point)));
    reject("UTXO");
    writer.put_coin(point, original);
    const OutPoint extra{Hash{}, 0};
    writer.put_coin(extra, original);
    reject("UTXO");
    writer.execute("DELETE FROM coins WHERE outpoint=" + blob(stored_point(extra)));
    const auto root = root_of(writer, id(funding));
    writer.execute("DELETE FROM branch_roots");
    reject("root");
    writer.execute("INSERT INTO branch_roots VALUES(" + blob(id(funding)) + "," + blob(root) + ")");
    writer.execute("PRAGMA foreign_keys=OFF");
    writer.execute("INSERT INTO branch_roots VALUES(zeroblob(48)," + blob(root) + ")");
    reject("root set");
    writer.execute("DELETE FROM branch_roots WHERE block_id=zeroblob(48)");
    const auto root_node = writer.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(root));
    writer.execute("DELETE FROM branch_nodes WHERE hash=" + blob(root));
    reject("node");
    writer.execute("INSERT INTO branch_nodes VALUES(" + blob(root) + "," + blob(root_node) + ")");
    auto corrupt_node = root_node;
    corrupt_node.back() ^= 1;
    writer.execute("UPDATE branch_nodes SET node=" + blob(corrupt_node) + " WHERE hash=" + blob(root));
    reject("node");
    writer.execute("UPDATE branch_nodes SET node=" + blob(root_node) + " WHERE hash=" + blob(root));
    writer.execute("DROP INDEX coins_by_owner");
    reject("owner index");
    writer.execute("CREATE INDEX coins_by_owner ON coins(substr(value,11,48))");
    store.load(chain, log, ChainstateMode::normal);
    require(chain.tip() == id(funding) && chain.ledger() == expected && store.loaded_cache(),
            "repaired v3 selected state permits exact retry without bypassing comparison");
    require_closed(capture.get());
}

void startup_invalid_signature(const std::filesystem::path& path, const Forks& fixture) {
    { Node initial(path, params, ChainstateMode::persistent_branches); fixture.before_win(initial); }
    Database writer(path);
    const StartupRows original(writer);
    const auto original_id = id(fixture.b4);
    const auto root = root_of(writer, original_id);
    const auto work = writer.bytes("SELECT work FROM blocks WHERE id=" + blob(original_id));
    const auto undo = writer.bytes("SELECT undo FROM blocks WHERE id=" + blob(original_id));
    const auto original_hash = writer.bytes("SELECT state_hash FROM blocks WHERE id=" + blob(original_id));
    auto invalid = fixture.b4;
    invalid.transactions.back().inputs.front().signature.front() ^= 1;
    remine(invalid);
    const auto invalid_id = id(invalid);
    require(invalid_id != original_id &&
                transaction_id(invalid.transactions.back()) == transaction_id(fixture.b4.transactions.back()),
            "invalid witness changes the block commitment without changing its ledger delta");
    const auto replace = [&](const Hash& from, const Block& to, std::span<const Byte> state_hash) {
        const auto body = encode_block(to);
        writer.execute("BEGIN");
        writer.execute("DELETE FROM branch_roots WHERE block_id=" + blob(from));
        writer.execute("UPDATE blocks SET id=" + blob(id(to)) + ",body=" + blob(body) +
                       ",body_hash=" + blob(block_body_checksum(body)) + ",state_hash=" + blob(state_hash) +
                       " WHERE id=" + blob(from));
        writer.execute("INSERT INTO branch_roots VALUES(" + blob(id(to)) + "," + blob(root) + ")");
        writer.execute("COMMIT");
    };
    const auto invalid_hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {invalid_id, work, undo});
    replace(original_id, invalid, invalid_hash);
    const StartupRows damaged(writer);
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::indexed_metadata}) {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(path, chain.tip(), params.network);
        Chainstate store(path, params);
        rejects("ordinary v3 startup rechecks inactive signatures despite consistent stored commitments", [&] {
            store.load(chain, log, mode);
        }, "signature");
        require(chain.tip() == id(fixture.genesis) && chain.arrival_count() == 0 && chain.ledger() == Ledger{} &&
                    !store.loaded_cache() && StartupRows(writer) == damaged,
                "signature rejection publishes no selected state and preserves the stored evidence");
        require_closed(capture.get());
    }
    rejects("independent reindex also rejects the invalid canonical witness", [&] {
        Node invalid_node(path, params, ChainstateMode::reindex);
    }, "signature");
    require(StartupRows(writer) == damaged, "failed reindex does not repair an invalid canonical body");
    replace(invalid_id, fixture.b4, original_hash);
    require(StartupRows(writer) == original, "fixture repair restores every original primary row");
    Node reopened(path, params);
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.a4)),
            "valid signed history restores its independently specified selected state");
    reopened.verify();
}

void migration_and_policy(const std::filesystem::path& path, const Forks& fixture) {
    Bytes pending;
    {
        Node node(path, params);
        selected(node, fixture);
        node.accept_block(fixture.b2, now);
        pending = read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES);
        require(!node.persistent_branches(), "reference store is unupgraded");
    }
    {
        ConnectionCapture capture;
        Node node(path, params, ChainstateMode::persistent_branches);
        require(node.persistent_branches() && node.chain().tip() == id(fixture.a4),
                "activation replays every stored branch without changing selection");
        require(node.startup_storage_report() && node.startup_storage_report()->branch_roots_verified == 5,
                "migration reports the additional fully validated root records");
        Database db(path);
        schema_and_roots(db, node.chain());
        require(node.accept_block(fixture.b3, now).added && !node.chain().is_active(id(fixture.b3)),
                "ordinary losing import uses a previously migrated side root");
        require(node.accept_block(fixture.b4, now).added && node.chain().tip() == id(fixture.a4),
                "equal work preserves selected tip");
        require(read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == pending,
                "losing imports do not publish pending state");
        require_closed(capture.get());
        node.verify();
    }
    {
        Node node(path, params); // normal reopen verifies roots and enables v3 automatically
        require(node.persistent_branches() && node.startup_storage_report() &&
                node.startup_storage_report()->branch_roots_verified == 7,
                "persistent format survives normal restart with full root verification");
        require(node.accept_block(fixture.b5, now).tip_changed, "winning branch uses ordinary policy publication");
        require(node.chain().ledger() == fixture.states.at(id(fixture.b5)), "winner has independently specified ledger");
        pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
        require(!node.accept_block(fixture.a5, now).tip_changed &&
                node.accept_block(fixture.a6, now).tip_changed, "a previously disconnected root can win again");
        require(node.chain().ledger() == fixture.states.at(id(fixture.a6)), "return reorganization is exact");
        Database db(path);
        schema_and_roots(db, node.chain());
        for (const auto& id : node.chain().arrival_order())
            require(*node.chain().delta(id) == fixture.deltas.at(id),
                    "every retained branch undo is independently available after both reorganizations");
        node.verify();
    }
    Node reopened(path, params);
    Database db(path);
    schema_and_roots(db, reopened.chain());
    reopened.verify();
}

void staged_roots(const std::filesystem::path& path, const Forks& fixture) {
    const std::array batch{fixture.b3, fixture.b4};
    {
        ConnectionCapture capture;
        Node node(path, params, ChainstateMode::persistent_branches);
        selected(node, fixture);
        node.accept_block(fixture.b2, now);
        const Snapshot before(node);
        // The first parent is already a losing branch. The batch spends a
        // funding output absent on the selected branch, and then spends a
        // staged output. No selected ledger or cold undo lookup is allowed.
        const auto deny = [](void* opaque, int operation, const char* table, const char* column,
                             const char*, const char*) -> int {
            if (operation == SQLITE_READ && table &&
                (std::string_view(table) == "coins" || std::string_view(table) == "transaction_ids" ||
                 (std::string_view(table) == "blocks" && column && std::string_view(column) == "undo"))) {
                ++*static_cast<unsigned*>(opaque);
                return SQLITE_DENY;
            }
            return SQLITE_OK;
        };
        unsigned denied = 0;
        require(sqlite3_set_authorizer(capture.get(), deny, &denied) == SQLITE_OK,
                "deny selected ledger and historical undo reads during authenticated batch");
        require(node.try_accept_losing_batch(batch, now) == batch.size() && denied == 0,
                "signed batch commits from the side parent's root without selected or undo reads");
        require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK,
                "remove batch read denial");
        require(node.chain().tip() == before.chain.tip() && node.chain().ledger() == before.chain.ledger() &&
                encoded(node.pending()) == before.pending &&
                read_file(path / "mempool.dat", MAX_MEMPOOL_BYTES) == before.file,
                "batch preserves selected ledger and pending state");
        require_closed(capture.get());
        Database db(path);
        schema_and_roots(db, node.chain());
        for (const auto& block : batch)
            require(*node.chain().delta(id(block)) == fixture.deltas.at(id(block)),
                    "staged undo agrees with independently specified delta");
        node.verify();
    }
    Node reopened(path, params);
    require(reopened.persistent_branches() && reopened.chain().contains(id(fixture.b4)),
            "reopen verifies the staged roots and canonical history");
    require(reopened.accept_block(fixture.b5, now).tip_changed, "ordinary winner extends staged persistent roots");
    require(reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
            "staged winner has the independently specified selected ledger");
    Database db(path);
    schema_and_roots(db, reopened.chain());
    pending_is(reopened.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
    reopened.verify();
}

struct StagedRootTrace {
    unsigned blocks = 0, roots = 0, final_reads = 0, commits = 0;
    unsigned expected_roots = 0;
    bool armed = false, interrupted = false;

    static int trace(unsigned, void* opaque, void* statement, void*) noexcept {
        auto& self = *static_cast<StagedRootTrace*>(opaque);
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql) return 0;
        const std::string_view query(sql);
        if (query.starts_with("INSERT INTO blocks(")) ++self.blocks;
        if (query.starts_with("INSERT INTO branch_roots(")) ++self.roots;
        if (query == "COMMIT") ++self.commits;
        if (query == "SELECT node FROM branch_nodes WHERE hash=?1" &&
            self.roots == self.expected_roots) {
            ++self.final_reads;
            // Original root and selected root are checked first. Interrupt
            // the next read, during independent first-touch verification.
            if (self.final_reads == 3) self.armed = true;
        }
        return 0;
    }
    static int progress(void* opaque) noexcept {
        auto& self = *static_cast<StagedRootTrace*>(opaque);
        if (!self.armed || self.interrupted) return 0;
        self.interrupted = true;
        return 1;
    }
};

void staged_root_faults(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    Store store(path);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4, &fixture.b2})
        store.add(*block);
    const auto old = store.chain;
    const std::array batch{fixture.b3, fixture.b4};
    Database db(path);
    const auto old_nodes = db.scalar("SELECT count(*) FROM branch_nodes");
    const auto old_roots = db.scalar("SELECT count(*) FROM branch_roots");
    const auto unchanged = [&] {
        require_closed(capture.get());
        for (const auto& block : batch) chain_is(store.chain, old, id(block));
        require(db.tip() == old.tip() && db.scalar("SELECT count(*) FROM blocks") == old_roots &&
                db.scalar("SELECT count(*) FROM branch_roots") == old_roots &&
                db.scalar("SELECT count(*) FROM branch_nodes") == old_nodes,
                "failed authenticated batch leaves no durable body, root or tree node");
        db.ledger(old.ledger());
    };
    auto invalid = batch;
    invalid.back().transactions.front().outputs.front().amount += 100'000;
    remine(invalid.back());
    StagedRootTrace invalid_trace;
    invalid_trace.expected_roots = static_cast<unsigned>(batch.size());
    require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, StagedRootTrace::trace, &invalid_trace) == SQLITE_OK,
            "trace writes during invalid batch");
    rejects("invalid signed batch tail rejects every candidate", [&] {
        store.storage.accept_losing_batch(store.chain, invalid, now);
    });
    sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
    require(invalid_trace.blocks == 0 && invalid_trace.roots == 0 && invalid_trace.commits == 0,
            "invalid tail rejects before candidate writes");
    unchanged();

    db.execute("CREATE TRIGGER fail_last_root BEFORE INSERT ON branch_roots WHEN NEW.block_id=" +
        blob(id(batch.back())) + " BEGIN SELECT RAISE(ABORT,'injected final root failure'); END");
    rejects("last root insertion aborts all previous candidate writes", [&] {
        store.storage.accept_losing_batch(store.chain, batch, now);
    }, "injected final root failure");
    unchanged();
    db.execute("DROP TRIGGER fail_last_root");

    StagedRootTrace final_trace;
    final_trace.expected_roots = static_cast<unsigned>(batch.size());
    require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, StagedRootTrace::trace, &final_trace) == SQLITE_OK,
            "trace independent postwrite root reads");
    sqlite3_progress_handler(capture.get(), 1, StagedRootTrace::progress, &final_trace);
    operational_rejection("interrupt independent authenticated reread after all root writes", [&] {
        store.storage.accept_losing_batch(store.chain, batch, now);
    });
    sqlite3_progress_handler(capture.get(), 0, nullptr, nullptr);
    sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
    require(final_trace.blocks == batch.size() && final_trace.roots == batch.size() &&
            final_trace.interrupted && final_trace.commits == 0,
            "postwrite fault reaches actual authenticated reread before commit");
    unchanged();

    const auto original_root = root_of(db, id(fixture.b2));
    db.execute("CREATE TRIGGER substitute_parent_root AFTER INSERT ON branch_roots WHEN NEW.block_id=" +
        blob(id(batch.back())) + " BEGIN UPDATE branch_roots SET root=" + blob(root_of(db, id(fixture.a2))) +
        " WHERE block_id=" + blob(id(fixture.b2)) + "; END");
    operational_rejection("postwrite substitution of original parent mapping is rejected", [&] {
        store.storage.accept_losing_batch(store.chain, batch, now);
    });
    unchanged();
    require(root_of(db, id(fixture.b2)) == original_root, "rollback restores original authenticated parent mapping");
    db.execute("DROP TRIGGER substitute_parent_root");

    // Damage a first-parent coin leaf only after the last candidate has
    // derived its own root. Its old hash is still reachable from the parent.
    Bytes key{0, 0};
    const auto point_bytes = stored_point(point(fixture.funding.transactions.front()));
    key.insert(key.end(), point_bytes.begin(), point_bytes.end());
    const auto leaf_hash = db.bytes("SELECT hash FROM branch_nodes WHERE substr(node,1,54)=" + blob(key));
    const auto leaf = db.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(leaf_hash));
    db.execute("CREATE TRIGGER damage_parent_leaf AFTER INSERT ON branch_roots WHEN NEW.block_id=" +
        blob(id(batch.back())) + " BEGIN UPDATE branch_nodes SET node=zeroblob(length(node)) WHERE hash=" +
        blob(leaf_hash) + "; END");
    bool detected = false;
    try { store.storage.accept_losing_batch(store.chain, batch, now); }
    catch (const CoinViewError& error) {
        detected = std::string_view(error.what()).find("content hash mismatch") != std::string_view::npos;
    }
    require(detected, "final first-touch reread detects damage to an original coin leaf");
    unchanged();
    require(db.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(leaf_hash)) == leaf,
            "rollback restores original authenticated coin bytes");
    db.execute("DROP TRIGGER damage_parent_leaf");

    WalHook hook(capture.get(), WalAction::deny_allocation);
    {
        allocation_fault::Scope scope;
        const auto count = store.storage.accept_losing_batch(store.chain, batch, now);
        if (count != batch.size()) std::terminate();
    }
    hook.stop();
    require(hook.calls == 1, "authenticated batch publication needs no allocation after acknowledgement");
    require_closed(capture.get());
    require(store.add(fixture.b5).tip_changed, "batch roots remain usable by a later winner");
    require(store.chain.ledger() == fixture.states.at(id(fixture.b5)), "winner ledger matches fixture");
    store.storage.verify_branch_state(store.chain);
}

void staged_unexpected_write(const std::filesystem::path& path, const Forks& fixture) {
    const std::array batch{fixture.b3, fixture.b4};
    {
        ConnectionCapture capture;
        Store store(path);
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4, &fixture.b2})
            store.add(*block);
        const auto old = store.chain;
        Database db(path);
        const auto old_nodes = db.scalar("SELECT count(*) FROM branch_nodes");
        const auto untouched = point(fixture.funding.transactions.front(), 2);
        db.execute("CREATE TRIGGER mutate_selected AFTER INSERT ON branch_roots WHEN NEW.block_id=" +
            blob(id(batch.back())) + " BEGIN UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" +
            blob(stored_point(untouched)) + "; END");
        operational_rejection("unexpected selected write cannot accompany authenticated batch", [&] {
            store.storage.accept_losing_batch(store.chain, batch, now);
        });
        require_closed(capture.get());
        for (const auto& block : batch) chain_is(store.chain, old, id(block));
        require(db.tip() == old.tip() && db.scalar("SELECT count(*) FROM blocks") == 5 &&
                db.scalar("SELECT count(*) FROM branch_roots") == 5 &&
                db.scalar("SELECT count(*) FROM branch_nodes") == old_nodes,
                "unexpected write rolls back all speculative tree nodes and roots");
        db.ledger(old.ledger());
        rejects("unexpected write requires reopening", [&] { store.storage.require_usable(); }, "reopen");
        db.execute("DROP TRIGGER mutate_selected");
    }
    Store reopened(path);
    require(reopened.storage.accept_losing_batch(reopened.chain, batch, now) == batch.size(),
            "reopen after removal of unexpected write allows exact batch retry");
}

void independent_undo_authority(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    Node node(path, params, ChainstateMode::persistent_branches);
    selected(node, fixture);
    node.accept_block(fixture.b2, now);
    const auto deny = [](void* opaque, int operation, const char* table, const char* column,
                         const char*, const char*) -> int {
        auto& reads = *static_cast<unsigned*>(opaque);
        if (operation == SQLITE_READ && table && column &&
            std::string_view(table) == "blocks" && std::string_view(column) == "undo") {
            ++reads;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    };
    unsigned denied = 0;
    require(sqlite3_set_authorizer(capture.get(), deny, &denied) == SQLITE_OK,
            "deny historical undo queries without blocking authenticated tree reads");
    require(node.accept_block(fixture.b3, now).added &&
            node.accept_block(fixture.b4, now).added && denied == 0,
            "ordinary authenticated losers and ties do not read historical undo");
    const Snapshot before(node);
    operational_rejection("winner still requires independently checked historical undo", [&] {
        node.accept_block(fixture.b5, now);
    });
    require(denied > 0, "winning reorganization reaches the undo provider");
    require(sqlite3_set_authorizer(capture.get(), nullptr, nullptr) == SQLITE_OK,
            "remove undo read fault");
    require_closed(capture.get());
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b5));
    Database db(path);
    schema_and_roots(db, node.chain());
    require(db.scalar("SELECT count(*) FROM branch_roots WHERE block_id=" + blob(id(fixture.b5))) == 0,
            "failed winner has no speculative root");
    require(node.accept_block(fixture.b5, now).tip_changed,
            "repair permits exact reorganization with cold undo");
    schema_and_roots(db, node.chain());
    node.verify();
}

void corrupt_live(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    Node node(path, params, ChainstateMode::persistent_branches);
    selected(node, fixture);
    node.accept_block(fixture.b2, now);
    const Snapshot before(node);
    Database db(path);
    const auto root = root_of(db, id(fixture.b2));
    const auto sibling = root_of(db, id(fixture.a2));
    db.execute("UPDATE branch_roots SET root=" + blob(sibling) + " WHERE block_id=" + blob(id(fixture.b2)));
    operational_rejection("a valid but substituted sibling root cannot authorize a spend", [&] {
        node.accept_block(fixture.b3, now);
    });
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b3));
    require_closed(capture.get());
    db.execute("UPDATE branch_roots SET root=" + blob(root) + " WHERE block_id=" + blob(id(fixture.b2)));
    // The funding coin leaf is a descendant of the authenticated side parent.
    Bytes key{0, 0};
    const auto point_bytes = stored_point(point(fixture.funding.transactions.front()));
    key.insert(key.end(), point_bytes.begin(), point_bytes.end());
    const auto leaf_hash = db.bytes("SELECT hash FROM branch_nodes WHERE substr(node,1,54)=" + blob(key));
    const auto leaf = db.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(leaf_hash));
    db.execute("UPDATE branch_nodes SET node=zeroblob(length(node)) WHERE hash=" + blob(leaf_hash));
    operational_rejection("corrupt descendant fails before accepting a signed payment", [&] {
        node.accept_block(fixture.b3, now);
    });
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b3));
    require_closed(capture.get());
    db.execute("UPDATE branch_nodes SET node=" + blob(leaf) + " WHERE hash=" + blob(leaf_hash));
    const auto root_node = db.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(root));
    require(root_node.front() == 1, "mixed coin/history root is a branch");
    const Bytes history_child(root_node.end() - 48, root_node.end());
    const auto history_node = db.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(history_child));
    db.execute("DELETE FROM branch_nodes WHERE hash=" + blob(history_child));
    operational_rejection("missing history subtree is an error, not absence", [&] {
        node.accept_block(fixture.b3, now);
    });
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b3));
    require_closed(capture.get());
    db.execute("INSERT INTO branch_nodes(hash,node) VALUES(" + blob(history_child) + "," + blob(history_node) + ")");
    require(node.accept_block(fixture.b3, now).added, "repair permits exact retry");
    node.verify();
}

void corrupt_reopen_and_rebuild(const std::filesystem::path& path, const Forks& fixture) {
    Bytes expected;
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        fixture.before_win(node);
        Database db(path);
        expected = root_of(db, id(fixture.b3));
        db.execute("UPDATE branch_roots SET root=" + blob(root_of(db, id(fixture.a3))) +
                   " WHERE block_id=" + blob(id(fixture.b3)));
        operational_rejection("independent verify rejects stored substituted root", [&] { node.verify(); });
    }
    rejects("normal open cannot trust a substituted root", [&] { Node node(path, params); }, "root");
    {
        Node node(path, params, ChainstateMode::reindex);
        Database db(path);
        require(node.persistent_branches() && root_of(db, id(fixture.b3)) == expected,
                "reindex deterministically rebuilds derived tree and preserves v3 format");
        schema_and_roots(db, node.chain());
        node.verify();
        require(node.accept_block(fixture.b5, now).tip_changed, "repaired history can win");
    }
    Node reopened(path, params);
    reopened.verify();
}

void reindex_rejects_mutations(const std::filesystem::path& path, const Forks& fixture) {
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        fixture.before_win(node);
    }
    Database db(path);
    const auto first = id(fixture.funding);
    const auto last = id(fixture.b4);
    const auto first_hash = db.bytes("SELECT state_hash FROM blocks WHERE id=" + blob(first));
    const auto root = root_of(db, last);
    const auto nodes = db.scalar("SELECT count(*) FROM branch_nodes");
    const auto unchanged = [&] {
        require(db.scalar("PRAGMA user_version") == 3 &&
                    db.scalar("SELECT count(*) FROM blocks") == 7 &&
                    db.scalar("SELECT count(*) FROM branch_roots") == 7 &&
                    db.scalar("SELECT count(*) FROM branch_nodes") == nodes &&
                    db.bytes("SELECT state_hash FROM blocks WHERE id=" + blob(first)) == first_hash &&
                    root_of(db, last) == root,
                "failed reindex rolls back history and authenticated roots");
        db.ledger(fixture.states.at(id(fixture.a4)));
    };
    db.execute("CREATE TRIGGER mutate_reindexed_undo AFTER UPDATE OF undo ON blocks WHEN NEW.id=" +
               blob(last) + " BEGIN UPDATE blocks SET state_hash=zeroblob(48) WHERE id=" + blob(first) + "; END");
    rejects("reindex rejects mutation of previously rewritten undo", [&] {
        Node repaired(path, params, ChainstateMode::reindex);
    }, "unexpected chainstate mutation");
    unchanged();
    db.execute("DROP TRIGGER mutate_reindexed_undo");

    const auto coin = stored_point(point(fixture.a4.transactions.front()));
    db.execute("CREATE TRIGGER mutate_reindexed_coin AFTER INSERT ON transaction_ids "
               "BEGIN UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + blob(coin) + "; END");
    rejects("reindex rejects mutation of previously rewritten coins", [&] {
        Node repaired(path, params, ChainstateMode::reindex);
    }, "unexpected chainstate mutation");
    unchanged();
    db.execute("DROP TRIGGER mutate_reindexed_coin");
    {
        Node repaired(path, params, ChainstateMode::reindex);
        schema_and_roots(db, repaired.chain());
        repaired.verify();
    }
    unchanged();
    Node reopened(path, params);
    reopened.verify();
}

void empty_branch_schema(const std::filesystem::path& path) {
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        require(node.chain().arrival_order().empty(), "empty authenticated store");
        Database db(path);
        db.execute("DROP TABLE branch_nodes");
        rejects("verification rejects missing node table even without blocks", [&] {
            node.verify();
        }, "branch table definition");
    }
    rejects("startup rejects missing node table even without blocks", [&] {
        Node node(path, params);
    }, "branch table definition");
    { Node repaired(path, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database db(path);
        db.execute("DROP TABLE branch_nodes; CREATE TABLE branch_nodes(hash BLOB PRIMARY KEY,node BLOB)");
    }
    rejects("startup rejects malformed empty node table", [&] {
        Node node(path, params);
    }, "branch table definition");
    { Node repaired(path, params, ChainstateMode::reindex); repaired.verify(); }
    Node reopened(path, params);
    reopened.verify();
}

void migration_rejects_bad_undo(const std::filesystem::path& path, const Forks& fixture) {
    {
        Node node(path, params);
        fixture.before_win(node);
    }
    {
        Database db(path);
        auto wrong = fixture.deltas.at(id(fixture.b3));
        ++wrong.spent.begin()->second.output.amount;
        const auto bytes = stored_delta(wrong);
        const auto block = id(fixture.b3);
        const auto work = db.bytes("SELECT work FROM blocks WHERE id=" + blob(block));
        Bytes transcript(block.begin(), block.end());
        transcript.insert(transcript.end(), work.begin(), work.end());
        transcript.insert(transcript.end(), bytes.begin(), bytes.end());
        db.execute("UPDATE blocks SET undo=" + blob(bytes) + ",state_hash=" +
                   blob(tagged_hash("CupidCoin/chainstate-record/v1", transcript)) + " WHERE id=" + blob(block));
    }
    rejects("migration revalidates inactive spent values rather than trusting checksums", [&] {
        Node node(path, params, ChainstateMode::persistent_branches);
    }, "delta");
    {
        Database db(path);
        require(db.scalar("PRAGMA user_version") == 2 &&
                db.scalar("SELECT count(*) FROM sqlite_schema WHERE name IN ('branch_nodes','branch_roots')") == 0,
                "failed migration rolls back all schema and root data");
    }
    { Node node(path, params, ChainstateMode::reindex); }
    Node repaired(path, params, ChainstateMode::persistent_branches);
    repaired.verify();
}

class DenySql {
public:
    DenySql(sqlite3* db, int action, std::string_view table) : db_(db), action_(action), table_(table) {
        require(sqlite3_set_authorizer(db_, invoke, this) == SQLITE_OK, "install branch SQL failure");
    }
    ~DenySql() { stop(); }
    void stop() noexcept {
        if (db_) sqlite3_set_authorizer(db_, nullptr, nullptr);
        db_ = nullptr;
    }
    unsigned reached = 0;
private:
    static int invoke(void* opaque, int action, const char* table, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<DenySql*>(opaque);
        if (action == self.action_ && table && self.table_ == table && self.reached++ == 0)
            return SQLITE_DENY;
        return SQLITE_OK;
    }
    sqlite3* db_;
    int action_;
    std::string_view table_;
};

void sql_failures(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    Node node(path, params, ChainstateMode::persistent_branches);
    selected(node, fixture);
    node.accept_block(fixture.b2, now);
    const Snapshot before(node);
    Database db(path);
    const auto nodes = db.scalar("SELECT count(*) FROM branch_nodes");
    for (const auto& [action, table] : std::array{
            std::pair{SQLITE_READ, "branch_nodes"}, std::pair{SQLITE_INSERT, "branch_nodes"},
            std::pair{SQLITE_INSERT, "branch_roots"}}) {
        DenySql fault(capture.get(), action, table);
        rejects("tree SQL failure aborts ordinary import", [&] { node.accept_block(fixture.b3, now); });
        fault.stop();
        require(fault.reached > 0, "actual tree query fault reached");
        require_closed(capture.get());
        before.unchanged(node.chain(), node.pending(), path, id(fixture.b3));
        require(db.scalar("SELECT count(*) FROM branch_nodes") == nodes &&
                db.scalar("SELECT count(*) FROM branch_roots") == 5,
                "failed tree publication leaves no speculative nodes or root");
    }
    require(node.accept_block(fixture.b3, now).added, "ordinary import retries after clean SQL rollback");
    node.verify();
}

struct AllocationAfterTreeInsert {
    bool reached = false;
    static int trace(unsigned, void* opaque, void* statement, void*) noexcept {
        auto& self = *static_cast<AllocationAfterTreeInsert*>(opaque);
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!self.reached && sql && std::string_view(sql).starts_with("INSERT INTO branch_nodes(")) {
            self.reached = true;
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
        }
        return 0;
    }
};

void allocation_rollback(const std::filesystem::path& path, const Forks& fixture) {
    ConnectionCapture capture;
    Node node(path, params, ChainstateMode::persistent_branches);
    selected(node, fixture);
    node.accept_block(fixture.b2, now);
    const Snapshot before(node);
    Database db(path);
    const auto nodes = db.scalar("SELECT count(*) FROM branch_nodes");
    AllocationAfterTreeInsert fault;
    require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, AllocationAfterTreeInsert::trace, &fault) == SQLITE_OK,
            "observe first reached tree INSERT");
    bool failed = false;
    {
        allocation_fault::Scope scope;
        try { node.accept_block(fixture.b3, now); }
        catch (const std::bad_alloc&) { failed = true; }
    }
    sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
    require(failed && fault.reached, "allocation fails after speculative SQL node insertion");
    require_closed(capture.get());
    before.unchanged(node.chain(), node.pending(), path, id(fixture.b3));
    require(db.scalar("SELECT count(*) FROM branch_nodes") == nodes &&
            db.scalar("SELECT count(*) FROM branch_roots") == 5,
            "allocation rollback removes every speculative node");
    require(node.accept_block(fixture.b3, now).added, "allocation rollback allows exact retry");
    node.verify();
}

void migration_write_failure(const std::filesystem::path& path, const Forks& fixture) {
    {
        Node node(path, params);
        fixture.before_win(node);
    }
    {
        ConnectionCapture capture;
        Chain chain(params);
        BlockLog log(path, chain.tip(), params.network);
        Chainstate storage(path, params);
        DenySql fault(capture.get(), SQLITE_INSERT, "branch_nodes");
        rejects("migration failure cannot publish partial tree schema", [&] {
            storage.load(chain, log, ChainstateMode::persistent_branches);
        });
        fault.stop();
        require(fault.reached > 0 && chain.arrival_order().empty(), "migration fault leaves destination Chain unpublished");
        require_closed(capture.get());
        Database db(path);
        require(db.scalar("PRAGMA user_version") == 2 &&
                db.scalar("SELECT count(*) FROM sqlite_schema WHERE name IN ('branch_nodes','branch_roots')") == 0 &&
                db.scalar("SELECT count(*) FROM blocks") == 7, "migration rollback preserves canonical v2 history");
    }
    { Node node(path, params); node.verify(); }
    Node upgraded(path, params, ChainstateMode::persistent_branches);
    upgraded.verify();
}

void acknowledgement(const std::filesystem::path& base, const Forks& fixture) {
    for (const bool winner : {false, true}) {
        for (const bool committed : {false, true}) {
            const auto path = base / (std::string(winner ? "winner-" : "loser-") + (committed ? "wal" : "veto"));
            const Block& block = winner ? fixture.b5 : fixture.b3;
            {
                ConnectionCapture capture;
                Node node(path, params, ChainstateMode::persistent_branches);
                selected(node, fixture);
                node.accept_block(fixture.b2, now);
                if (winner) { node.accept_block(fixture.b3, now); node.accept_block(fixture.b4, now); }
                const auto& held = node.chain();
                const auto& pending = node.pending();
                const Snapshot before(node);
                Database db(path);
                const auto old_nodes = db.scalar("SELECT count(*) FROM branch_nodes");
                if (committed) {
                    WalHook hook(capture.get(), WalAction::fail_acknowledgement);
                    rejects("tree WAL acknowledgement fails", [&] { node.accept_block(block, now); });
                    require(hook.calls == 1, "WAL failure reached once");
                } else {
                    CommitHook hook(capture.get(), true);
                    rejects("tree COMMIT veto", [&] { node.accept_block(block, now); });
                    require(hook.calls == 1, "COMMIT veto reached once");
                }
                before.unchanged(held, pending, path, id(block));
                rejects("ambiguous publication poisons Node", [&] { (void)node.chain(); }, "reopen");
                require_closed(capture.get());
                require(db.scalar("SELECT count(*) FROM branch_roots WHERE block_id=" + blob(id(block))) ==
                            (committed ? 1 : 0) &&
                        (committed ? db.scalar("SELECT count(*) FROM branch_nodes") > old_nodes :
                         db.scalar("SELECT count(*) FROM branch_nodes") == old_nodes),
                        "durable roots and nodes follow exact commit outcome");
            }
            Node reopened(path, params);
            require(reopened.chain().contains(id(block)) == committed, "restart derives correct durable root set");
            require(reopened.accept_block(block, now).added != committed, "retry retains known-block semantics");
            reopened.verify();
        }
    }
    ConnectionCapture capture;
    Store store(base / "no-allocation-after-commit");
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4, &fixture.b2})
        store.add(*block);
    WalHook hook(capture.get(), WalAction::deny_allocation);
    {
        allocation_fault::Scope scope;
        const auto change = store.add(fixture.b3);
        if (!change.added || change.tip_changed) std::terminate();
    }
    hook.stop();
    require(hook.calls == 1 && store.chain.contains(id(fixture.b3)), "root/index publication allocates nothing after acknowledgement");
    require_closed(capture.get());
    store.add(fixture.b4);
    require(store.add(fixture.b5).tip_changed, "published root is available for subsequent winning import");
    store.storage.verify_branch_state(store.chain);
}
std::map<Hash, Bytes> gc_rows(Database& db, const char* sql) {
    std::map<Hash, Bytes> result;
    Query query(db.handle, sql);
    while (query.row()) {
        const auto encoded = query.bytes(0);
        Hash key{};
        require(encoded.size() == key.size(), "fixed-width collection snapshot key");
        std::copy(encoded.begin(), encoded.end(), key.begin());
        require(result.emplace(key, query.bytes(1)).second, "unique collection snapshot key");
    }
    return result;
}

void branch_garbage_collection(const std::filesystem::path& base, const Forks& fixture) {
    const auto nodes = "SELECT hash,node FROM branch_nodes";
    const auto roots = "SELECT block_id,root FROM branch_roots";
    MemoryNodes orphan;
    LedgerDelta unaccepted;
    Hash fake{};
    fake.fill(0xa1);
    unaccepted.transaction_ids.insert(fake);
    fake.back() = 0xa2;
    unaccepted.transaction_ids.insert(fake);
    (void)apply_branch_delta(orphan, {}, unaccepted);
    const auto insert_orphans = [&](Database& db) {
        for (const auto& [hash, bytes] : orphan.nodes)
            db.execute("INSERT INTO branch_nodes VALUES(" + blob(hash) + "," + blob(bytes) + ")");
    };
    {
        Store legacy(base / "legacy", ChainstateMode::normal);
        rejects("collection refuses schema v2", [&] { legacy.storage.collect_branch_garbage(legacy.chain); }, "schema v3");
    }
    {
        Store empty(base / "empty");
        Database db(base / "empty");
        insert_orphans(db);
        const auto report = empty.storage.collect_branch_garbage(empty.chain);
        require(report.roots_verified == 0 && report.nodes_retained == 0 && report.nodes_removed == orphan.nodes.size() &&
                db.scalar("SELECT count(*) FROM branch_nodes") == 0, "empty genesis retains no unreachable nodes");
    }
    const auto path = base / "forks";
    {
        ConnectionCapture capture;
        Node node(path, params, ChainstateMode::persistent_branches);
        selected(node, fixture);
        const auto prefix = node.restart_anchor();
        for (const auto* block : {&fixture.b2, &fixture.b3, &fixture.b4}) node.accept_block(*block, now);
        const auto full_anchor = node.restart_anchor();
        const Snapshot before(node);
        Database db(path);
        const auto expected_nodes = gc_rows(db, nodes);
        const auto expected_roots = gc_rows(db, roots);
        insert_orphans(db);
        const auto with_orphans = gc_rows(db, nodes);
        const auto unchanged = [&] {
            require_closed(capture.get());
            require(gc_rows(db, nodes) == with_orphans && gc_rows(db, roots) == expected_roots,
                    "failed collection retains exact nodes and roots, including orphans");
            before.unchanged(node.chain(), node.pending(), path, id(fixture.b5));
        };
        const auto side = id(fixture.b4);
        const auto actual_root = root_of(db, side);
        const auto other_root = root_of(db, id(fixture.a4));
        db.execute("UPDATE branch_roots SET root=" + blob(other_root) + " WHERE block_id=" + blob(side));
        rejects("valid sibling root substitution prevents collection", [&] { node.collect_branch_garbage(); }, "independent replay");
        rejects("anchored collection also rejects a substituted inactive root",
                [&] { node.collect_branch_garbage(full_anchor); }, "loaded authority");
        db.execute("UPDATE branch_roots SET root=" + blob(actual_root) + " WHERE block_id=" + blob(side));
        unchanged();
        const auto actual_node = db.bytes("SELECT node FROM branch_nodes WHERE hash=" + blob(actual_root));
        db.execute("DELETE FROM branch_nodes WHERE hash=" + blob(actual_root));
        operational_rejection("missing reachable node prevents sweep", [&] { node.collect_branch_garbage(); });
        operational_rejection("anchored collection checks missing inactive root nodes",
                              [&] { node.collect_branch_garbage(full_anchor); });
        db.execute("INSERT INTO branch_nodes VALUES(" + blob(actual_root) + "," + blob(actual_node) + ")");
        unchanged();
        db.execute("UPDATE branch_nodes SET node=zeroblob(length(node)) WHERE hash=" + blob(actual_root));
        operational_rejection("corrupt reachable node prevents sweep", [&] { node.collect_branch_garbage(); });
        operational_rejection("anchored collection authenticates inactive tree nodes",
                              [&] { node.collect_branch_garbage(full_anchor); });
        db.execute("UPDATE branch_nodes SET node=" + blob(actual_node) + " WHERE hash=" + blob(actual_root));
        auto wrong = prefix;
        wrong.digest[0] ^= 1;
        rejects("collection rechecks its supplied anchor in the sweep transaction",
                [&] { node.collect_branch_garbage(wrong); }, "does not match");
        unchanged();
        db.execute("CREATE TRIGGER fail_gc AFTER DELETE ON branch_nodes WHEN OLD.hash=" + blob(orphan.nodes.rbegin()->first) +
                   " BEGIN SELECT RAISE(ABORT,'injected sweep failure'); END");
        rejects("sweep failure rolls back all deletions", [&] { node.collect_branch_garbage(); }, "injected sweep failure");
        db.execute("DROP TRIGGER fail_gc");
        unchanged();
        db.execute("CREATE TRIGGER damage_gc AFTER DELETE ON branch_nodes WHEN OLD.hash=" + blob(orphan.nodes.begin()->first) +
                   " BEGIN UPDATE branch_nodes SET node=zeroblob(length(node)) WHERE hash=" + blob(actual_root) + "; END");
        operational_rejection("unexpected reachable mutation rolls back sweep", [&] { node.collect_branch_garbage(); });
        db.execute("DROP TRIGGER damage_gc");
        unchanged();
        rejects("zero deletion limit is rejected", [&] { node.collect_branch_garbage(prefix, 0); }, "deletion limit");
        rejects("excessive deletion limit is rejected", [&] {
            node.collect_branch_garbage(prefix, MAX_BRANCH_GC_REMOVALS + 1);
        }, "deletion limit");
        unchanged();
        db.execute("CREATE TRIGGER fail_bounded_gc AFTER DELETE ON branch_nodes BEGIN "
                   "SELECT RAISE(ABORT,'injected bounded sweep failure'); END");
        rejects("bounded sweep rolls back its batch", [&] { node.collect_branch_garbage(prefix, 1); },
                "injected bounded sweep failure");
        db.execute("DROP TRIGGER fail_bounded_gc");
        unchanged();
        std::size_t remaining = orphan.nodes.size();
        while (remaining) {
            const auto batch = node.collect_branch_garbage(prefix, 1);
            --remaining;
            require(batch.roots_verified == expected_roots.size() && batch.roots_anchored == prefix.blocks &&
                        batch.nodes_retained == expected_nodes.size() && batch.nodes_removed == 1 &&
                        batch.unreachable_remaining == remaining,
                    "each sweep slice authenticates all roots and removes exactly one unreachable node");
            const auto current_nodes = gc_rows(db, nodes);
            require(current_nodes.size() == expected_nodes.size() + remaining &&
                        std::ranges::all_of(expected_nodes, [&](const auto& row) {
                            const auto found = current_nodes.find(row.first);
                            return found != current_nodes.end() && found->second == row.second;
                        }) && gc_rows(db, roots) == expected_roots,
                    "bounded sweep preserves every reachable node and root");
            before.unchanged(node.chain(), node.pending(), path, id(fixture.b5));
        }
        const auto done = node.collect_branch_garbage(prefix, 1);
        require(done.nodes_removed == 0 && done.unreachable_remaining == 0,
                "bounded collection finishes with an empty remaining count");
        insert_orphans(db);
        const auto report = node.collect_branch_garbage(prefix);
        require(report.roots_verified == expected_roots.size() && report.nodes_retained == expected_nodes.size() &&
                report.nodes_removed == orphan.nodes.size() && report.roots_anchored == prefix.blocks,
                "anchored collection reports the exact prefix, total roots and unreachable nodes");
        require(gc_rows(db, nodes) == expected_nodes && gc_rows(db, roots) == expected_roots,
                "successful sweep preserves every originally accepted node and root byte-for-byte");
        before.unchanged(node.chain(), node.pending(), path, id(fixture.b5));
        require(node.collect_branch_garbage().nodes_removed == 0, "collection is idempotent");
        require_closed(capture.get());
        db.checkpoint();
        node.verify();
        insert_orphans(db);
        CommitHook veto(capture.get(), true);
        rejects("commit veto rolls back anchored collection", [&] { node.collect_branch_garbage(full_anchor); });
        veto.stop();
        require(veto.calls == 1 && gc_rows(db, nodes) == with_orphans && gc_rows(db, roots) == expected_roots,
                "commit rejection leaves all original rows intact");
        require_closed(capture.get());
        rejects("ambiguous collection acknowledgement requires reopen", [&] { (void)node.chain(); }, "reopen");
    }
    {
        Node reopened(path, params);
        require(reopened.collect_branch_garbage().nodes_removed == orphan.nodes.size(), "restart can retry collection");
        require(reopened.accept_block(fixture.b5, now).tip_changed, "retained losing root can win after collection and restart");
        require(reopened.chain().ledger() == fixture.states.at(id(fixture.b5)), "post-collection reorganization retains exact state");
        reopened.verify();
    }
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temp;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        tree_oracle(alice.owner());
        migration_and_policy(temp.path / "migration", fixture);
        startup_replays_ordered_records(temp.path / "startup-replay", fixture);
        startup_genesis_and_v2(temp.path / "startup-formats", fixture);
        startup_materialization_failures(temp.path / "startup-failures", fixture);
        startup_selected_snapshot(temp.path / "startup-snapshot", alice.owner());
        startup_invalid_signature(temp.path / "startup-signature", fixture);
        staged_roots(temp.path / "staged", fixture);
        staged_root_faults(temp.path / "staged-faults", fixture);
        staged_unexpected_write(temp.path / "staged-unexpected-write", fixture);
        independent_undo_authority(temp.path / "independent-undo", fixture);
        corrupt_live(temp.path / "live-corrupt", fixture);
        corrupt_reopen_and_rebuild(temp.path / "rebuild", fixture);
        reindex_rejects_mutations(temp.path / "reindex-mutations", fixture);
        empty_branch_schema(temp.path / "empty-schema");
        migration_rejects_bad_undo(temp.path / "bad-undo", fixture);
        sql_failures(temp.path / "sql", fixture);
        allocation_rollback(temp.path / "allocation-rollback", fixture);
        migration_write_failure(temp.path / "migration-write", fixture);
        acknowledgement(temp.path / "ack", fixture);
        branch_garbage_collection(temp.path / "gc", fixture);
        std::cout << "persistent branch: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
