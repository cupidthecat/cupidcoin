// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "private_index_collection_timing.hpp"

#include <iostream>
#include <numeric>
#include <optional>

void* operator new(std::size_t size) { return allocation_fault::allocate(size); }
void* operator new[](std::size_t size) { return allocation_fault::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
namespace {
void* aligned_allocation(std::size_t size, std::align_val_t alignment) {
    if (allocation_fault::enabled) {
        if (allocation_fault::remaining == 0) throw std::bad_alloc();
        --allocation_fault::remaining;
    }
    void* memory = nullptr;
    if (::posix_memalign(&memory, static_cast<std::size_t>(alignment), size == 0 ? 1 : size) != 0)
        throw std::bad_alloc();
    return memory;
}
}
void* operator new(std::size_t size, std::align_val_t alignment) { return aligned_allocation(size, alignment); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return aligned_allocation(size, alignment); }
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return aligned_allocation(size, alignment); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return aligned_allocation(size, alignment); } catch (...) { return nullptr; }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace branch_test;
namespace timing = private_index_timing;

enum class Fault { none, sweep, cleanup, commit, after_commit,
                   owner_allocation, metadata_allocation, allocation_cleanup };

// Observe and fault the actual connections. The collector receives no test flag
// or replacement storage implementation.
class Connections {
public:
    struct Entry { Connections* owner = nullptr; sqlite3* db = nullptr; };
    Connections() {
        require(!active_, "one connection observer is active");
        active_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened)) != SQLITE_OK) {
            active_ = nullptr;
            throw Error("cannot observe collection connections");
        }
    }
    ~Connections() {
        for (const auto& entry : entries_) if (entry.db) {
            sqlite3_commit_hook(entry.db, nullptr, nullptr);
            sqlite3_set_authorizer(entry.db, nullptr, nullptr);
            sqlite3_trace_v2(entry.db, 0, nullptr, nullptr);
        }
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened));
        active_ = nullptr;
    }
    Connections(const Connections&) = delete;
    Connections& operator=(const Connections&) = delete;

    sqlite3* table(const char* name) const {
        for (const auto& entry : entries_) {
            if (!entry.db) continue;
            sqlite3_stmt* statement = nullptr;
            const auto prepared = sqlite3_prepare_v2(entry.db,
                "SELECT 1 FROM sqlite_schema WHERE name=?1", -1, &statement, nullptr);
            int stepped = SQLITE_ERROR;
            if (prepared == SQLITE_OK && sqlite3_bind_text(statement, 1, name, -1, SQLITE_STATIC) == SQLITE_OK)
                stepped = sqlite3_step(statement);
            sqlite3_finalize(statement);
            require(prepared == SQLITE_OK && (stepped == SQLITE_ROW || stepped == SQLITE_DONE),
                    "inspect a live collection connection");
            if (stepped == SQLITE_ROW) return entry.db;
        }
        throw Error("collection connection was not captured");
    }
    void arm(Fault kind, sqlite3* database, const char* node_table) {
        require(target_ == nullptr, "fault is armed once");
        kind_ = kind;
        target_ = database;
        table_ = node_table;
        sqlite3_commit_hook(database, commit, this);
    }
    void disarm() noexcept {
        if (target_) sqlite3_commit_hook(target_, nullptr, nullptr);
        target_ = nullptr;
        kind_ = Fault::none;
    }
    std::size_t denials = 0, rollback_denials = 0, commits = 0, marks = 0;
    bool allocation_armed = false;
