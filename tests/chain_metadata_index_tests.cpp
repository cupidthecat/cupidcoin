// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/chain_metadata_index.hpp"
#include "branch_support.hpp"
#include <chrono>
#include <iostream>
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
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().entry(Hash{})), ChainEntry>);
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().header(Hash{})), BlockHeader>);
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().tip_header()), BlockHeader>);
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().work()), Work>);

std::array<sqlite3*, 8> workspaces{};
std::size_t workspace_count = 0;
int capture_workspace(sqlite3* db, char**, const sqlite3_api_routines*) {
    const auto* path = sqlite3_db_filename(db, "main");
    if ((!path || !*path) && workspace_count < workspaces.size())
        workspaces[workspace_count++] = db;
    return SQLITE_OK;
}
class Capture {
public:
    Capture() {
        require(workspace_count == 0 &&
                sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_workspace)) == SQLITE_OK,
                "capture temporary metadata connections");
    }
    ~Capture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_workspace));
        workspaces.fill(nullptr);
        workspace_count = 0;
    }
    sqlite3* get() const {
        for (std::size_t i = 0; i < workspace_count; ++i) {
            sqlite3_stmt* statement = nullptr;
            const auto status = sqlite3_prepare_v2(workspaces[i],
                "SELECT 1 FROM sqlite_schema WHERE name='metadata_nodes'", -1, &statement, nullptr);
            const bool found = status == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW;
            sqlite3_finalize(statement);
            if (found) return workspaces[i];
        }
        throw Error("metadata workspace was not captured");
    }
};
void sql(sqlite3* db, const std::string& command) {
    require(sqlite3_exec(db, command.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
            "metadata fixture SQL mutation");
}
AnchoredIndexRecord record(std::uint64_t index) {
    auto header = genesis_block(params).header;
    header.height = index + 1;
    header.nonce = index;
    header.timestamp += index;
    const auto identifier = block_id(header);
    return {identifier, header, tagged_hash("metadata-body", identifier),
            block_work(header.bits), tagged_hash("metadata-undo", identifier), static_cast<std::size_t>(index)};
}
void same_record(const AnchoredIndexRecord& actual, const AnchoredIndexRecord& expected) {
    require(actual.id == expected.id && encode_header(actual.header) == encode_header(expected.header) &&
            actual.body_hash == expected.body_hash && actual.work == expected.work &&
            actual.undo_hash == expected.undo_hash && actual.undo_items == expected.undo_items,
            "authenticated record preserves every metadata field");
}

void bounded_history() {
    constexpr std::uint64_t count = 25'000;
    ChainMetadataIndex index;
    const auto start = std::chrono::steady_clock::now();
    Hash root{};
    index.begin();
    for (std::uint64_t i = 0; i < count; ++i) {
        root = index.insert(root, record(i), true);
        if ((i + 1) % detail::METADATA_INDEX_BUILD_BATCH == 0) {
            index.commit();
            index.begin();
        }
    }
    index.commit();
    index.publish(root);
    const auto built = std::chrono::steady_clock::now();
    const auto before = index.stats();
    require(before.nodes == 2 * count - 1 && before.file_bytes > 8 * 1024 * 1024 &&
            before.cache_writes > 0, "private builder retains exactly one compact authenticated trie on disk");
    for (std::uint64_t i = 0; i < count; i += 13) {
        const auto expected = record((i * 104729) % count);
        const auto found = index.find(root, expected.id);
        require(found.has_value(), "historical metadata is found after cache eviction");
        same_record(*found, expected);
        require(!index.find(root, record(count + i).id), "absence is proved from the authenticated root");
    }
    const auto read = std::chrono::steady_clock::now();
    const auto after = index.stats();
    require(before.cache_bytes <= 2 * 1024 * 1024 && after.cache_bytes <= 2 * 1024 * 1024,
            "metadata page cache remains within the measured 2 MiB allowance");
    index.begin();
    const auto added = record(count);
    const auto next = index.insert(root, added);
    index.commit();
    require(!index.find(root, added.id) && index.find(next, added.id).has_value(),
            "an unpublished metadata root cannot alter the earlier snapshot");
    index.publish(next);
    same_record(*index.find(root, record(0).id), record(0));
    std::cout << "metadata index entries=" << count << " nodes=" << before.nodes
              << " logical_file_bytes=" << before.file_bytes << " cache_bytes=" << after.cache_bytes
              << " cache_writes=" << before.cache_writes
              << " build_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(built - start).count()
              << " lookup_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(read - built).count() << '\n';
}

void corruption() {
    const auto first = record(0), second = record(1);
    for (const bool remove : {false, true}) {
        Capture capture;
        ChainMetadataIndex index;
        index.begin();
        const auto leaf = index.insert({}, first);
        const auto root = index.insert(leaf, second);
        index.commit();
        index.publish(root);
        require(index.find(root, first.id).has_value(), "original leaf is reachable");
        auto* db = capture.get();
        if (remove) sql(db, "DELETE FROM metadata_nodes WHERE hash=" + blob(leaf));
        else sql(db, "UPDATE metadata_nodes SET node=zeroblob(length(node)) WHERE hash=" + blob(leaf));
        rejects("missing or corrupt authenticated leaf is not interpreted as absence", [&] {
            (void)index.find(root, first.id);
        });
        rejects("damaged metadata workspace is unavailable", [&] { (void)index.find(root, second.id); });
    }
}

void selected(const std::filesystem::path& path, const Forks& fixture) {
    Node node(path, params, ChainstateMode::persistent_branches);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
        node.accept_block(*block, now);
}
Node indexed(const std::filesystem::path& path, std::optional<RestartAnchor> anchor = std::nullopt) {
    return Node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, anchor);
}
void compare_chain(const Chain& actual, const Chain& expected) {
    require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
            actual.ledger() == expected.ledger() && actual.arrival_order() == expected.arrival_order(),
            "indexed chain agrees with independent in-memory chain");
    for (const auto& id : actual.arrival_order()) {
        const auto a = actual.entry(id), b = expected.entry(id);
        require(actual.contains(id) && encode_header(a.header) == encode_header(b.header) &&
                a.body_hash == b.body_hash && a.work == b.work && a.undo_items() == b.undo_items() &&
                a.undo_hash().has_value() && !a.has_resident_delta() && *actual.delta(id) == *expected.delta(id),
                "indexed record, work and on-demand undo match independent consensus replay");
        require(actual.is_active(id) == expected.is_active(id), "active membership is exact");
    }
    for (std::uint64_t i = 0; i <= expected.tip_header().height; ++i)
        require(actual.active_id(i) == expected.active_id(i), "active-height mapping is exact");
}
void fork_and_restart(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    RestartAnchor prefix, latest;
    {
        Node normal(path, params);
        require(!normal.chain().indexed_metadata(), "default open retains existing metadata representation");
        prefix = normal.restart_anchor();
    }
    Chain expected(params);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
        expected.add(*block, now);
    {
        auto node = indexed(path, prefix);
        require(node.chain().indexed_metadata() && node.restart_anchor() == prefix,
                "explicit indexed open authenticates the local prefix");
        compare_chain(node.chain(), expected);
        const auto old = node.chain();
        const auto old_entry = node.chain().entry(id(fixture.a2));
        const std::array side{fixture.b2, fixture.b3, fixture.b4};
        require(node.try_accept_losing_batch(side, now) == side.size(), "indexed metadata supports staged losing imports");
        for (const auto& block : side) expected.add(block, now);
        require(!old.contains(id(fixture.b2)) && node.chain().contains(id(fixture.b2)),
                "copied metadata root does not observe later losing imports");
        compare_chain(node.chain(), expected);
        require(node.accept_block(fixture.b5, now).tip_changed && expected.add(fixture.b5, now).tip_changed,
                "indexed metadata supports winning side-branch reorganization");
        compare_chain(node.chain(), expected);
        require(old.tip() == id(fixture.a4) && old.active_id(4) == id(fixture.a4) &&
                old.entry(id(fixture.a2)).body_hash == old_entry.body_hash &&
                !old.contains(id(fixture.b5)), "old root and owned value survive reorganization");
        require(node.accept_block(fixture.a5, now).added && expected.add(fixture.a5, now).added,
                "old parent is still available after reorganization");
        require(node.accept_block(fixture.a6, now).tip_changed && expected.add(fixture.a6, now).tip_changed,
                "reverse reorganization selects the complete winning branch");
        compare_chain(node.chain(), expected);
        node.verify();
        latest = node.restart_anchor();
    }
    {
        auto node = indexed(path, prefix);
        require(node.startup_storage_report()->anchored_blocks == prefix.blocks &&
                node.startup_storage_report()->block_records == latest.blocks - prefix.blocks &&
                node.restart_anchor() == latest, "indexed anchor restores prefix and independently validates suffix");
        compare_chain(node.chain(), expected);
        node.verify();
    }
    {
        auto node = indexed(path);
        compare_chain(node.chain(), expected);
        node.verify();
    }
    Node normal(path, params);
    require(!normal.chain().indexed_metadata() && normal.restart_anchor() == latest,
            "indexed operation leaves durable format and normal reopen unchanged");
}

