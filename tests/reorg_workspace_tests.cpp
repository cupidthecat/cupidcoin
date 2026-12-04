// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/reorg_workspace.hpp"
#include "cupid/crypto.hpp"
#include <sqlite3.h>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <new>
#include <string>
#include <string_view>

namespace allocation_fault {
thread_local bool deny = false;
void* allocate(std::size_t size) {
    if (deny) throw std::bad_alloc();
    if (auto* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}
struct Scope {
    Scope() { deny = true; }
    ~Scope() { deny = false; }
};
}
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
using namespace cupid;
using namespace cupid::detail;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action> void storage_failure(std::string_view label, Action action) {
    try { action(); }
    catch (const CoinViewError&) { ++checks; return; }
    throw Error("accepted invalid workspace operation: " + std::string(label));
}

sqlite3* captured = nullptr;
int capture_workspace(sqlite3* database, char**, const sqlite3_api_routines*) noexcept {
    const auto* path = sqlite3_db_filename(database, "main");
    if ((!path || !*path) && !captured) captured = database;
    return SQLITE_OK;
}
class Capture {
public:
    Capture() {
        require(!captured &&
                sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_workspace)) == SQLITE_OK,
                "capture the private workspace connection");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_workspace));
        captured = nullptr;
    }
    sqlite3* get() const {
        require(captured != nullptr, "private workspace was opened");
        return captured;
    }
};
void sql(sqlite3* database, const std::string& statement) {
    require(sqlite3_exec(database, statement.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
            "workspace fixture SQL succeeds");
}
sqlite3_int64 integer(sqlite3* database, const char* statement) {
    sqlite3_stmt* query = nullptr;
    const auto prepared = sqlite3_prepare_v2(database, statement, -1, &query, nullptr);
    if (prepared != SQLITE_OK || sqlite3_step(query) != SQLITE_ROW) {
        sqlite3_finalize(query);
        throw Error("workspace fixture query failed");
    }
    const auto result = sqlite3_column_int64(query, 0);
    const bool done = sqlite3_step(query) == SQLITE_DONE;
    sqlite3_finalize(query);
    require(done, "workspace fixture query completes");
    return result;
}
std::string blob(const Hash& id) { return "X'" + hex(id) + "'"; }

class MemoryNodes final : public BranchNodeStore {
public:
    std::map<Hash, Bytes> nodes;
    bool readable = true;
    mutable bool fail_allocation = false;
    mutable std::size_t reads = 0, phase_checks = 0;
    void require_readable() const override {
        ++phase_checks;
        if (!readable) throw CoinViewError("fixture primary phase expired");
    }
    Bytes read(const Hash& id) const override {
        require_readable();
        ++reads;
        if (fail_allocation) {
            fail_allocation = false;
            throw std::bad_alloc();
        }
        const auto found = nodes.find(id);
        if (found == nodes.end()) throw CoinViewError("fixture primary node is missing");
        return found->second;
    }
    void put(const Hash& id, std::span<const Byte> bytes) override {
        const auto [found, inserted] = nodes.try_emplace(id, bytes.begin(), bytes.end());
        if (!inserted && !std::ranges::equal(found->second, bytes))
            throw CoinViewError("fixture primary hash has conflicting content");
    }
};
Hash identity(std::uint64_t index) {
    Hash result{};
    result.front() = 0x31;
    for (std::size_t i = 0; i < 8; ++i)
        result[result.size() - 1 - i] = static_cast<Byte>(index >> (8 * i));
    return result;
}
Coin value(Amount amount, std::uint64_t height) {
    return {{amount, ML_DSA_65, identity(9000)}, height, false};
}
Hash snapshot(MemoryNodes& nodes, const Ledger& ledger) {
    return apply_branch_delta(nodes, {}, LedgerDelta{{}, ledger.coins, ledger.transaction_ids});
}
SelectedStateCounts cardinality(const Ledger& ledger) {
    return {ledger.coins.size(), ledger.transaction_ids.size()};
}
struct Fixture {
    OutPoint spent{identity(1), 0}, retained{identity(2), 127}, created{identity(3), 1};
    Coin old_coin = value(7000, 2), untouched = value(9000, 3), added = value(6000, 9);
    Ledger before{{{spent, old_coin}, {retained, untouched}}, {spent.txid, retained.txid}};
    Ledger after{{{created, added}, {retained, untouched}}, {spent.txid, retained.txid, created.txid}};
    LedgerDelta delta{{{spent, old_coin}}, {{created, added}}, {created.txid}};
    MemoryNodes primary;
    Hash before_root = snapshot(primary, before);
    Hash after_root = [] (const Ledger& ledger) {
        MemoryNodes independent;
        return snapshot(independent, ledger);
    }(after);
};
void check_after(const ReorgWorkspace& workspace, const Fixture& fixture) {
    require(workspace.root() == fixture.after_root && workspace.counts() == cardinality(fixture.after),
            "prepared root and counts equal the independent final ledger");
    require(!workspace.coin(fixture.spent) && workspace.coin(fixture.created) == fixture.added &&
                workspace.coin(fixture.retained) == fixture.untouched,
            "prepared coins include removals, creations and untouched primary values");
    require(workspace.contains_transaction(fixture.spent.txid) &&
                workspace.contains_transaction(fixture.created.txid) &&
                !workspace.contains_transaction(identity(999)),
            "prepared history preserves original IDs and exact absence");
}

void lifecycle_and_fallback() {
    Capture capture;
    Fixture fixture;
    bool failed = false;
    ReorgWorkspace workspace(failed);
    auto* database = capture.get();
    workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
    fixture.primary.reads = 0;
    require(workspace.coin(fixture.retained) == fixture.untouched && fixture.primary.reads > 0,
            "a clean scratch miss reads the authenticated primary");
    workspace.connect(fixture.delta);
    check_after(workspace, fixture);
    workspace.disconnect(fixture.delta);
    require(workspace.root() == fixture.before_root && workspace.counts() == cardinality(fixture.before),
            "inverse preparation restores the original root and counts");
    workspace.connect(fixture.delta);
    workspace.seal();
    require(sqlite3_next_stmt(database, nullptr) == nullptr, "seal finalizes every scratch statement");

    workspace.unbind();
    fixture.primary.readable = false;
    auto selected_phase = fixture.primary;
    selected_phase.readable = true;
    workspace.bind(selected_phase);
    check_after(workspace, fixture);
    workspace.unbind();
    require(sqlite3_next_stmt(database, nullptr) == nullptr, "unbind closes final-phase read statements");

    // Successful acknowledgement retains the sealed workspace. Only scalar
    // descriptors and an already-quiescent unbind may run at that boundary.
    struct Guard {
        unsigned calls = 0;
        static int deny(void* context, int, const char*, const char*, const char*, const char*) noexcept {
            ++static_cast<Guard*>(context)->calls;
            return SQLITE_DENY;
        }
    } guard;
    require(sqlite3_set_authorizer(database, Guard::deny, &guard) == SQLITE_OK, "deny SQL after quiescing");
    {
        allocation_fault::Scope deny_allocation;
        require(workspace.root() == fixture.after_root && workspace.counts() == cardinality(fixture.after),
                "sealed descriptors require no allocation");
        workspace.unbind();
    }
    require(guard.calls == 0, "quiescent publication descriptors issue no SQL");
    require(sqlite3_set_authorizer(database, nullptr, nullptr) == SQLITE_OK, "remove quiescent SQL guard");

    fixture.primary.readable = true;
    workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
    require(integer(database, "SELECT count(*) FROM reorg_nodes") == 0,
            "a new preparation retires the previous attempt's private nodes");
    workspace.connect(fixture.delta);
    workspace.abort();
    require(!failed && sqlite3_get_autocommit(database) != 0, "ordinary cancellation rolls back without poisoning");
    workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
    workspace.connect(fixture.delta);
    workspace.seal();
    check_after(workspace, fixture);
    workspace.unbind();
    require(!failed, "preparation can retry after clean cancellation");
}

void phase_guards() {
    for (const bool nonempty : {false, true}) {
        for (unsigned query = 0; query < 3; ++query) {
            Fixture fixture;
            bool failed = false;
            ReorgWorkspace workspace(failed);
            workspace.begin(fixture.primary, nonempty ? fixture.before_root : Hash{},
                            nonempty ? cardinality(fixture.before) : SelectedStateCounts{});
            workspace.seal();
            workspace.unbind();
            storage_failure("unbound views reject even when the root is empty", [&] {
                if (query == 0) (void)workspace.coin(fixture.retained);
                else if (query == 1) (void)workspace.contains_transaction(fixture.retained.txid);
                else (void)workspace.empty();
            });
            require(failed, "unbound read latches the invalid view");
        }
        for (unsigned query = 0; query < 3; ++query) {
            Fixture fixture;
            bool failed = false;
            ReorgWorkspace workspace(failed);
            workspace.begin(fixture.primary, nonempty ? fixture.before_root : Hash{},
                            nonempty ? cardinality(fixture.before) : SelectedStateCounts{});
            if (nonempty) workspace.connect(fixture.delta);
            workspace.seal();
            fixture.primary.readable = false;
            const auto before = fixture.primary.phase_checks;
            storage_failure("expired primary phase rejects empty and scratch-only lookups", [&] {
                if (query == 0) (void)workspace.coin(fixture.created);
                else if (query == 1) (void)workspace.contains_transaction(fixture.created.txid);
                else (void)workspace.empty();
            });
            require(failed && fixture.primary.phase_checks > before, "every view query checks its primary capability");
            workspace.unbind();
        }
    }
    Fixture fixture;
    bool failed = false;
    ReorgWorkspace workspace(failed);
    workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
    workspace.seal();
    storage_failure("sealed workspace rejects further deltas", [&] { workspace.connect(fixture.delta); });
    require(failed, "sealed writer violation requires reopen");
    workspace.abort();
}

void scratch_corruption() {
    for (unsigned mutation = 0; mutation < 4; ++mutation) {
        Capture capture;
        Fixture fixture;
        bool failed = false;
        ReorgWorkspace workspace(failed);
        workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
        workspace.connect(fixture.delta);
        workspace.seal();
        auto* database = capture.get();
        if (mutation != 2) (void)snapshot(fixture.primary, fixture.after);
        fixture.primary.reads = 0;
        if (mutation == 0)
            sql(database, "UPDATE reorg_nodes SET node=X'00' WHERE hash=" + blob(workspace.root()));
        else if (mutation == 3)
            sql(database, "UPDATE reorg_nodes SET node=42 WHERE hash=" + blob(workspace.root()));
        else
            sql(database, "DELETE FROM reorg_nodes WHERE hash=" + blob(workspace.root()));
        if (mutation == 1) {
            check_after(workspace, fixture);
            require(!failed && fixture.primary.reads > 0, "a genuinely missing private row may use valid primary content");
        } else {
            storage_failure("corrupt or unavailable scratch proof never establishes absence", [&] {
                (void)workspace.coin(fixture.created);
            });
            require(failed, "scratch authentication failure requires reopen");
            if (mutation == 0 || mutation == 3)
                require(fixture.primary.reads == 0, "corrupt-present scratch content cannot fall back to a valid primary row");
        }
        workspace.unbind();
    }
}

void count_failures() {
    for (unsigned kind = 0; kind < 5; ++kind) {
        Fixture fixture;
        bool failed = false;
        ReorgWorkspace workspace(failed);
        auto counts = cardinality(fixture.before);
        if (kind == 0) counts.coins = 0;
        if (kind == 1) counts.coins = std::numeric_limits<std::size_t>::max();
        if (kind == 2) counts.transaction_ids = 0;
        if (kind == 3) counts.transaction_ids = std::numeric_limits<std::size_t>::max();
        if (kind == 4) {
            storage_failure("empty root cannot carry nonzero counts", [&] {
                workspace.begin(fixture.primary, {}, counts);
            });
        } else {
            workspace.begin(fixture.primary, fixture.before_root, counts);
            storage_failure("transition counts use checked arithmetic", [&] {
                if (kind == 0) workspace.connect(fixture.delta);
                if (kind == 1) workspace.connect(LedgerDelta{{}, {{fixture.created, fixture.added}}, {}});
                if (kind == 2) workspace.disconnect(LedgerDelta{{}, {}, {fixture.spent.txid}});
                if (kind == 3) workspace.connect(LedgerDelta{{}, {}, {fixture.created.txid}});
            });
        }
        require(failed, "count invariant failure latches unavailable");
        workspace.abort();
    }
}

class DenySql {
public:
    DenySql(sqlite3* database, int action, const char* name) : database_(database), action_(action), name_(name) {
        require(sqlite3_set_authorizer(database_, invoke, this) == SQLITE_OK, "install workspace SQL failure");
    }
    ~DenySql() { sqlite3_set_authorizer(database_, nullptr, nullptr); }
    unsigned calls = 0;
private:
    static int invoke(void* context, int action, const char* first, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<DenySql*>(context);
        if (action == self.action_ && first && std::string_view(first) == self.name_) {
            ++self.calls;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    sqlite3* database_;
    int action_;
    std::string_view name_;
};

void sql_failures() {
    for (const auto action : {SQLITE_READ, SQLITE_INSERT, SQLITE_DELETE}) {
        Capture capture;
        Fixture fixture;
        bool failed = false;
        ReorgWorkspace workspace(failed);
        auto* database = capture.get();
        if (action == SQLITE_INSERT) workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
        {
            DenySql deny(database, action, "reorg_nodes");
            storage_failure("actual scratch SQL failure remains operational", [&] {
                if (action == SQLITE_INSERT) workspace.connect(fixture.delta);
                else workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
            });
            require(deny.calls > 0 && failed, "the injected SQL failure was reached and latched");
            if (action == SQLITE_READ)
                require(fixture.primary.reads == 0, "a private SQL read error never falls back to primary storage");
        }
        workspace.abort();
        require(sqlite3_get_autocommit(database) != 0, "failed preparation releases its SQL transaction");
    }
    {
        Capture capture;
        Fixture fixture;
        bool failed = false;
        ReorgWorkspace workspace(failed);
        workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
        workspace.connect(fixture.delta);
        auto* database = capture.get();
        unsigned vetoes = 0;
        sqlite3_commit_hook(database, [](void* context) noexcept {
            ++*static_cast<unsigned*>(context);
            return 1;
        }, &vetoes);
        storage_failure("scratch commit veto prevents sealing", [&] { workspace.seal(); });
        sqlite3_commit_hook(database, nullptr, nullptr);
        require(failed && vetoes == 1, "scratch COMMIT failure was reached");
        workspace.abort();
        require(sqlite3_get_autocommit(database) != 0, "veto cleanup ends the scratch transaction");
    }
    {
        Capture capture;
        Fixture fixture;
        bool failed = false;
        ReorgWorkspace workspace(failed);
        workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
        auto* database = capture.get();
        {
            DenySql deny(database, SQLITE_TRANSACTION, "ROLLBACK");
            workspace.abort();
            require(deny.calls == 1 && failed, "failed rollback latches unavailable");
        }
        workspace.abort();
        require(sqlite3_get_autocommit(database) != 0, "cleanup can finish after rollback obstruction is removed");
    }
    {
        Capture capture;
        MemoryNodes primary;
        bool failed = false;
        ReorgWorkspace workspace(failed);
        auto* database = capture.get();
        const auto pages = integer(database, "PRAGMA page_count");
        sql(database, "PRAGMA max_page_count=" + std::to_string(pages));
        workspace.begin(primary, {}, {});
        LedgerDelta delta;
        for (std::uint64_t i = 1; i <= 128; ++i) {
            delta.created.emplace(OutPoint{identity(i), 0}, value(1000, 1));
            delta.transaction_ids.insert(identity(i));
        }
        bool full = false;
        try { workspace.connect(delta); }
        catch (const CoinViewError& error) {
            full = std::string_view(error.what()).find("full") != std::string_view::npos;
        }
        require(full && failed, "SQLite page exhaustion is reported and cannot publish a partial root");
        workspace.abort();
    }
}

void allocation_retry() {
    bool constructor_failed = false;
    bool observed = false;
    {
        allocation_fault::Scope deny_allocation;
        try { ReorgWorkspace workspace(constructor_failed); }
        catch (const std::bad_alloc&) { observed = true; }
    }
    require(observed && !constructor_failed, "constructor allocation failure leaves untouched state usable");
    Fixture fixture;
    bool failed = false;
    ReorgWorkspace workspace(failed);
    fixture.primary.fail_allocation = true;
    observed = false;
    try { workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before)); }
    catch (const std::bad_alloc&) { observed = true; }
    workspace.abort();
    require(observed && !failed, "allocation failure after scratch BEGIN permits a clean retry");
    workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
    workspace.connect(fixture.delta);
    workspace.seal();
    check_after(workspace, fixture);
    workspace.unbind();
    workspace.abort();
    require(!failed, "cancelling a sealed but unpublished attempt preserves retry");
    workspace.begin(fixture.primary, fixture.before_root, cardinality(fixture.before));
    workspace.connect(fixture.delta);
    workspace.seal();
    check_after(workspace, fixture);
    workspace.unbind();
}

void bounded_cache() {
    Capture capture;
    MemoryNodes primary;
    bool failed = false;
    ReorgWorkspace workspace(failed);
    workspace.begin(primary, {}, {});
    constexpr std::uint64_t count = 8192, batch = 64;
    for (std::uint64_t first = 0; first < count; first += batch) {
        LedgerDelta delta;
        for (std::uint64_t i = first; i < first + batch; ++i) {
            const auto id = identity(i + 1);
            delta.created.emplace(OutPoint{id, 0}, value(i + 1, 1));
            delta.transaction_ids.insert(id);
        }
        workspace.connect(delta);
    }
    workspace.seal();
    auto* database = capture.get();
    int cache = 0, writes = 0, unused = 0;
    require(sqlite3_db_status(database, SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) == SQLITE_OK &&
                sqlite3_db_status(database, SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) == SQLITE_OK,
            "workspace exposes SQLite cache measurements");
    const auto pages = integer(database, "PRAGMA page_count"), page_size = integer(database, "PRAGMA page_size");
    require(pages * page_size > 2 * 1024 * 1024 && writes > 0 && cache > 0 && cache <= 2 * 1024 * 1024,
            "private nodes spill beyond the bounded page-cache target");
    require(workspace.counts() == SelectedStateCounts{count, count}, "streamed batches preserve exact counts");
    for (const auto index : {1ULL, 4096ULL, 8192ULL})
        require(workspace.coin({identity(index), 0}) == value(index, 1), "spilled private leaves remain authenticated");
    workspace.unbind();
    workspace.begin(primary, {}, {});
    require(integer(database, "SELECT count(*) FROM reorg_nodes") == 0,
            "next preparation clears prior logical scratch retention");
    workspace.seal();
    workspace.unbind();
    require(!failed, "cache spilling and retirement preserve usability");
    std::cout << "reorg workspace cache: " << cache << " bytes; private pages: "
              << pages * page_size << " bytes; cache writes: " << writes << '\n';
}
} // namespace

int main() {
    try {
        require_crypto();
        lifecycle_and_fallback();
        phase_guards();
        scratch_corruption();
        count_failures();
        sql_failures();
        allocation_retry();
        bounded_cache();
        std::cout << "reorg workspace: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