private:
    static int opened(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
        if (!active_ || active_->used_ == active_->entries_.size()) return SQLITE_ERROR;
        auto& entry = active_->entries_[active_->used_++];
        entry = {active_, db};
        const auto traced = sqlite3_trace_v2(db, SQLITE_TRACE_CLOSE | SQLITE_TRACE_PROFILE, trace, &entry);
        return traced == SQLITE_OK ? sqlite3_set_authorizer(db, authorize, &entry) : traced;
    }
    static int authorize(void* context, int action, const char* first,
                         const char*, const char*, const char*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        auto& self = *entry.owner;
        if (entry.db != self.target_) return SQLITE_OK;
        const std::string_view name = first ? first : "";
        if (self.kind_ == Fault::allocation_cleanup && action == SQLITE_TRANSACTION && name == "ROLLBACK") {
            ++self.rollback_denials;
            return SQLITE_DENY;
        }
        if ((self.kind_ == Fault::sweep && action == SQLITE_DELETE && name == self.table_) ||
            (self.kind_ == Fault::cleanup && action == SQLITE_DROP_TEMP_TABLE && name == "owner_gc_marks") ||
            (self.kind_ == Fault::after_commit && self.commits != 0 && action == SQLITE_PRAGMA)) {
            ++self.denials;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    static int commit(void* context) noexcept {
        auto& self = *static_cast<Connections*>(context);
        ++self.commits;
        if (self.kind_ == Fault::metadata_allocation) {
            self.allocation_armed = true;
            allocation_fault::remaining = 0;
            allocation_fault::enabled = true;
        }
        return self.kind_ == Fault::commit ? 1 : 0;
    }
    static int trace(unsigned event, void* context, void* statement, void*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        auto& self = *entry.owner;
        if (event == SQLITE_TRACE_CLOSE) { entry.db = nullptr; return 0; }
        if (event != SQLITE_TRACE_PROFILE || entry.db != self.target_ ||
            (self.kind_ != Fault::owner_allocation && self.kind_ != Fault::allocation_cleanup)) return 0;
        const auto* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (sql && std::string_view(sql).starts_with("INSERT INTO temp.owner_gc_marks")) {
            ++self.marks;
            if (self.marks == 1) {
                self.allocation_armed = true;
                allocation_fault::remaining = 0;
                allocation_fault::enabled = true;
            }
        }
        return 0;
    }
    inline static Connections* active_ = nullptr;
    std::array<Entry, 32> entries_{};
    std::size_t used_ = 0;
    Fault kind_ = Fault::none;
    sqlite3* target_ = nullptr;
    const char* table_ = nullptr;
};

enum class Outcome { returned, allocation, error };
struct Observation {
    PrivateIndexCollectionReport report;
    timing::Result phases;
    Outcome outcome = Outcome::returned;
};
Observation observe(Node& node) {
    timing::Capture capture;
    Observation observed;
    const auto begin = timing::Clock::now();
    try { observed.report = node.collect_private_indexes(); }
    catch (const std::bad_alloc&) { observed.outcome = Outcome::allocation; }
    catch (const Error&) { observed.outcome = Outcome::error; }
    const auto end = timing::Clock::now();
    observed.phases = capture.result(begin, end);
    return observed;
}
void successful(const Observation& observed) {
    require(observed.outcome == Outcome::returned && observed.report.owner && observed.report.metadata,
            "both real collectors return their public reports");
    require(observed.phases.successful(), "successful combined capture covers both collectors");
    for (const auto& span : observed.phases.spans) {
        require(span.status == timing::Status::succeeded && span.boundary_count == 6,
                "each successful collector reaches every phase boundary");
        require(std::accumulate(span.phase_ticks.begin(), span.phase_ticks.end(), timing::Duration{}) == span.total_ticks,
                "real collector phase durations partition its observed total");
    }
    require(observed.phases.collector_ticks + observed.phases.outside_ticks == observed.phases.call_ticks,
            "collector durations and surrounding call work partition the complete sample");
}
void failed(const Observation& observed, bool metadata, Outcome outcome) {
    require(observed.outcome == outcome && !observed.report.owner && !observed.report.metadata,
            "collector failure does not return a partial successful public report");
    require(!observed.phases.successful(), "failed or partial timing is ineligible for successful output");
    const auto position = metadata ? 1U : 0U;
    require(observed.phases.spans[position].status == timing::Status::unwound &&
                observed.phases.spans[position].boundary_count >= 2,
            "the failing collector retains its reached timing prefix and unwind exit");
    require(observed.phases.spans[metadata ? 0 : 1].status ==
                (metadata ? timing::Status::succeeded : timing::Status::missing),
            "partial collection distinguishes the completed owner from an unentered metadata collector");
}

using Rows = std::map<Hash, Bytes>;
Rows rows(sqlite3* database, const char* table) {
    Rows result;
    Query query(database, "SELECT hash,node FROM " + std::string(table) + " ORDER BY hash");
    while (query.row()) {
        const auto encoded = query.bytes(0);
        require(encoded.size() == 48, "private row hash is exactly 48 bytes");
        Hash hash{};
        std::copy(encoded.begin(), encoded.end(), hash.begin());
        require(result.emplace(hash, query.bytes(1)).second, "private rows have distinct keys");
    }
    return result;
}
void metadata_is(const Chain& actual, const Chain& expected) {
    require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
                actual.same_arrivals(expected) && actual.selected_counts() == expected.selected_counts(),
            "profiling preserves exact selected identity and complete arrival order");
    expected.visit_arrivals([&](const Hash& id) {
        const auto left = actual.entry(id), right = expected.entry(id);
        const auto undo = stored_delta(*expected.delta(id));
        const auto undo_hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {id, right.work, undo});
        require(encode_header(left.header) == encode_header(right.header) && left.work == right.work &&
                    left.body_hash == right.body_hash && left.undo_hash() == undo_hash &&
                    actual.is_active(id) == expected.is_active(id),
                "retained metadata preserves every accepted header, commitment and active membership");
    });
    for (std::uint64_t height = 0; height <= expected.tip_header().height; ++height)
        require(actual.active_id(height) == expected.active_id(height), "all active-height bindings remain exact");
}
void node_is(Node& node, const Chain& expected) {
    metadata_is(node.chain(), expected);
    Ledger actual;
    const auto counts = node.visit_selected_state([&](const OutPoint& point, const Coin& coin) {
        require(actual.coins.emplace(point, coin).second, "selected coin stream has no duplicate");
    }, [&](const Hash& id) {
        require(actual.transaction_ids.insert(id).second, "selected history stream has no duplicate");
    });
    require(actual == expected.ledger() && counts == expected.selected_counts(),
            "complete selected state agrees with the independent resident ledger");

    Hash absent{};
    absent.back() = 1;
    std::set<Hash> distinct{absent};
    std::map<WatchUtxoKey, Coin> wanted;
    for (const auto& [point, coin] : expected.ledger().coins) {
        distinct.insert(coin.output.owner);
        wanted.emplace(WatchUtxoKey{coin.output.owner, point}, coin);
    }
    const std::vector<Hash> values(distinct.begin(), distinct.end());
    const WatchOwners owners(values);
    auto next = wanted.begin();
    std::optional<WatchUtxoCursor> cursor;
    std::size_t pages = 0;
    do {
        const auto page = node.watch_utxos(owners, 3, cursor);
        require(page.tip == expected.tip() && page.owner_set == owners.commitment(),
                "owner query remains bound to the selected state");
        for (const auto& entry : page.entries) {
            require(next != wanted.end() && entry.key == next->first && entry.amount == next->second.output.amount &&
                        entry.height == next->second.height && entry.coinbase == next->second.coinbase,
                    "owner range preserves each independent outpoint and value");
            ++next;
        }
        cursor = page.cursor;
        require(++pages <= wanted.size() + 1, "owner pagination makes progress");
    } while (cursor);
    require(next == wanted.end(), "owner ranges include every expected coin and preserve absence");
}
void activate(const std::filesystem::path& path) {
    Node node(path, params, ChainstateMode::persistent_branches);
}
void seed(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params, ChainstateMode::persistent_branches);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4,
                              &fixture.b2, &fixture.b3, &fixture.b4}) node.accept_block(*block, now);
}
void advance(Node& node, Chain& expected, const Forks& fixture) {
    for (const auto* block : {&fixture.b5, &fixture.a5, &fixture.a6}) {
        node.accept_block(*block, now);
        expected.add(*block, now);
    }
}

