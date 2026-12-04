// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/owner_coin_index.hpp"
#include "cupid/crypto.hpp"
#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <set>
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
    explicit Scope(bool value = true) { deny = value; }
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
using detail::OwnerCoinIndex;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action>
void rejected(std::string_view label, Action action, std::string_view fragment = {}) {
    try { action(); }
    catch (const CoinViewError& error) {
        require(fragment.empty() || std::string_view(error.what()).find(fragment) != std::string_view::npos, label);
        return;
    }
    throw Error("accepted invalid owner operation: " + std::string(label));
}

sqlite3* captured = nullptr;
int capture_workspace(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
    const auto* path = sqlite3_db_filename(db, "main");
    if ((!path || !*path) && !captured) captured = db;
    return SQLITE_OK;
}
class Capture {
public:
    Capture() {
        require(!captured && sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_workspace)) == SQLITE_OK,
                "capture owner workspace");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_workspace));
        captured = nullptr;
    }
    sqlite3* get() const {
        require(captured != nullptr, "owner workspace is present");
        return captured;
    }
};
struct Finalize { void operator()(sqlite3_stmt* query) const noexcept { sqlite3_finalize(query); } };
using Query = std::unique_ptr<sqlite3_stmt, Finalize>;
Query query(sqlite3* db, const char* statement) {
    sqlite3_stmt* raw = nullptr;
    const auto result = sqlite3_prepare_v2(db, statement, -1, &raw, nullptr);
    Query owned(raw);
    require(result == SQLITE_OK, "fixture query prepares");
    return owned;
}
void sql(sqlite3* db, const std::string& statement) {
    require(sqlite3_exec(db, statement.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
            "fixture SQL succeeds");
}
sqlite3_int64 integer(sqlite3* db, const char* statement) {
    const auto value = query(db, statement);
    require(sqlite3_step(value.get()) == SQLITE_ROW && sqlite3_column_type(value.get(), 0) == SQLITE_INTEGER,
            "fixture integer is available");
    const auto result = sqlite3_column_int64(value.get(), 0);
    require(sqlite3_step(value.get()) == SQLITE_DONE, "fixture integer finishes");
    return result;
}
using Rows = std::map<Hash, Bytes>;
Rows rows(sqlite3* db) {
    Rows result;
    const auto statement = query(db, "SELECT hash,node FROM owner_nodes ORDER BY hash");
    int step = SQLITE_OK;
    while ((step = sqlite3_step(statement.get())) == SQLITE_ROW) {
        require(sqlite3_column_type(statement.get(), 0) == SQLITE_BLOB &&
                sqlite3_column_bytes(statement.get(), 0) == 48 &&
                sqlite3_column_type(statement.get(), 1) == SQLITE_BLOB, "fixture node columns have expected types");
        Hash hash{};
        const auto* hash_data = static_cast<const Byte*>(sqlite3_column_blob(statement.get(), 0));
        std::copy_n(hash_data, hash.size(), hash.begin());
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(statement.get(), 1));
        const auto length = sqlite3_column_bytes(statement.get(), 1);
        require(length > 0 && result.emplace(hash, Bytes(data, data + length)).second,
                "fixture node rows are distinct");
    }
    require(step == SQLITE_DONE, "fixture node scan finishes");
    return result;
}
std::string blob(const Hash& value) { return "X'" + hex(value) + "'"; }
Hash identity(std::uint64_t number, Byte domain = 1) {
    Hash value{};
    value.front() = domain;
    for (std::size_t i = 0; i < 8; ++i) value[value.size() - 1 - i] = static_cast<Byte>(number >> (8 * i));
    return value;
}
Hash owner(std::uint64_t number) { return identity(number, 0x80); }
Utxos ledger(std::size_t count, std::uint64_t version = 1) {
    Utxos result;
    for (std::size_t i = 0; i < count; ++i) {
        const OutPoint point{identity(i + 1), static_cast<std::uint32_t>(i % MAX_OUTPUTS)};
        const Coin coin{{COIN + static_cast<Amount>(i), ML_DSA_65, owner((i + version) % 8)},
                        version + 1, (i % 2) == 0};
        result.emplace(point, coin);
    }
    return result;
}
LedgerDelta difference(const Utxos& before, const Utxos& after) {
    LedgerDelta delta;
    for (const auto& [point, coin] : before) {
        const auto found = after.find(point);
        if (found == after.end() || found->second != coin) delta.spent.emplace(point, coin);
    }
    for (const auto& [point, coin] : after) {
        const auto found = before.find(point);
        if (found == before.end() || found->second != coin) delta.created.emplace(point, coin);
    }
    return delta;
}
struct Fixture {
    Capture capture;
    OwnerCoinIndex index;
    Utxos expected;
    Hash tip = identity(1, 0x20), primary = identity(1, 0x21);
    std::uint64_t generation = 1;
    explicit Fixture(Utxos initial) : expected(std::move(initial)) {
        index.build(tip, primary, [&](const auto& consume) {
            for (const auto& [point, coin] : expected) consume(point, coin);
            return expected.size();
        });
    }
    void advance(Utxos next) {
        const auto delta = difference(expected, next);
        const auto next_tip = identity(generation + 1, 0x20), next_primary = identity(generation + 1, 0x21);
        index.prepare(tip, primary, next_tip, next_primary, [&](const auto& apply) { apply(delta, false); });
        index.publish();
        ++generation;
        tip = next_tip;
        primary = next_primary;
        expected = std::move(next);
    }
    IndexCollectionReport collect() { return index.collect(tip, primary, expected.size()); }
};
void matches(const Fixture& fixture) {
    std::set<Hash> owners{owner(99)};
    for (std::uint64_t i = 0; i < 8; ++i) owners.insert(owner(i));
    for (const auto& [point, coin] : fixture.expected) { (void)point; owners.insert(coin.output.owner); }
    for (const auto& recipient : owners) {
        Utxos expected, actual;
        for (const auto& coin : fixture.expected)
            if (coin.second.output.owner == recipient) expected.insert(coin);
        std::optional<OutPoint> previous;
        const auto complete = fixture.index.visit(fixture.tip, fixture.primary, fixture.expected.size(), recipient,
            [&](const OutPoint& point, const Coin& coin) {
                require(!previous || *previous < point, "complete owner stream preserves outpoint order");
                previous = point;
                require(actual.emplace(point, coin).second, "complete owner stream has unique coins");
                return true;
            });
        require(complete && actual == expected, "owner range and absence match the independent complete ledger");
        if (!expected.empty()) {
            Utxos first;
            require(!fixture.index.visit(fixture.tip, fixture.primary, fixture.expected.size(), recipient,
                [&](const OutPoint& point, const Coin& coin) { first.emplace(point, coin); return false; }) &&
                first == Utxos{*expected.begin()}, "pagination still returns the exact first owner coin");
        }
    }
}
void collected(Fixture& fixture, bool expect_removed) {
    const auto before = fixture.index.stats();
    const auto report = fixture.collect();
    const auto after = fixture.index.stats();
    const auto live = fixture.expected.empty() ? 0 : 2 * fixture.expected.size() - 1;
    require(report.roots_verified == 1 && report.nodes_retained == live && after.nodes == live &&
            report.nodes_removed == before.nodes - live, "collection retains exactly one compact published tree");
    require(!expect_removed || report.nodes_removed > 0, "fixture has reached obsolete nodes");
    require(report.file_bytes_before == before.file_bytes && report.file_bytes_after == after.file_bytes &&
            report.reusable_bytes_before == before.reusable_bytes && report.reusable_bytes_after == after.reusable_bytes,
            "collection reports main-database page accounting");
    if (after.auto_vacuum == 0)
        require(after.file_bytes == before.file_bytes, "ordinary deletion keeps reusable pages in the same file");
    matches(fixture);
    const auto repeat = fixture.collect();
    require(repeat.nodes_retained == live && repeat.nodes_removed == 0,
            "a second unchanged collection removes nothing");
}

