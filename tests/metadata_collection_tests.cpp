// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/chain_metadata_index.hpp"
#include "../src/chain_paths.hpp"
#include "branch_support.hpp"
#include <cstring>
#include <iostream>
#include <map>
#include <set>
#include <type_traits>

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
using detail::ChainMetadataIndex;
using detail::MetadataLeasePtr;
using detail::MetadataSnapshot;
using detail::OrderedMetadata;
using Nodes = std::map<Hash, Bytes>;
using Reachable = std::set<Hash>;
static_assert(std::is_nothrow_move_assignable_v<MetadataLeasePtr>);
static_assert(std::is_nothrow_destructible_v<ChainMetadataIndex::Preparation>);
static_assert(std::is_nothrow_destructible_v<ChainMetadataIndex::PathGuard>);

std::array<sqlite3*, 8> connections{};
std::size_t connection_count = 0;
int capture_connection(sqlite3* db, char**, const sqlite3_api_routines*) {
    const auto* filename = sqlite3_db_filename(db, "main");
    if ((!filename || !*filename) && connection_count < connections.size())
        connections[connection_count++] = db;
    return SQLITE_OK;
}
class Capture {
public:
    Capture() {
        require(connection_count == 0 &&
                sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_connection)) == SQLITE_OK,
                "capture metadata collection workspace");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_connection));
        connections.fill(nullptr);
        connection_count = 0;
    }
    sqlite3* get(std::size_t ordinal = 0) const {
        require(ordinal < connection_count, "requested metadata connection exists");
        return connections[ordinal];
    }
};
void sql(sqlite3* db, const std::string& command) {
    require(sqlite3_exec(db, command.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
            "metadata collection fixture SQL");
}
std::uint64_t scalar(sqlite3* db, const char* command) {
    sqlite3_stmt* statement = nullptr;
    require(sqlite3_prepare_v2(db, command, -1, &statement, nullptr) == SQLITE_OK,
            "prepare metadata collection fixture query");
    require(sqlite3_step(statement) == SQLITE_ROW && sqlite3_column_type(statement, 0) == SQLITE_INTEGER &&
            sqlite3_column_int64(statement, 0) >= 0, "metadata fixture integer result");
    const auto value = static_cast<std::uint64_t>(sqlite3_column_int64(statement, 0));
    require(sqlite3_step(statement) == SQLITE_DONE && sqlite3_finalize(statement) == SQLITE_OK,
            "finish metadata collection fixture query");
    return value;
}
Nodes stored_nodes(sqlite3* db) {
    sqlite3_stmt* statement = nullptr;
    require(sqlite3_prepare_v2(db, "SELECT hash,node FROM metadata_nodes", -1, &statement, nullptr) == SQLITE_OK,
            "read independent metadata node oracle");
    Nodes result;
    for (;;) {
        const auto status = sqlite3_step(statement);
        if (status == SQLITE_DONE) break;
        require(status == SQLITE_ROW && sqlite3_column_type(statement, 0) == SQLITE_BLOB &&
                sqlite3_column_bytes(statement, 0) == static_cast<int>(Hash{}.size()) &&
                sqlite3_column_type(statement, 1) == SQLITE_BLOB, "metadata oracle row types");
        const auto* id = static_cast<const Byte*>(sqlite3_column_blob(statement, 0));
        const auto* bytes = static_cast<const Byte*>(sqlite3_column_blob(statement, 1));
        const auto size = sqlite3_column_bytes(statement, 1);
        require(id && bytes && size > 0, "metadata oracle row has complete bytes");
        Hash key{};
        std::copy_n(id, key.size(), key.begin());
        require(result.emplace(key, Bytes(bytes, bytes + size)).second, "metadata oracle hashes are unique");
    }
    require(sqlite3_finalize(statement) == SQLITE_OK, "finish independent metadata oracle");
    return result;
}
Reachable keys(const Nodes& nodes) {
    Reachable result;
    for (const auto& [id, bytes] : nodes) { (void)bytes; result.insert(id); }
    return result;
}
// This oracle follows the stored format directly. It neither invokes the
// collector's traversal nor treats a node's mark as proof of reachability.
void descendants(const Nodes& nodes, const Hash& root, Reachable& reached) {
    if (is_zero(root) || !reached.insert(root).second) return;
    const auto& bytes = nodes.at(root);
    require(tagged_hash("CupidCoin/entry-index-node/v1", bytes) == root,
            "independent oracle authenticates retained bytes");
    if (bytes.front() == 1) {
        require(bytes.size() == 147, "oracle branch has canonical width");
        Hash left{}, right{};
        std::copy_n(bytes.begin() + 51, left.size(), left.begin());
        std::copy_n(bytes.begin() + 99, right.size(), right.begin());
        descendants(nodes, left, reached);
        descendants(nodes, right, reached);
    } else {
        require((bytes.front() == 0 && bytes.size() == 349) ||
                ((bytes.front() == 2 || bytes.front() == 3) && bytes.size() == 57),
                "oracle leaf has a known domain and width");
    }
}
Reachable union_for(const Nodes& nodes, std::initializer_list<MetadataSnapshot> snapshots) {
    Reachable result;
    for (const auto& snapshot : snapshots)
        for (const auto& root : {snapshot.entries, snapshot.arrivals, snapshot.active})
            descendants(nodes, root, result);
    return result;
}
AnchoredIndexRecord record(std::uint64_t ordinal, std::uint64_t height, std::uint64_t salt) {
    auto header = genesis_block(params).header;
    header.height = height;
    header.nonce = salt;
    header.timestamp += ordinal + salt + 1;
    const auto identifier = block_id(header);
    return {identifier, header, tagged_hash("collection-body", identifier), block_work(header.bits),
            tagged_hash("collection-undo", identifier), static_cast<std::size_t>(ordinal)};
}
struct Fixture {
    Capture capture;
    ChainMetadataIndex index;
    const Hash genesis = block_id(genesis_block(params).header);
    MetadataLeasePtr current;
    Fixture() {
        auto preparation = index.prepare(true);
        MetadataSnapshot initial;
        index.begin();
        initial.active = index.insert_ordered({}, OrderedMetadata::active, 0, genesis, true);
        index.commit();
        current = index.pin(initial, genesis);
        preparation.publish(current);
    }
    sqlite3* db() const { return capture.get(); }
    MetadataLeasePtr append(std::uint64_t salt, bool selected = true, bool publish = true) {
        auto preparation = index.prepare();
        auto next = current->snapshot();
        const auto value = record(next.arrival_count, next.active_height + 1, salt);
        index.begin();
        next.entries = index.insert(next.entries, value);
        next.arrivals = index.insert_ordered(next.arrivals, OrderedMetadata::arrival, next.arrival_count, value.id);
        ++next.arrival_count;
        if (selected) {
            ++next.active_height;
            next.active = index.insert_ordered(next.active, OrderedMetadata::active, next.active_height, value.id);
        }
        index.commit();
        auto lease = index.pin(next, genesis);
        if (publish) {
            current = lease;
            preparation.publish(current);
        }
        return lease;
    }
};
void check_report(Fixture& fixture, const Nodes& before, const Reachable& expected,
                  std::uint64_t file_before, std::uint64_t free_before, const IndexCollectionReport& report) {
    const auto after = stored_nodes(fixture.db());
    const auto page_size = scalar(fixture.db(), "PRAGMA page_size");
    require(keys(after) == expected && report.nodes_retained == expected.size() &&
            report.nodes_removed == before.size() - expected.size() && report.roots_verified != 0,
            "collection retains exactly the independently enumerated root union");
    for (const auto& [id, bytes] : after)
        require(before.at(id) == bytes, "collection preserves every retained node byte");
    require(report.file_bytes_before == file_before && report.reusable_bytes_before == free_before &&
            report.file_bytes_after == scalar(fixture.db(), "PRAGMA page_count") * page_size &&
            report.reusable_bytes_after == scalar(fixture.db(), "PRAGMA freelist_count") * page_size,
            "collection reports measured logical allocation and reusable pages");
    require(scalar(fixture.db(), "SELECT count(*) FROM metadata_collection_roots") == 0 &&
            scalar(fixture.db(), "SELECT count(*) FROM metadata_collection_marks") == 0,
            "collection leaves its private scratch tables empty");
}
IndexCollectionReport collect_checked(Fixture& fixture, const Reachable& expected) {
    const auto before = stored_nodes(fixture.db());
    const auto page_size = scalar(fixture.db(), "PRAGMA page_size");
    const auto file_before = scalar(fixture.db(), "PRAGMA page_count") * page_size;
    const auto free_before = scalar(fixture.db(), "PRAGMA freelist_count") * page_size;
    const auto report = fixture.index.collect();
    check_report(fixture, before, expected, file_before, free_before, report);
    return report;
}

void retained_union_and_release() {
    Fixture fixture;
    auto oldest = fixture.current;
    fixture.append(1);
    fixture.append(2);
    auto old = fixture.current;
    const auto old_id = fixture.index.ordered(old, OrderedMetadata::active, 1);
    fixture.append(3);
    fixture.append(4, false);
    auto prepared = fixture.append(5, true, false);
    const auto losing_id = fixture.index.ordered(fixture.current, OrderedMetadata::arrival, 3);
    MetadataLeasePtr parent;
    {
        auto preparation = fixture.index.prepare();
        auto snapshot = fixture.current->snapshot();
        fixture.index.begin();
        snapshot.active = fixture.index.erase_ordered(snapshot.active, OrderedMetadata::active, 3,
            fixture.index.ordered(fixture.current, OrderedMetadata::active, 3));
        snapshot.active = fixture.index.erase_ordered(snapshot.active, OrderedMetadata::active, 2,
            fixture.index.ordered(fixture.current, OrderedMetadata::active, 2));
        snapshot.active = fixture.index.insert_ordered(snapshot.active, OrderedMetadata::active, 2, losing_id);
        --snapshot.active_height;
        fixture.index.commit();
        parent = fixture.index.pin(snapshot, fixture.genesis);
    }
    auto copied = old;
    MetadataLeasePtr assigned = oldest;
    assigned = copied;
    MetadataLeasePtr moved = std::move(copied);
    old.reset();
    require(!copied && assigned == moved, "lease copies and moves retain one immutable registration");
    {
        auto preparation = fixture.index.prepare();
        require(fixture.index.pin(moved->snapshot(), fixture.genesis) == moved,
                "pinning an existing version reuses its registration");
    }
    const auto before = stored_nodes(fixture.db());
    require(!union_for(before, {fixture.current->snapshot()}).contains(moved->snapshot().active),
            "retained old active root is outside the current root union");
    const auto other_roots = union_for(before, {fixture.current->snapshot(), oldest->snapshot(),
                                              moved->snapshot(), prepared->snapshot()});
    Reachable parent_only;
    for (const auto& hash : union_for(before, {parent->snapshot()}))
        if (!other_roots.contains(hash)) parent_only.insert(hash);
    require(!parent_only.empty() && parent_only.contains(parent->snapshot().active),
            "temporary parent owns nodes absent from every other retained tree");
    auto expected = union_for(before, {fixture.current->snapshot(), oldest->snapshot(), moved->snapshot(),
                                      prepared->snapshot(), parent->snapshot()});
    collect_checked(fixture, expected);
    require(fixture.index.ordered(moved, OrderedMetadata::active, 1) == old_id &&
            fixture.index.find(moved, old_id).has_value(), "retained version remains readable after collection");
    require(fixture.index.ordered(parent, OrderedMetadata::active, 1) == old_id &&
            fixture.index.ordered(parent, OrderedMetadata::active, 2) == losing_id &&
            fixture.index.ordered(prepared, OrderedMetadata::active, 4) != old_id,
            "unpublished parent-active and final roots have independent leases");
    parent.reset();
    const auto parent_release = collect_checked(fixture, other_roots);
    require(parent_release.nodes_removed == parent_only.size(),
            "releasing only the parent lease removes exactly its otherwise unreachable nodes");
    oldest.reset();
    assigned.reset();
    moved.reset();
    prepared.reset();
    expected = union_for(stored_nodes(fixture.db()), {fixture.current->snapshot()});
    const auto reduced = collect_checked(fixture, expected);
    require(reduced.nodes_removed != 0, "releasing the last old lease permits its unreachable nodes to be removed");
    require(collect_checked(fixture, expected).nodes_removed == 0, "repeated collection is logically idempotent");

    // The index's current publication remains authoritative even if a caller
    // temporarily releases its external lease before acquiring another one.
    const auto published = fixture.current->snapshot();
    fixture.current.reset();
    require(collect_checked(fixture, expected).nodes_removed == 0,
            "published roots survive without an external lease");
    {
        auto preparation = fixture.index.prepare();
        fixture.current = fixture.index.pin(published, fixture.genesis);
    }
    require(fixture.index.ordered(fixture.current, OrderedMetadata::active, 1) == old_id,
            "published roots can be leased after collection");
}

void latest_only_negative_control() {
    Fixture fixture;
    fixture.append(1);
    fixture.append(2);
    const auto old = fixture.current;
    fixture.append(3);
    const auto nodes = stored_nodes(fixture.db());
    const auto latest = union_for(nodes, {fixture.current->snapshot()});
    require(!latest.contains(old->snapshot().active), "negative control has an old root absent from the latest tree");
    for (const auto& [id, bytes] : nodes) {
        (void)bytes;
        if (!latest.contains(id)) sql(fixture.db(), "DELETE FROM metadata_nodes WHERE hash=" + blob(id));
    }
    rejects("latest-only collection would damage a retained snapshot", [&] {
        (void)fixture.index.ordered(old, OrderedMetadata::active, 1);
    }, "missing");
}

void registration_retirement() {
    Fixture fixture;
    for (std::uint64_t i = 1; i <= 96; ++i) {
        fixture.append(i);
        (void)fixture.append(1'000 + i, true, false);
        const auto stats = fixture.index.stats();
        require(stats.live_leases == 1 && stats.lease_registrations <= 2,
                "ordinary appends and abandoned attempts retire expired registrations");
    }
    std::vector<MetadataLeasePtr> retained;
    for (std::uint64_t i = 1; i <= 24; ++i) retained.push_back(fixture.append(2'000 + i));
    const auto high_water = fixture.index.stats();
    require(high_water.live_leases == retained.size() && high_water.lease_capacity >= retained.size(),
            "external versions account for the registry's live size");
    retained.clear();
    {
        auto preparation = fixture.index.prepare();
        const auto retired = fixture.index.stats();
        require(retired.live_leases == 1 && retired.lease_registrations == 1 &&
                retired.lease_capacity == high_water.lease_capacity,
                "retirement removes weak entries while vector capacity keeps its measured high-water mark");
    }
    const auto expected = union_for(stored_nodes(fixture.db()), {fixture.current->snapshot()});
    collect_checked(fixture, expected);
    std::cout << "metadata lease registry live=1 retained_capacity=" << high_water.lease_capacity << '\n';
}

void exclusive_guards() {
    Fixture fixture;
    const auto empty = fixture.current;
    const auto original = fixture.index.published();
    const auto changes = sqlite3_total_changes64(fixture.db());
    {
        auto preparation = fixture.index.prepare();
        rejects("preparation excludes collection", [&] { fixture.index.require_collectable(); });
        rejects("preparation cannot recursively enter", [&] { (void)fixture.index.prepare(); });
        fixture.index.begin();
        rejects("writer excludes collection", [&] { (void)fixture.index.collect(); });
        fixture.index.commit();
    }
    require(fixture.index.published() == original && sqlite3_total_changes64(fixture.db()) == changes,
            "healthy exclusion failures preserve publication and issue no mutations");
    fixture.append(1);
    bool visited = false;
    fixture.index.visit_ordered(fixture.current, OrderedMetadata::arrival,
        [&](std::uint64_t, const Hash&) {
            visited = true;
            rejects("borrowed visitor excludes collection", [&] { (void)fixture.index.collect(); });
            rejects("borrowed visitor excludes preparation", [&] { (void)fixture.index.prepare(); });
            require(fixture.index.ordered(empty, OrderedMetadata::active, 0) == fixture.genesis,
                    "an old snapshot remains readable inside a visitor");
        });
    require(visited, "visitor guard fixture entered its callback");
    fixture.index.visit_ordered(empty, OrderedMetadata::arrival,
        [](std::uint64_t, const Hash&) { throw Error("empty visitor was called"); });
    {
        const detail::IndexedBlockPath empty_path(fixture.index, empty, 0, 0, true);
        rejects("an empty borrowed path still excludes collection", [&] { fixture.index.require_collectable(); });
        require(empty_path.empty(), "empty path retains its explicit extent");
    }
    {
        const detail::IndexedBlockPath old_path(fixture.index, empty, 0, 1, false);
        rejects("a path from an old version excludes collection", [&] { (void)fixture.index.collect(); });
        require(old_path.at(0) == fixture.genesis, "old path remains usable after rejected maintenance");
    }
    fixture.index.require_collectable();
    ChainMetadataIndex foreign;
    rejects("a lease cannot authorize reads from another workspace", [&] { foreign.require_lease(empty); });
    foreign.require_usable();
    rejects("unpublished workspace excludes collection", [&] { foreign.require_collectable(); });
    auto builder = foreign.prepare(true);
    foreign.begin();
    const auto root = foreign.insert_ordered({}, OrderedMetadata::active, 0, fixture.genesis, true);
    foreign.commit();
    const auto pinned = foreign.pin(MetadataSnapshot{.active = root}, fixture.genesis);
    foreign.begin();
    rejects("private compaction cannot remove a leased builder root", [&] {
        (void)foreign.insert_ordered(root, OrderedMetadata::active, 1, record(0, 1, 9).id, true);
    });
    foreign.commit();
    require(foreign.ordered(pinned, OrderedMetadata::active, 0) == fixture.genesis,
            "rejected private compaction preserves the retained builder version");
}

struct SqlGuard {
    std::uint64_t prepared = 0, executed = 0;
    static int authorize(void* context, int, const char*, const char*, const char*, const char*) {
        ++static_cast<SqlGuard*>(context)->prepared;
        return SQLITE_DENY;
    }
    static int trace(unsigned, void* context, void*, void*) {
        ++static_cast<SqlGuard*>(context)->executed;
        return 0;
    }
};
void allocation_boundaries() {
    Fixture fixture;
    fixture.append(1);
    const auto abandoned = fixture.append(2, true, false)->snapshot();
    (void)abandoned;
    const auto before = stored_nodes(fixture.db());
    const auto publication = fixture.index.published();
    const auto changes = sqlite3_total_changes64(fixture.db());
    bool allocation_failed = false;
    {
        allocation_fault::Scope fail(0);
        try { (void)fixture.index.collect(); }
        catch (const std::bad_alloc&) { allocation_failed = true; }
    }
    require(allocation_failed && fixture.index.published() == publication &&
            sqlite3_total_changes64(fixture.db()) == changes && stored_nodes(fixture.db()) == before,
            "collector workspace allocation fails before every SQL mutation and preserves authority");
    fixture.index.require_collectable();
    IndexCollectionReport report;
    const auto expected = union_for(before, {publication});
    {
        allocation_fault::Scope one_allocation(1);
        report = fixture.index.collect();
        require(allocation_fault::remaining == 0, "collector uses its single preallocated C++ workspace");
    }
    require(keys(stored_nodes(fixture.db())) == expected && report.nodes_removed != 0,
            "clean allocation failure permits immediate successful collection retry");

    auto prepared = fixture.append(3, true, false);
    auto old = fixture.current;
    const auto registration_count = fixture.index.stats().lease_registrations;
    {
        auto preparation = fixture.index.prepare();
        auto different = prepared->snapshot();
        ++different.active_height;
        bool pin_failed = false;
        {
            allocation_fault::Scope fail(0);
            try { (void)fixture.index.pin(different, fixture.genesis); }
            catch (const std::bad_alloc&) { pin_failed = true; }
        }
        require(pin_failed && fixture.index.published() == publication &&
                fixture.index.stats().lease_registrations <= registration_count,
                "lease allocation failure leaves the published snapshot and registry usable");
    }
    SqlGuard guard;
    {
        std::optional<ChainMetadataIndex::Preparation> preparation;
        preparation.emplace(fixture.index.prepare());
        std::optional<detail::IndexedBlockPath> path;
        path.emplace(fixture.index, old, 0, 1, false);
        sqlite3_set_authorizer(fixture.db(), SqlGuard::authorize, &guard);
        sqlite3_trace_v2(fixture.db(), SQLITE_TRACE_STMT, SqlGuard::trace, &guard);
        {
            allocation_fault::Scope no_allocation(0);
            fixture.current = std::move(prepared);
            preparation->publish(fixture.current);
            old.reset();
            path.reset();
            preparation.reset();
        }
    }
    sqlite3_set_authorizer(fixture.db(), nullptr, nullptr);
    sqlite3_trace_v2(fixture.db(), 0, nullptr, nullptr);
    require(guard.prepared == 0 && guard.executed == 0 && fixture.index.published() == fixture.current->snapshot(),
            "publication and old lease, path, and preparation release perform no SQL or ordinary allocation");
    fixture.index.require_collectable();
}

enum class Damage { missing, bytes, domain, ordinal, count, genesis, prefix };
void authenticated_faults() {
    for (const auto damage : {Damage::missing, Damage::bytes, Damage::domain, Damage::ordinal,
                              Damage::count, Damage::genesis, Damage::prefix}) {
        Fixture fixture;
        fixture.append(1);
        fixture.append(2);
        (void)fixture.append(3, true, false);
        auto nodes = stored_nodes(fixture.db());
        MetadataLeasePtr invalid;
        if (damage == Damage::missing || damage == Damage::bytes) {
            const auto target = fixture.current->snapshot().active;
            sql(fixture.db(), damage == Damage::missing ?
                "DELETE FROM metadata_nodes WHERE hash=" + blob(target) :
                "UPDATE metadata_nodes SET node=zeroblob(length(node)) WHERE hash=" + blob(target));
        } else {
            auto preparation = fixture.index.prepare();
            auto snapshot = fixture.current->snapshot();
            auto genesis = fixture.genesis;
            if (damage == Damage::domain) {
                snapshot.active = snapshot.arrivals;
                snapshot.active_height = snapshot.arrival_count - 1;
            } else if (damage == Damage::ordinal) {
                fixture.index.begin();
                snapshot.active = fixture.index.insert_ordered({}, OrderedMetadata::active, 0, genesis);
                snapshot.active = fixture.index.insert_ordered(snapshot.active, OrderedMetadata::active, 2,
                    fixture.index.ordered(fixture.current, OrderedMetadata::active, 2));
                snapshot.active_height = 1;
                fixture.index.commit();
            } else if (damage == Damage::count) {
                ++snapshot.arrival_count;
            } else if (damage == Damage::genesis) {
                genesis.front() ^= 1;
            } else {
                auto forged = nodes.at(snapshot.entries);
                require(forged.size() == 147 && forged.front() == 1, "prefix fixture has an entry branch");
                std::swap_ranges(forged.begin() + 51, forged.begin() + 99, forged.begin() + 99);
                snapshot.entries = tagged_hash("CupidCoin/entry-index-node/v1", forged);
                sql(fixture.db(), "INSERT INTO metadata_nodes VALUES(" + blob(snapshot.entries) + ',' + blob(forged) + ')');
            }
            invalid = fixture.index.pin(snapshot, genesis);
        }
        const auto before = stored_nodes(fixture.db());
        const auto publication = fixture.index.published();
        rejects("reachable metadata corruption rejects collection", [&] { (void)fixture.index.collect(); });
        require(stored_nodes(fixture.db()) == before && fixture.index.published() == publication &&
                sqlite3_get_autocommit(fixture.db()) != 0,
                "authentication failure rolls back all collection mutations");
        rejects("authentication failure requires reopen", [&] { fixture.index.require_usable(); });
    }
}

enum class Fault { root_omission, mark_omission, extra_delete, second_walk, commit_veto,
                   after_commit, rollback, full };
struct FaultState {
    sqlite3* db = nullptr;
    Fault kind = Fault::commit_veto;
    const char* injection = nullptr;
    bool swept = false, injected = false, committed = false;
    static int authorize(void* context, int action, const char* first, const char*, const char*, const char*) {
        const auto& fault = *static_cast<FaultState*>(context);
        if (fault.kind == Fault::after_commit && fault.committed && action == SQLITE_PRAGMA) return SQLITE_DENY;
        if (fault.kind == Fault::rollback &&
            ((action == SQLITE_DELETE && first && std::strcmp(first, "metadata_nodes") == 0) ||
             (action == SQLITE_TRANSACTION && first && std::strcmp(first, "ROLLBACK") == 0))) return SQLITE_DENY;
        return SQLITE_OK;
    }
    static int commit(void* context) {
        auto& fault = *static_cast<FaultState*>(context);
        fault.committed = true;
        return fault.kind == Fault::commit_veto ? 1 : 0;
    }
    static int trace(unsigned, void* context, void* statement, void*) {
        auto& fault = *static_cast<FaultState*>(context);
        const auto* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!text) return 0;
        if (std::string_view(text).starts_with("DELETE FROM metadata_nodes WHERE NOT EXISTS")) fault.swept = true;
        if (fault.kind == Fault::second_walk && fault.swept && !fault.injected &&
            std::string_view(text).starts_with("SELECT node FROM metadata_nodes")) {
            fault.injected = true;
            if (sqlite3_exec(fault.db, fault.injection, nullptr, nullptr, nullptr) != SQLITE_OK) std::terminate();
        }
        return 0;
    }
};
void sql_faults() {
    for (const auto kind : {Fault::root_omission, Fault::mark_omission, Fault::extra_delete, Fault::second_walk,
                           Fault::commit_veto, Fault::after_commit, Fault::rollback, Fault::full}) {
        Fixture fixture;
        const auto count = kind == Fault::full ? 64U : 3U;
        for (std::uint64_t i = 1; i <= count; ++i) fixture.append(i);
        (void)fixture.append(10'000, true, false);
        auto* db = fixture.db();
        const auto before = stored_nodes(db);
        const auto expected = union_for(before, {fixture.current->snapshot()});
        const auto kept = fixture.current->snapshot().active;
        const auto discarded = std::ranges::find_if(before, [&](const auto& row) { return !expected.contains(row.first); });
        require(discarded != before.end(), "fault fixture contains unreachable scratch nodes");
        const auto publication = fixture.index.published();
        const std::string injection = "DELETE FROM metadata_nodes WHERE hash=" + blob(kept);
        FaultState fault{db, kind, injection.c_str()};
        if (kind == Fault::root_omission) {
            sql(db, "CREATE TEMP TRIGGER omit_root BEFORE INSERT ON metadata_collection_roots "
                    "WHEN substr(NEW.descriptor,1,1)=X'00' BEGIN SELECT RAISE(IGNORE); END");
        } else if (kind == Fault::mark_omission) {
            sql(db, "CREATE TEMP TRIGGER omit_mark BEFORE INSERT ON metadata_collection_marks WHEN NEW.hash=" +
                blob(kept) + " BEGIN SELECT RAISE(IGNORE); END");
        } else if (kind == Fault::extra_delete) {
            sql(db, "CREATE TEMP TRIGGER extra_delete AFTER DELETE ON metadata_nodes WHEN OLD.hash=" +
                blob(discarded->first) + " BEGIN " + injection + "; END");
        } else if (kind == Fault::full) {
            require(scalar(db, "PRAGMA freelist_count") == 0, "full-disk fixture starts without free pages");
            sql(db, "PRAGMA max_page_count=" + std::to_string(scalar(db, "PRAGMA page_count")));
        }
        sqlite3_set_authorizer(db, FaultState::authorize, &fault);
        sqlite3_trace_v2(db, SQLITE_TRACE_STMT, FaultState::trace, &fault);
        sqlite3_commit_hook(db, FaultState::commit, &fault);
        rejects("SQL fault rejects metadata collection", [&] { (void)fixture.index.collect(); });
        sqlite3_commit_hook(db, nullptr, nullptr);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        sqlite3_set_authorizer(db, nullptr, nullptr);
        if (kind == Fault::rollback) {
            require(sqlite3_get_autocommit(db) == 0, "denied rollback leaves the failed private transaction visible");
            sql(db, "ROLLBACK");
        }
        if (kind == Fault::after_commit) {
            require(fault.committed && keys(stored_nodes(db)) == expected,
                    "error after private commit retains the committed exact root union");
        } else {
            require(stored_nodes(db) == before && sqlite3_get_autocommit(db) != 0,
                    "failed collection rolls back the complete original node set");
        }
        if (kind == Fault::second_walk)
            require(fault.swept && fault.injected, "independent second walk detects damage introduced after the sweep");
        if (kind == Fault::commit_veto) require(fault.committed, "commit-veto fixture reached private commit");
        require(fixture.index.published() == publication, "SQL failure never changes the published metadata descriptor");
        rejects("SQL or commit failure requires reopen even after external cleanup", [&] { fixture.index.require_usable(); });
    }
}
} // namespace

int main() {
    try {
        require_crypto();
        retained_union_and_release();
        latest_only_negative_control();
        registration_retirement();
        exclusive_guards();
        allocation_boundaries();
        authenticated_faults();
        sql_faults();
        std::cout << "metadata collection: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        allocation_fault::enabled = false;
        std::cerr << error.what() << '\n';
        return 1;
    }
}