void successes(const std::filesystem::path& path, const Forks& fixture) {
    activate(path);
    Chain expected(params);
    {
        Connections connections;
        Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        const auto empty = observe(node);
        successful(empty);
        require(empty.report.owner->nodes_retained == 0 && empty.report.metadata->nodes_retained != 0,
                "empty owner and genesis metadata still exercise every successful phase");
        node_is(node, expected);
        const auto empty_repeat = observe(node);
        successful(empty_repeat);
        require(empty_repeat.report.owner->nodes_removed == 0 && empty_repeat.report.metadata->nodes_removed == 0,
                "empty repeated collection is unchanged");
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4,
                                  &fixture.b2, &fixture.b3, &fixture.b4}) {
            node.accept_block(*block, now);
            expected.add(*block, now);
        }
        std::optional<Chain> held(node.chain());
        const Chain old_expected(expected);
        advance(node, expected, fixture);
        auto* primary = connections.table("blocks");
        const auto changes = sqlite3_total_changes64(primary);
        const auto populated = observe(node);
        successful(populated);
        require(populated.report.owner->nodes_removed != 0 && populated.report.metadata->roots_verified > 3,
                "populated collection reclaims owner garbage while preserving copied metadata leases");
        node_is(node, expected);
        metadata_is(*held, old_expected);
        const auto repeat = observe(node);
        successful(repeat);
        require(repeat.report.owner->nodes_removed == 0 && repeat.report.metadata->nodes_removed == 0,
                "unchanged populated collection is idempotent");
        held.reset();
        const auto released = observe(node);
        successful(released);
        require(released.report.metadata->roots_verified < populated.report.metadata->roots_verified &&
                    released.report.metadata->nodes_removed != 0,
                "retired copies release their old roots for profiled collection");
        node_is(node, expected);
        require(sqlite3_total_changes64(primary) == changes && Database(primary).tip() == expected.tip(),
                "successful profiling leaves durable state and its mutation counter unchanged");
    }
    Node reopened(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
    node_is(reopened, expected);
    successful(observe(reopened));
}