void scratch_failure(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    {
        Capture capture;
        auto node = indexed(path);
        bool reached = false;
        const auto deny = +[](void* context, int action, const char* table, const char*, const char*, const char*) {
            if (action == SQLITE_INSERT && table && std::string_view(table) == "metadata_nodes") {
                *static_cast<bool*>(context) = true;
                return SQLITE_DENY;
            }
            return SQLITE_OK;
        };
        auto* workspace = capture.get();
        require(sqlite3_set_authorizer(workspace, deny, &reached) == SQLITE_OK, "inject metadata write failure");
        rejects("scratch publication fails before durable commit", [&] { node.accept_block(fixture.b2, now); });
        require(reached, "actual metadata insertion denied");
        require(sqlite3_set_authorizer(workspace, nullptr, nullptr) == SQLITE_OK, "remove metadata fault");
        rejects("failed metadata workspace requires reopen", [&] { (void)node.chain(); });
        Database db(path);
        require(db.scalar("SELECT count(*) FROM blocks") == 4 &&
                db.scalar("SELECT count(*) FROM branch_roots") == 4,
                "main database remains at the committed prefix");
    }
    auto node = indexed(path);
    require(!node.chain().contains(id(fixture.b2)) && node.accept_block(fixture.b2, now).added,
            "fresh metadata workspace permits the same validated import");
    node.verify();
}