void churn_and_reuse() {
    {
        Fixture empty(Utxos{});
        collected(empty, false);
        empty.advance(ledger(1));
        collected(empty, false);
        empty.advance({});
        collected(empty, true);
        empty.advance(ledger(1, 2));
        collected(empty, false);
    }
    {
        Fixture fixture(ledger(1));
        const auto old = fixture.expected;
        const auto next = ledger(1, 2);
        const auto delta = difference(old, next);
        fixture.advance(next);
        collected(fixture, true);
        const auto tip = identity(3, 0x20), primary = identity(3, 0x21);
        fixture.index.prepare(fixture.tip, fixture.primary, tip, primary,
                              [&](const auto& apply) { apply(delta, true); });
        fixture.index.publish();
        fixture.tip = tip;
        fixture.primary = primary;
        fixture.expected = old;
        collected(fixture, true);
    }
    {
        Fixture fixture(ledger(1024));
        bool reused = false;
        std::uint64_t maximum_file = 0;
        for (unsigned cycle = 0; cycle < 6; ++cycle) {
            const auto before = fixture.index.stats();
            fixture.advance(ledger(1024, cycle % 2 == 0 ? 2 : 1));
            const auto prepared = fixture.index.stats();
            reused = reused || (before.reusable_bytes > prepared.reusable_bytes);
            maximum_file = std::max(maximum_file, prepared.file_bytes);
            collected(fixture, true);
        }
        const auto final = fixture.index.stats();
        require(reused || (final.auto_vacuum == 1 && final.reusable_bytes == 0),
                "later churn reuses freed pages unless full auto-vacuum has returned them");
        std::cout << "owner collection churn coins=1024 nodes=" << final.nodes
                  << " peak_file_bytes=" << maximum_file << " file_bytes=" << final.file_bytes
                  << " reusable_bytes=" << final.reusable_bytes << " auto_vacuum=" << final.auto_vacuum << '\n';
    }
    {
        Fixture fixture(ledger(12'288));
        collected(fixture, false);
        const auto stats = fixture.index.stats();
        require(stats.file_bytes > 2 * 1024 * 1024 && stats.cache_writes > 0,
                "wide owner fixture exceeds the main cache and reaches disk writes");
        require(integer(fixture.capture.get(), "PRAGMA temp_store") == 1 &&
                integer(fixture.capture.get(), "PRAGMA temp.cache_size") == -detail::OWNER_INDEX_CACHE_KIB &&
                integer(fixture.capture.get(), "PRAGMA temp.cache_spill") > 0,
                "marking uses the configured file-backed temporary cache");
        require(stats.cache_bytes <= 4 * 1024 * 1024,
                "main and temporary caches stay within the measured four-MiB allowance");
        std::cout << "owner collection wide coins=12288 nodes=" << stats.nodes
                  << " file_bytes=" << stats.file_bytes << " cache_bytes=" << stats.cache_bytes << '\n';
    }
}

struct TraceCount {
    std::size_t statements = 0;
    static int trace(unsigned event, void* context, void*, void*) noexcept {
        if (event == SQLITE_TRACE_STMT) ++static_cast<TraceCount*>(context)->statements;
        return 0;
    }
};
void install_trace(sqlite3* db, unsigned events, int (*trace)(unsigned, void*, void*, void*), void* context) {
    require(sqlite3_trace_v2(db, events, trace, context) == SQLITE_OK, "install owner SQL trace");
}
void refused_reads_and_preparation() {
    {
        Capture capture;
        OwnerCoinIndex index;
        const auto tip = identity(1), primary = identity(2);
        TraceCount trace;
        install_trace(capture.get(), SQLITE_TRACE_STMT, TraceCount::trace, &trace);
        rejected("unbuilt collection is refused", [&] { index.collect(tip, primary, 0); });
        require(trace.statements == 0, "unbuilt refusal issues no SQL");
        index.build(tip, primary, [&](const auto&) {
            const auto before = trace.statements;
            rejected("build callback cannot collect", [&] { index.collect(tip, primary, 0); });
            require(trace.statements == before, "build refusal issues no SQL");
            return 0;
        });
        sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
        index.require_collectable();
        require(index.collect(tip, primary, 0).nodes_retained == 0, "refused build callback leaves the builder usable");
    }
    Fixture fixture(ledger(16));
    auto* db = fixture.capture.get();
    TraceCount trace;
    install_trace(db, SQLITE_TRACE_STMT, TraceCount::trace, &trace);
    rejected("wrong collection tip is refused", [&] { fixture.index.collect(identity(99), fixture.primary, 16); });
    rejected("wrong collection primary is refused", [&] { fixture.index.collect(fixture.tip, identity(99), 16); });
    rejected("wrong collection count is refused", [&] { fixture.index.collect(fixture.tip, fixture.primary, 17); });
    require(trace.statements == 0, "snapshot mismatch is refused before SQL");
    auto refuse = [&] {
        const auto before = trace.statements;
        rejected("borrowed owner read blocks preflight", [&] { fixture.index.require_collectable(); });
        rejected("borrowed owner read blocks collection", [&] { fixture.collect(); });
        require(trace.statements == before, "borrowed-reader refusal issues no SQL");
    };
    require(fixture.index.visit(fixture.tip, fixture.primary, 16, owner(1),
        [&](const auto&, const auto&) { refuse(); return true; }, refuse),
        "reader continues after both charge and consumer refusals");
    rejected("caller charge exception is preserved", [&] {
        fixture.index.visit(fixture.tip, fixture.primary, 16, owner(1), [](const auto&, const auto&) { return true; },
                            [] { throw CoinViewError("caller charge"); });
    }, "caller charge");
    rejected("caller consumer exception is preserved", [&] {
        fixture.index.visit(fixture.tip, fixture.primary, 16, owner(1),
            [](const auto&, const auto&) -> bool { throw CoinViewError("caller consumer"); });
    }, "caller consumer");
    sqlite3_trace_v2(db, 0, nullptr, nullptr);
    fixture.index.require_collectable();
    collected(fixture, false);

    const auto next = ledger(16, 2);
    const auto delta = difference(fixture.expected, next);
    const auto tip = identity(2, 0x20), primary = identity(2, 0x21);
    fixture.index.prepare(fixture.tip, fixture.primary, tip, primary, [&](const auto& apply) {
        rejected("active preparation blocks collection", [&] { fixture.collect(); });
        apply(delta, false);
    });
    rejected("ready publication blocks preflight", [&] { fixture.index.require_collectable(); });
    rejected("ready publication blocks collection", [&] { fixture.collect(); });
    matches(fixture);
    trace.statements = 0;
    install_trace(db, SQLITE_TRACE_STMT, TraceCount::trace, &trace);
    {
        allocation_fault::Scope forbid_allocation;
        fixture.index.publish();
    }
    sqlite3_trace_v2(db, 0, nullptr, nullptr);
    require(trace.statements == 0, "publication performs no SQL after collection was refused");
    fixture.tip = tip;
    fixture.primary = primary;
    fixture.expected = next;
    collected(fixture, true);
}

struct Reentry {
    Fixture& fixture;
    bool entered = false, unexpected = false;
    unsigned refusals = 0;
    std::string_view target;
    unsigned when = SQLITE_TRACE_STMT;
    bool refuse_read = false;
    static int trace(unsigned event, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<Reentry*>(context);
        if (event != self.when || self.entered) return 0;
        const auto* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!text || std::string_view(text).find(self.target) == std::string_view::npos) return 0;
        self.entered = true;
        try { self.fixture.index.require_collectable(); }
        catch (const CoinViewError&) { ++self.refusals; }
        catch (...) { self.unexpected = true; }
        try { self.fixture.collect(); }
        catch (const CoinViewError&) { ++self.refusals; }
        catch (...) { self.unexpected = true; }
        if (self.refuse_read) {
            try {
                self.fixture.index.visit(self.fixture.tip, self.fixture.primary, self.fixture.expected.size(), owner(1),
                    [](const auto&, const auto&) { return true; });
            } catch (const CoinViewError&) { ++self.refusals; }
            catch (...) { self.unexpected = true; }
        }
        return 0;
    }
};
void sqlite_reentry() {
    Fixture fixture(ledger(16));
    auto* db = fixture.capture.get();
    std::uint64_t version = 2;
    for (const unsigned event : {SQLITE_TRACE_STMT, SQLITE_TRACE_PROFILE}) {
        for (const auto target : {"BEGIN IMMEDIATE", "COMMIT"}) {
            Reentry reentry{fixture, false, false, 0, target, event};
            install_trace(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE, Reentry::trace, &reentry);
            fixture.advance(ledger(16, version++));
            sqlite3_trace_v2(db, 0, nullptr, nullptr);
            require(reentry.entered && !reentry.unexpected && reentry.refusals == 2,
                    "preparation transition callbacks cannot start collection");
            fixture.index.require_usable();
        }
    }
    Reentry reentry{fixture, false, false, 0, "PRAGMA main.page_count", SQLITE_TRACE_STMT, true};
    install_trace(db, SQLITE_TRACE_STMT, Reentry::trace, &reentry);
    const auto report = fixture.collect();
    sqlite3_trace_v2(db, 0, nullptr, nullptr);
    require(reentry.entered && !reentry.unexpected && reentry.refusals == 3 && report.nodes_removed > 0,
            "collection reentry is harmless even before its SQL transaction starts");
    matches(fixture);
}

class DenySql {
public:
    DenySql(sqlite3* db, int action, std::string_view name, int result = SQLITE_DENY)
        : db_(db), action_(action), name_(name), result_(result) {
        require(sqlite3_set_authorizer(db_, invoke, this) == SQLITE_OK, "install owner SQL fault");
    }
    ~DenySql() { sqlite3_set_authorizer(db_, nullptr, nullptr); }
    unsigned reached = 0, rollback_denials = 0;
    bool deny_rollback = false;
    bool fail_error_allocation = false;
private:
    static int invoke(void* context, int action, const char* first, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<DenySql*>(context);
        if (self.deny_rollback && action == SQLITE_TRANSACTION && first && std::string_view(first) == "ROLLBACK") {
            ++self.rollback_denials;
            return SQLITE_DENY;
        }
        if (action == self.action_ && first && std::string_view(first) == self.name_) {
            ++self.reached;
            if (self.fail_error_allocation) allocation_fault::deny = true;
            return self.result_;
        }
        return SQLITE_OK;
    }
    sqlite3* db_;
    int action_;
    std::string_view name_;
    int result_;
};
void sql_failures() {
    struct Fault { int action; const char* table; int result; };
    for (const auto fault : {
        Fault{SQLITE_READ, "owner_nodes", SQLITE_DENY},
        Fault{SQLITE_INSERT, "owner_gc_marks", SQLITE_DENY},
        Fault{SQLITE_INSERT, "owner_gc_marks", SQLITE_IGNORE},
        Fault{SQLITE_DELETE, "owner_nodes", SQLITE_DENY},
        Fault{SQLITE_DROP_TEMP_TABLE, "owner_gc_marks", SQLITE_DENY}}) {
        Fixture fixture(ledger(16));
        fixture.advance(ledger(16, 2));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        {
            DenySql deny(db, fault.action, fault.table, fault.result);
            rejected("actual mark, sweep or cleanup fault prevents collection", [&] { fixture.collect(); });
            require(deny.reached > 0, "the requested SQL fault was reached");
        }
        require(sqlite3_get_autocommit(db) != 0 && rows(db) == before,
                "failed collection rolls back every main-node deletion");
        require(integer(db, "SELECT count(*) FROM temp.sqlite_schema WHERE name='owner_gc_marks'") == 0,
                "failed collection leaves no committed mark table");
        rejected("an internal collection failure requires reopen", [&] { fixture.index.require_usable(); }, "reopen");
    }
    {
        Fixture fixture(ledger(16));
        fixture.advance(ledger(16, 2));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        unsigned vetoes = 0;
        sqlite3_commit_hook(db, [](void* context) noexcept {
            ++*static_cast<unsigned*>(context);
            return 1;
        }, &vetoes);
        rejected("private commit veto prevents successful collection", [&] { fixture.collect(); });
        sqlite3_commit_hook(db, nullptr, nullptr);
        require(vetoes == 1 && sqlite3_get_autocommit(db) != 0 && rows(db) == before,
                "commit veto rolls back the sweep and ends the private transaction");
        rejected("commit veto requires reopening the owner authority", [&] { fixture.index.require_usable(); }, "reopen");
    }
    {
        Fixture fixture(ledger(16));
        fixture.advance(ledger(16, 2));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        {
            DenySql deny(db, SQLITE_DELETE, "owner_nodes");
            deny.deny_rollback = true;
            rejected("rollback obstruction cannot restore a usable authority", [&] { fixture.collect(); });
            require(deny.reached > 0 && deny.rollback_denials > 0 && sqlite3_get_autocommit(db) == 0,
                    "rollback obstruction was reached while the failed transaction remained open");
        }
        sql(db, "ROLLBACK");
        require(rows(db) == before, "explicit fixture cleanup recovers the old rows");
        rejected("removing rollback obstruction does not revive the failed index", [&] { fixture.index.require_usable(); }, "reopen");
    }
    {
        Fixture fixture(ledger(1024));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        sql(db, "PRAGMA temp.max_page_count=2");
        require(integer(db, "PRAGMA temp.max_page_count") == 2, "temporary page limit is active");
        rejected("marking reaches actual temporary-file page exhaustion", [&] { fixture.collect(); }, "full");
        require(sqlite3_get_autocommit(db) != 0 && rows(db) == before,
                "page exhaustion cannot publish partial marks or deletions");
        rejected("page exhaustion invalidates the owner workspace", [&] { fixture.index.require_usable(); }, "reopen");
    }
}

void corruption_and_unreachable_rows() {
    for (const unsigned mode : {0U, 1U, 2U}) {
        Fixture fixture(ledger(8));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        if (mode == 0)
            sql(db, "DELETE FROM owner_nodes WHERE hash=(SELECT hash FROM owner_nodes WHERE length(node)=168 LIMIT 1)");
        else if (mode == 1)
            sql(db, "UPDATE owner_nodes SET node=zeroblob(168) WHERE length(node)=168");
        else
            sql(db, "UPDATE owner_nodes SET node=zeroblob(199) WHERE length(node)=199");
        const auto corrupted = rows(db);
        require(corrupted != before, "reachable corruption was injected");
        rejected("missing or corrupt reachable nodes prevent a sweep", [&] { fixture.collect(); });
        require(rows(db) == corrupted && sqlite3_get_autocommit(db) != 0,
                "collection preserves the original corrupt evidence instead of deleting it");
        rejected("reachable corruption closes owner access", [&] { fixture.index.require_usable(); }, "reopen");
    }
    for (const std::size_t count : {0U, 8U}) {
        Fixture fixture(ledger(count));
        auto* db = fixture.capture.get();
        // The empty hash is never emitted as a tree node. This row is invalid
        // even as a standalone leaf, and is provably outside the trusted root.
        sql(db, "INSERT INTO owner_nodes VALUES(zeroblob(48),zeroblob(168))");
        const auto report = fixture.collect();
        require(report.nodes_removed == 1 && report.nodes_retained == (count == 0 ? 0 : 2 * count - 1),
                "unreachable corrupt rows are removed without granting them authority");
        matches(fixture);
    }
}

struct RewalkCorruption {
    sqlite3* db;
    std::string mutation;
    bool swept = false, injected = false;
    int status = SQLITE_OK;
    static int trace(unsigned event, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<RewalkCorruption*>(context);
        const auto* sql_text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!sql_text) return 0;
        const std::string_view text(sql_text);
        if (event == SQLITE_TRACE_PROFILE && text.starts_with("DELETE FROM owner_nodes WHERE NOT EXISTS"))
            self.swept = true;
        if (event == SQLITE_TRACE_STMT && self.swept && !self.injected && text == "SELECT node FROM owner_nodes WHERE hash=?1") {
            self.injected = true;
            self.status = sqlite3_exec(self.db, self.mutation.c_str(), nullptr, nullptr, nullptr);
        }
        return 0;
    }
};
struct MutationTrace {
    sqlite3* db;
    std::string mutation;
    std::string_view target;
    bool injected = false;
    int status = SQLITE_OK;
    static int trace(unsigned event, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<MutationTrace*>(context);
        if (event != SQLITE_TRACE_PROFILE || self.injected) return 0;
        const auto* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!text || !std::string_view(text).starts_with(self.target)) return 0;
        self.injected = true;
        self.status = sqlite3_exec(self.db, self.mutation.c_str(), nullptr, nullptr, nullptr);
        return 0;
    }
};
void malformed_marks_and_sweep() {
    for (const unsigned mode : {0U, 1U, 2U}) {
        Fixture fixture(ledger(1));
        auto* db = fixture.capture.get();
        const auto leaf = rows(db).begin()->first;
        sql(db, "INSERT INTO owner_nodes VALUES(zeroblob(48),zeroblob(168))");
        const auto before = rows(db);
        const auto statement = mode == 0 ? "INSERT INTO temp.owner_gc_marks VALUES(zeroblob(48))" :
            mode == 1 ? "DELETE FROM temp.owner_gc_marks" :
                        "DELETE FROM owner_nodes WHERE hash=" + blob(leaf);
        MutationTrace fault{db, statement, mode == 2 ? "DELETE FROM owner_nodes WHERE NOT EXISTS" :
                                                    "INSERT INTO temp.owner_gc_marks"};
        install_trace(db, SQLITE_TRACE_PROFILE, MutationTrace::trace, &fault);
        rejected("extra marks, missing marks and overbroad deletion are detected", [&] { fixture.collect(); });
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        require(fault.injected && fault.status == SQLITE_OK, "the malformed mark or sweep mutation was reached");
        require(rows(db) == before && sqlite3_get_autocommit(db) != 0,
                "unexpected mutation accounting rolls back the complete sweep");
        rejected("malformed collection state closes the authority", [&] { fixture.index.require_usable(); }, "reopen");
    }
}
void independent_rewalk() {
    Fixture fixture(ledger(1));
    auto* db = fixture.capture.get();
    const auto before = rows(db);
    const auto leaf = before.begin()->first;
    sql(db, "INSERT INTO owner_nodes VALUES(zeroblob(48),zeroblob(168))");
    const auto all_before = rows(db);
    RewalkCorruption fault{db, "UPDATE owner_nodes SET node=zeroblob(168) WHERE hash=" + blob(leaf)};
    install_trace(db, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE, RewalkCorruption::trace, &fault);
    rejected("independent rewalk rejects post-mark corruption before commit", [&] { fixture.collect(); }, "hash mismatch");
    sqlite3_trace_v2(db, 0, nullptr, nullptr);
    require(fault.swept && fault.injected && fault.status == SQLITE_OK,
            "the negative control changed a retained node only after the sweep");
    require(rows(db) == all_before && sqlite3_get_autocommit(db) != 0,
            "rewalk failure rolls back both sweep and injected corruption");
    rejected("rewalk failure closes the index", [&] { fixture.index.require_usable(); }, "reopen");
}