void invalid_recording(const std::filesystem::path& path, const Forks& fixture) {
    seed(path, fixture);
    Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
    auto expected = fixture.before_win();
    advance(node, expected, fixture);
    timing::Result outer_result, inner_result;
    PrivateIndexCollectionReport report;
    {
        timing::Capture outer;
        const auto begin = timing::Clock::now();
        {
            timing::Capture inner;
            const auto inner_begin = timing::Clock::now();
            report = node.collect_private_indexes();
            inner_result = inner.result(inner_begin, timing::Clock::now());
        }
        outer_result = outer.result(begin, timing::Clock::now());
    }
    require(report.owner && report.metadata && report.owner->nodes_removed != 0,
            "invalid recording leaves the real collection result intact");
    for (const auto* result : {&outer_result, &inner_result})
        require((result->errors & timing::nested_capture) != 0 && !result->valid() && !result->successful(),
                "both nested recordings refuse successful output without throwing into the collector");
    node_is(node, expected);
    const auto next = observe(node);
    successful(next);
    require(next.report.owner->nodes_removed == 0 && next.report.metadata->nodes_removed == 0,
            "invalid instrumentation does not poison the healthy collector or the next capture");
    const auto extension = candidate(expected.tip_header(), fixture.funding.transactions.front().outputs.front().owner, 7001);
    require(node.accept_block(extension, now).tip_changed, "healthy node continues accepting after rejected timing evidence");
    expected.add(extension, now);
    node_is(node, expected);
}