void main_commit_failure(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    {
        ConnectionCapture capture;
        auto node = indexed(path);
        const auto old = node.chain();
        CommitHook fault(capture.get(), true);
        rejects("main commit fails after scratch preparation", [&] { node.accept_block(fixture.b2, now); });
        fault.stop();
        require(fault.calls == 1, "main database commit was attempted");
        require(old.tip() == id(fixture.a4) && !old.contains(id(fixture.b2)),
                "prepared scratch path remains unreachable from the old metadata root");
        rejects("main commit failure requires reopen", [&] { (void)node.chain(); });
        Database db(path);
        require(db.scalar("SELECT count(*) FROM blocks") == 4, "commit veto preserves durable history");
    }
    auto node = indexed(path);
    require(!node.chain().contains(id(fixture.b2)) && node.accept_block(fixture.b2, now).added,
            "reopened index contains only committed history and supports retry");
    node.verify();
}

void live_corruption(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    {
        Capture capture;
        auto node = indexed(path);
        const auto parent = id(fixture.a2);
        sql(capture.get(), "DELETE FROM metadata_nodes WHERE length(node)=349 AND substr(node,2,48)=" +
                           blob(parent));
        rejects("missing accepted entry is not an unknown block", [&] { (void)node.chain().contains(parent); });
        rejects("live metadata corruption invalidates node access", [&] { (void)node.chain(); });
        Database db(path);
        require(db.scalar("SELECT count(*) FROM blocks") == 4 &&
                db.scalar("SELECT count(*) FROM branch_roots") == 4, "scratch damage does not mutate history");
    }
    auto node = indexed(path);
    require(node.chain().contains(id(fixture.a2)), "reopen reconstructs missing scratch metadata");
    node.verify();
}

void allocation_after_ack(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    ConnectionCapture capture;
    StoredChain stored(path, ChainstateMode::indexed_metadata);
    const auto old = stored.chain;
    const std::array side{fixture.b2, fixture.b3, fixture.b4};
    {
        WalHook hook(capture.get(), WalAction::deny_allocation);
        std::size_t count = 0;
        {
            allocation_fault::Scope scope;
            count = stored.storage.accept_losing_batch(stored.chain, side, now);
        }
        hook.stop();
        require(hook.calls == 1 && count == side.size(), "indexed batch publishes without allocation after commit");
    }
    require_closed(capture.get());
    require(old.tip() == stored.chain.tip() && !old.contains(id(fixture.b2)),
            "losing batch changes metadata without changing selected tip");
    rejects("superseded metadata snapshot cannot publish to the store", [&] {
        auto stale = old;
        (void)stored.storage.accept_block(stale, fixture.b2, now);
    }, "superseded");
    require_closed(capture.get());
    {
        WalHook hook(capture.get(), WalAction::deny_allocation);
        ChainChange change;
        {
            allocation_fault::Scope scope;
            change = stored.add(fixture.b5);
        }
        hook.stop();
        require(hook.calls == 1 && change.tip_changed, "indexed winner publishes without allocation after commit");
    }
    require_closed(capture.get());
    require(!old.contains(id(fixture.b2)) && stored.chain.tip() == id(fixture.b5) &&
            stored.chain.ledger() == fixture.states.at(id(fixture.b5)),
            "publication retains old metadata snapshot and exact winning ledger");
}
} // namespace

int main() {
    try {
        require_crypto();
        bounded_history();
        corruption();
        TemporaryDirectory temp;
        const Forks fixture(KeyPair::generate(), KeyPair::generate());
        fork_and_restart(temp.path / "fork", fixture);
        scratch_failure(temp.path / "scratch-failure", fixture);
        main_commit_failure(temp.path / "main-failure", fixture);
        live_corruption(temp.path / "live-corruption", fixture);
        allocation_after_ack(temp.path / "allocation-after-ack", fixture);
        const auto legacy = temp.path / "legacy";
        { Node node(legacy, params); }
        rejects("indexed metadata cannot silently activate v3", [&] { (void)indexed(legacy); });
        std::cout << "indexed metadata: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