struct AllocationTrace {
    unsigned marks = 0, trigger_marks = 0;
    bool after_sweep = false, armed = false;
    static int trace(unsigned event, void* context, void* statement, void*) noexcept {
        if (event != SQLITE_TRACE_PROFILE) return 0;
        auto& self = *static_cast<AllocationTrace*>(context);
        const auto* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!text || self.armed) return 0;
        const std::string_view sql_text(text);
        if (sql_text.starts_with("INSERT INTO temp.owner_gc_marks")) ++self.marks;
        if ((!self.after_sweep && self.trigger_marks != 0 && self.marks == self.trigger_marks) ||
            (self.after_sweep && sql_text.starts_with("DELETE FROM owner_nodes WHERE NOT EXISTS"))) {
            self.armed = true;
            allocation_fault::deny = true;
        }
        return 0;
    }
};
void allocation_boundaries() {
    for (const unsigned marks : {0U, 5U}) {
        Fixture fixture(ledger(16));
        fixture.advance(ledger(16, 2));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        AllocationTrace fault;
        fault.trigger_marks = marks;
        install_trace(db, SQLITE_TRACE_PROFILE, AllocationTrace::trace, &fault);
        bool observed = false;
        {
            allocation_fault::Scope fail(marks == 0);
            try { fixture.collect(); }
            catch (const std::bad_alloc&) { observed = true; }
        }
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        require(observed && (marks == 0 || (fault.armed && fault.marks == marks)),
                "node allocation failure is reached before sweep at the selected mark boundary");
        require(sqlite3_get_autocommit(db) != 0 && sqlite3_txn_state(db, nullptr) == SQLITE_TXN_NONE &&
                rows(db) == before && integer(db, "SELECT count(*) FROM temp.sqlite_schema WHERE name='owner_gc_marks'") == 0,
                "clean allocation failure ends all transactions and restores the complete old file");
        fixture.index.require_collectable();
        matches(fixture);
        collected(fixture, true);
    }
    {
        Fixture fixture(ledger(16));
        fixture.advance(ledger(16, 2));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        bool observed = false;
        {
            DenySql deny(db, SQLITE_TRANSACTION, "ROLLBACK");
            {
                allocation_fault::Scope fail;
                try { fixture.collect(); }
                catch (const std::bad_alloc&) { observed = true; }
            }
            require(observed && deny.reached > 0 && sqlite3_get_autocommit(db) == 0,
                    "allocation cleanup reaches the obstructed rollback");
        }
        sql(db, "ROLLBACK");
        require(rows(db) == before, "rollback after removing the obstruction preserves original nodes");
        rejected("failed allocation cleanup requires reopen", [&] { fixture.index.require_usable(); }, "reopen");
    }
    {
        Fixture fixture(ledger(16));
        fixture.advance(ledger(16, 2));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        AllocationTrace fault;
        fault.after_sweep = true;
        install_trace(db, SQLITE_TRACE_PROFILE, AllocationTrace::trace, &fault);
        bool observed = false;
        {
            allocation_fault::Scope fail(false);
            try { fixture.collect(); }
            catch (const std::bad_alloc&) { observed = true; }
        }
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        require(observed && fault.armed && sqlite3_get_autocommit(db) != 0 && rows(db) == before,
                "post-sweep allocation failure rolls back the actual deletion");
        rejected("post-sweep allocation keeps the conservative failure policy", [&] { fixture.index.require_usable(); }, "reopen");
    }
    {
        Fixture fixture(ledger(16));
        auto* db = fixture.capture.get();
        const auto before = rows(db);
        bool observed = false;
        {
            DenySql deny(db, SQLITE_READ, "owner_nodes");
            deny.fail_error_allocation = true;
            {
                allocation_fault::Scope fail(false);
                try { fixture.collect(); }
                catch (const std::bad_alloc&) { observed = true; }
            }
            require(observed && deny.reached > 0, "allocation failure occurs while reporting a real SQL read failure");
        }
        require(sqlite3_get_autocommit(db) != 0 && rows(db) == before,
                "error-report allocation failure preserves old rows");
        rejected("SQL error reporting failure is not treated as a retryable allocation", [&] {
            fixture.index.require_usable();
        }, "reopen");
    }
}

} // namespace

int main() {
    try {
        churn_and_reuse();
        refused_reads_and_preparation();
        sqlite_reentry();
        sql_failures();
        corruption_and_unreachable_rows();
        malformed_marks_and_sweep();
        independent_rewalk();
        allocation_boundaries();
        std::cout << "owner collection tests passed (" << checks << " checks)\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