void allocation_failure(const std::filesystem::path& path, const Forks& fixture, Fault kind) {
    seed(path, fixture);
    auto expected = fixture.before_win();
    {
        Connections connections;
        Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        advance(node, expected, fixture);
        auto* primary = connections.table("blocks");
        auto* owner = connections.table("owner_nodes");
        auto* metadata = connections.table("metadata_nodes");
        const auto owner_before = rows(owner, "owner_nodes");
        const auto metadata_before = rows(metadata, "metadata_nodes");
        const auto changes = sqlite3_total_changes64(primary);
        connections.arm(kind, owner, "owner_nodes");
        Observation observed;
        {
            allocation_fault::Scope allow_until_reached;
            observed = observe(node);
        }
        connections.disarm();
        const bool metadata_failed = kind == Fault::metadata_allocation;
        failed(observed, metadata_failed, Outcome::allocation);
        require(connections.allocation_armed && (metadata_failed ? connections.commits == 1 : connections.marks == 1),
                "allocation fault reaches its intended real collector boundary");
        require(rows(metadata, "metadata_nodes") == metadata_before,
                "pre-mutation metadata failure leaves its complete private state unchanged");
        if (kind == Fault::allocation_cleanup) {
            require(connections.rollback_denials != 0 && sqlite3_get_autocommit(owner) == 0,
                    "allocation cleanup reaches the obstructed private rollback");
            Database(owner).execute("ROLLBACK");
        }
        if (!metadata_failed)
            require(rows(owner, "owner_nodes") == owner_before,
                    "pre-sweep allocation and rollback preserve every original owner row");
        else
            require(rows(owner, "owner_nodes").size() == 2 * expected.ledger().coins.size() - 1,
                    "completed owner collection survives the later clean metadata allocation failure");
        require(sqlite3_get_autocommit(owner) != 0 && sqlite3_get_autocommit(metadata) != 0 &&
                    sqlite3_total_changes64(primary) == changes && Database(primary).tip() == expected.tip(),
                "allocation failure preserves durable state and leaves no unresolved transaction after cleanup");
        if (kind == Fault::allocation_cleanup) {
            rejects("failed cleanup remains unavailable after external rollback", [&] { (void)node.chain(); }, "reopen");
        } else {
            node_is(node, expected);
            const auto retry = observe(node);
            successful(retry);
            require(retry.report.metadata->nodes_removed != 0,
                    "clean allocation failure permits immediate complete collection retry");
        }
    }
    Node reopened(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
    node_is(reopened, expected);
    successful(observe(reopened));
}

void storage_failure(const std::filesystem::path& path, const Forks& fixture, Fault kind, bool metadata_failed) {
    seed(path, fixture);
    auto expected = fixture.before_win();
    {
        Connections connections;
        Node node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
        advance(node, expected, fixture);
        auto* primary = connections.table("blocks");
        auto* target = connections.table(metadata_failed ? "metadata_nodes" : "owner_nodes");
        const auto* table = metadata_failed ? "metadata_nodes" : "owner_nodes";
        const auto before = rows(target, table);
        const auto changes = sqlite3_total_changes64(primary);
        connections.arm(kind, target, table);
        const auto observed = observe(node);
        connections.disarm();
        failed(observed, metadata_failed, Outcome::error);
        require(kind == Fault::commit ? connections.commits == 1 : connections.denials != 0,
                "storage fault reaches the intended collection statement or commit");
        const auto after = rows(target, table);
        if (kind == Fault::after_commit) {
            require(connections.commits == 1 && after.size() < before.size(),
                    "post-commit metric failure follows a durable private sweep");
            for (const auto& [key, value] : after)
                require(before.contains(key) && before.at(key) == value,
                        "committed sweep retains original node bytes");
        } else {
            require(after == before, "failed collection rolls back the complete original private node set");
        }
        require(sqlite3_get_autocommit(target) != 0 && sqlite3_total_changes64(primary) == changes &&
                    Database(primary).tip() == expected.tip(),
                "failed private collection leaves durable state unchanged and closes its transaction");
        Database(primary).ledger(expected.ledger());
        rejects("profiling does not revive failed private authority", [&] { (void)node.chain(); }, "reopen");
    }
    Node reopened(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, true);
    node_is(reopened, expected);
    successful(observe(reopened));
}
}

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        successes(temporary.path / "success", fixture);
        invalid_recording(temporary.path / "nested", fixture);
        allocation_failure(temporary.path / "owner-allocation", fixture, Fault::owner_allocation);
        allocation_failure(temporary.path / "metadata-allocation", fixture, Fault::metadata_allocation);
        allocation_failure(temporary.path / "allocation-cleanup", fixture, Fault::allocation_cleanup);
        for (const bool metadata : {false, true}) {
            const auto label = metadata ? "metadata" : "owner";
            storage_failure(temporary.path / (std::string(label) + "-sweep"), fixture, Fault::sweep, metadata);
            storage_failure(temporary.path / (std::string(label) + "-commit"), fixture, Fault::commit, metadata);
        }
        storage_failure(temporary.path / "owner-cleanup", fixture, Fault::cleanup, false);
        storage_failure(temporary.path / "metadata-after-commit", fixture, Fault::after_commit, true);
        std::cout << "private index phase integration: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        allocation_fault::enabled = false;
        std::cerr << error.what() << '\n';
        return 1;
    }
}
