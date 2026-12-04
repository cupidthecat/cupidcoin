// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "../src/chain_metadata_index.hpp"
#include "../src/chain_paths.hpp"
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
using detail::MetadataSnapshot;
using detail::OrderedMetadata;
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().entry(Hash{})), ChainEntry>);
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().header(Hash{})), BlockHeader>);
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().tip_header()), BlockHeader>);
static_assert(std::is_same_v<decltype(std::declval<const Chain&>().work()), Work>);
static_assert(std::is_same_v<decltype(std::declval<const BlockPath&>().at(0)), Hash>);
static_assert(noexcept(std::declval<const BlockPath&>().size()));
static_assert(noexcept(std::declval<const BlockPath&>().empty()));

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
    auto preparation = index.prepare(true);
    const auto start = std::chrono::steady_clock::now();
    MetadataSnapshot snapshot;
    index.begin();
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto value = record(i);
        snapshot.entries = index.insert(snapshot.entries, value, true);
        snapshot.arrivals = index.insert_ordered(snapshot.arrivals, OrderedMetadata::arrival, i, value.id, true);
        snapshot.active = index.insert_ordered(snapshot.active, OrderedMetadata::active, i, value.id, true);
        ++snapshot.arrival_count;
        snapshot.active_height = i;
        if ((i + 1) % detail::METADATA_INDEX_BUILD_BATCH == 0) {
            index.commit();
            index.begin();
        }
    }
    index.commit();
    const auto lease = index.pin(snapshot, record(0).id);
    preparation.publish(lease);
    const auto built = std::chrono::steady_clock::now();
    const auto before = index.stats();
    require(before.nodes == 3 * (2 * count - 1) && before.file_bytes > 24 * 1024 * 1024 &&
            before.cache_writes > 0, "private builder retains three compact authenticated tries on disk");
    for (std::uint64_t i = 0; i < count; i += 13) {
        const auto ordinal = (i * 104729) % count;
        const auto expected = record(ordinal);
        const auto found = index.find(lease, expected.id);
        require(found.has_value(), "historical metadata is found after cache eviction");
        same_record(*found, expected);
        require(!index.find(lease, record(count + i).id), "absence is proved from the authenticated root");
        require(index.ordered(lease, OrderedMetadata::arrival, ordinal) == expected.id &&
                index.ordered(lease, OrderedMetadata::active, ordinal) == expected.id,
                "ordered bindings remain exact after cache eviction");
    }
    std::uint64_t visited = 0;
    index.visit_ordered(lease, OrderedMetadata::arrival, [&](std::uint64_t ordinal, const Hash& id) {
        require(ordinal == visited && id == record(ordinal).id, "visitor streams every arrival in ordinal order");
        ++visited;
    });
    require(visited == count, "ordered stream is complete");
    rejects("a caller may stop an ordered visit", [&] {
        index.visit_ordered(lease, OrderedMetadata::arrival,
            [](std::uint64_t, const Hash&) { throw Error("caller stopped"); });
    }, "caller stopped");
    require(index.ordered(lease, OrderedMetadata::arrival, 0) == record(0).id,
            "caller failure leaves a valid metadata workspace usable");
    const auto read = std::chrono::steady_clock::now();
    const auto after = index.stats();
    require(before.cache_bytes <= 2 * 1024 * 1024 && after.cache_bytes <= 2 * 1024 * 1024,
            "metadata page cache remains within the measured 2 MiB allowance");
    index.begin();
    const auto added = record(count);
    auto next = snapshot;
    next.entries = index.insert(next.entries, added);
    next.arrivals = index.insert_ordered(next.arrivals, OrderedMetadata::arrival, next.arrival_count, added.id);
    ++next.arrival_count;
    next.active = index.erase_ordered(next.active, OrderedMetadata::active, 0, record(0).id);
    next.active = index.insert_ordered(next.active, OrderedMetadata::active, 0, added.id);
    index.commit();
    const auto next_lease = index.pin(next, added.id);
    require(!index.find(lease, added.id) && index.find(next_lease, added.id).has_value() &&
            index.ordered(lease, OrderedMetadata::active, 0) == record(0).id &&
            index.ordered(next_lease, OrderedMetadata::active, 0) == added.id && index.published() == snapshot,
            "an unpublished metadata root cannot alter the earlier snapshot");
    preparation.publish(next_lease);
    require(index.published() == next, "entry, arrival and active roots publish in one snapshot");
    same_record(*index.find(lease, record(0).id), record(0));
    std::cout << "metadata index entries=" << count << " nodes=" << before.nodes
              << " logical_file_bytes=" << before.file_bytes << " cache_bytes=" << after.cache_bytes
              << " cache_writes=" << before.cache_writes
              << " build_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(built - start).count()
              << " lookup_ms=" << std::chrono::duration_cast<std::chrono::milliseconds>(read - built).count() << '\n';
}

void path_views() {
    const std::array<Hash, 5> ids{record(0).id, record(1).id, record(2).id, record(3).id, record(4).id};
    const detail::SpanBlockPath resident(ids);
    const detail::SpanBlockPath empty_resident(std::span<const Hash>{});
    require(resident.size() == ids.size() && !resident.empty() && empty_resident.empty(),
            "resident paths expose their exact borrowed extent");
    for (std::uint64_t i = 0; i < resident.size(); ++i)
        require(resident.at(i) == ids[i], "resident path ordinals preserve the supplied order");
    rejects("resident path rejects its end ordinal", [&] { (void)resident.at(resident.size()); });
    rejects("empty resident path has no valid ordinal", [&] { (void)empty_resident.at(0); });

    ChainMetadataIndex index;
    auto preparation = index.prepare();
    Hash original{};
    index.begin();
    for (std::uint64_t height = 0; height < ids.size(); ++height)
        original = index.insert_ordered(original, OrderedMetadata::active, height, ids[height]);
    index.commit();
    const auto lease = index.pin(MetadataSnapshot{.active = original, .active_height = 4}, ids[0]);
    preparation.publish(lease);
    const detail::IndexedBlockPath descending(index, lease, 4, 4, true);
    const detail::IndexedBlockPath ascending(index, lease, 1, 4, false);
    const detail::IndexedBlockPath empty(index, lease, 0, 0, true);
    require(descending.size() == 4 && ascending.size() == 4 && empty.empty(),
            "indexed paths retain exact scalar counts");
    for (std::uint64_t i = 0; i < descending.size(); ++i) {
        require(descending.at(i) == ids[4 - i], "disconnect path reads the captured heights downward");
        require(ascending.at(i) == ids[i + 1], "connect path reads the captured heights upward");
        require(descending.at(descending.size() - 1 - i) == ascending.at(i),
                "reverse disconnect preserves ancestor-to-tip priority");
    }
    auto owned = descending.at(0);
    owned.front() ^= 1;
    require(owned != ids[4] && descending.at(0) == ids[4], "path results own their identifiers");
    rejects("indexed path rejects its end ordinal", [&] { (void)descending.at(descending.size()); });
    rejects("empty indexed path has no valid ordinal", [&] { (void)empty.at(0); });
    rejects("ascending height extent cannot overflow", [&] {
        (void)detail::IndexedBlockPath(index, lease, std::numeric_limits<std::uint64_t>::max(), 2, false);
    });
    rejects("descending height extent cannot underflow", [&] {
        (void)detail::IndexedBlockPath(index, lease, 0, 2, true);
    });
    require(descending.at(0) == ids[4], "caller range errors leave the authenticated workspace usable");

    index.begin();
    auto next = index.erase_ordered(original, OrderedMetadata::active, 4, ids[4]);
    next = index.erase_ordered(next, OrderedMetadata::active, 3, ids[3]);
    next = index.insert_ordered(next, OrderedMetadata::active, 4, record(9).id);
    next = index.insert_ordered(next, OrderedMetadata::active, 3, record(8).id);
    index.commit();
    const auto next_lease = index.pin(MetadataSnapshot{.active = next, .active_height = 4}, ids[0]);
    preparation.publish(next_lease);
    const detail::IndexedBlockPath replacement(index, next_lease, 3, 2, false);
    require(replacement.at(0) == record(8).id && replacement.at(1) == record(9).id,
            "backward insertion still provides the exact forward parent path");
    require(descending.at(0) == ids[4] && descending.at(1) == ids[3] && ascending.at(0) == ids[1],
            "publishing another active root cannot redirect captured paths");
    struct CallerFailure {};
    bool stopped = false;
    try {
        for (std::uint64_t i = 0; i < ascending.size(); ++i) {
            (void)ascending.at(i);
            throw CallerFailure{};
        }
    } catch (const CallerFailure&) { stopped = true; }
    require(stopped && descending.at(0) == ids[4],
            "an external path consumer failure leaves the workspace usable");
}

void path_corruption() {
    for (const bool wrong_domain : {false, true}) {
        ChainMetadataIndex index;
        auto preparation = index.prepare();
        index.begin();
        const auto root = index.insert_ordered({},
            wrong_domain ? OrderedMetadata::arrival : OrderedMetadata::active, 0, record(0).id);
        index.commit();
        const auto lease = index.pin(MetadataSnapshot{.active = root}, record(0).id);
        const detail::IndexedBlockPath path(index, lease, 0, wrong_domain ? 1 : 2, false);
        if (!wrong_domain) require(path.at(0) == record(0).id, "first path binding exists before the missing ordinal");
        rejects("a missing or wrong-domain binding cannot shorten a path", [&] {
            (void)path.at(wrong_domain ? 0 : 1);
        });
        require(path.size() == (wrong_domain ? 1U : 2U), "failed path lookup preserves its declared extent");
        rejects("path authentication failure latches the workspace unavailable", [&] { index.require_usable(); });
    }
}

void corruption() {
    const auto first = record(0), second = record(1);
    for (const bool remove : {false, true}) {
        Capture capture;
        ChainMetadataIndex index;
        auto preparation = index.prepare();
        index.begin();
        const auto leaf = index.insert({}, first);
        const auto root = index.insert(leaf, second);
        index.commit();
        const auto lease = index.pin(MetadataSnapshot{.entries = root}, first.id);
        preparation.publish(lease);
        require(index.find(lease, first.id).has_value(), "original leaf is reachable");
        auto* db = capture.get();
        if (remove) sql(db, "DELETE FROM metadata_nodes WHERE hash=" + blob(leaf));
        else sql(db, "UPDATE metadata_nodes SET node=zeroblob(length(node)) WHERE hash=" + blob(leaf));
        rejects("missing or corrupt authenticated leaf is not interpreted as absence", [&] {
            (void)index.find(lease, first.id);
        });
        rejects("damaged metadata workspace is unavailable", [&] { (void)index.find(lease, second.id); });
    }
}

void ordered_corruption() {
    const auto value = record(0).id;
    for (const auto domain : {OrderedMetadata::arrival, OrderedMetadata::active}) {
        for (const int fault : {0, 1, 2}) {
            Capture capture;
            ChainMetadataIndex index;
            auto preparation = index.prepare();
            index.begin();
            const auto first = index.insert_ordered({}, domain, 0, value);
            const auto root = index.insert_ordered(first, domain, 1, record(1).id);
            const auto replacement = index.insert_ordered({},
                fault == 2 ? (domain == OrderedMetadata::arrival ? OrderedMetadata::active : OrderedMetadata::arrival)
                           : domain,
                fault == 2 ? 0 : 1, value);
            index.commit();
            MetadataSnapshot snapshot;
            (domain == OrderedMetadata::arrival ? snapshot.arrivals : snapshot.active) = root;
            const auto lease = index.pin(snapshot, value);
            require(index.ordered(lease, domain, 0) == value, "original ordered binding is reachable");
            auto* db = capture.get();
            if (fault == 0) sql(db, "DELETE FROM metadata_nodes WHERE hash=" + blob(first));
            else sql(db, "UPDATE metadata_nodes SET node=(SELECT node FROM metadata_nodes WHERE hash=" +
                         blob(replacement) + ") WHERE hash=" + blob(first));
            rejects("missing, wrong-ordinal or wrong-domain record fails authentication", [&] {
                (void)index.ordered(lease, domain, 0);
            });
            rejects("ordered corruption latches the scratch workspace unavailable", [&] { index.require_usable(); });
        }
    }
    ChainMetadataIndex index;
    auto preparation = index.prepare();
    index.begin();
    const auto root = index.insert_ordered({}, OrderedMetadata::active, 1, value);
    index.commit();
    index.begin();
    rejects("reorganization must remove the exact prior active binding", [&] {
        (void)index.erase_ordered(root, OrderedMetadata::active, 1, record(1).id);
    });
    rejects("failed authenticated removal requires reopen", [&] { index.require_usable(); });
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
            actual.ledger() == expected.ledger() && actual.same_arrivals(expected),
            "indexed chain agrees with independent in-memory chain");
    require(arrival_ids(actual) == arrival_ids(expected), "streamed arrival order matches independent replay");
    actual.visit_arrivals([&](const Hash& id) {
        const auto a = actual.entry(id), b = expected.entry(id);
        require(actual.contains(id) && encode_header(a.header) == encode_header(b.header) &&
                a.body_hash == b.body_hash && a.work == b.work && a.undo_items() == b.undo_items() &&
                a.undo_hash().has_value() && !a.has_resident_delta() && *actual.delta(id) == *expected.delta(id),
                "indexed record, work and on-demand undo match independent consensus replay");
        require(actual.is_active(id) == expected.is_active(id), "active membership is exact");
    });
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
        rejects("indexed arrival vector access is explicit", [&] { (void)node.chain().arrival_order(); }, "disk-backed");
        rejects("arrival count is the first invalid ordinal", [&] {
            (void)node.chain().arrival_id(node.chain().arrival_count());
        }, "outside");
        rejects("maximum arrival ordinal is rejected without reading scratch", [&] {
            (void)node.chain().arrival_id(std::numeric_limits<std::size_t>::max());
        }, "outside");
        rejects("height above the selected tip is rejected without reading scratch", [&] {
            (void)node.chain().active_id(node.chain().tip_header().height + 1);
        }, "outside");
        rejects("maximum height is rejected without reading scratch", [&] {
            (void)node.chain().active_id(std::numeric_limits<std::uint64_t>::max());
        }, "outside");
        const auto old = node.chain();
        const auto old_arrivals = arrival_ids(old);
        const auto old_entry = node.chain().entry(id(fixture.a2));
        const std::array side{fixture.b2, fixture.b3, fixture.b4};
        require(node.try_accept_losing_batch(side, now) == side.size(), "indexed metadata supports staged losing imports");
        for (const auto& block : side) expected.add(block, now);
        require(!old.contains(id(fixture.b2)) && node.chain().contains(id(fixture.b2)) &&
                arrival_ids(old) == old_arrivals && old.arrival_count() == old_arrivals.size(),
                "copied metadata root does not observe later losing imports");
        compare_chain(node.chain(), expected);
        require(node.accept_block(fixture.b5, now).tip_changed && expected.add(fixture.b5, now).tip_changed,
                "indexed metadata supports winning side-branch reorganization");
        compare_chain(node.chain(), expected);
        require(old.tip() == id(fixture.a4) && old.active_id(4) == id(fixture.a4) &&
                old.entry(id(fixture.a2)).body_hash == old_entry.body_hash &&
                !old.contains(id(fixture.b5)) && arrival_ids(old) == old_arrivals,
                "old entry, arrival and active roots survive reorganization");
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

void deep_reorganization(const std::filesystem::path& path) {
    constexpr std::size_t depth = 260;
    Hash owner{};
    owner.back() = 1;
    std::vector<Block> first, second;
    first.reserve(depth + 2);
    second.reserve(depth + 1);
    const auto genesis = genesis_block(params);
    for (std::size_t i = 0; i < depth + 2; ++i)
        first.push_back(candidate(i == 0 ? genesis.header : first.back().header, owner, i + 1000));
    for (std::size_t i = 0; i < depth + 1; ++i)
        second.push_back(candidate(i == 0 ? genesis.header : second.back().header, owner, i + 10000));
    Chain expected(params);
    RestartAnchor anchor;
    {
        Node seed(path, params, ChainstateMode::persistent_branches);
        for (const auto* branch : {&first, &second})
            for (std::size_t i = 0; i < depth; ++i) {
                seed.accept_block((*branch)[i], now);
                expected.add((*branch)[i], now);
            }
        anchor = seed.restart_anchor();
    }
    {
        auto node = indexed(path, anchor);
        const auto old = node.chain();
        compare_chain(old, expected);
        require(old.arrival_count() == depth * 2 && old.active_id(depth) == id(first[depth - 1]),
                "private reconstruction streams multiple arrival and active write batches");
        require(node.accept_block(second[depth], now).tip_changed && expected.add(second[depth], now).tip_changed,
                "deep fork changes all active bindings after genesis");
        compare_chain(node.chain(), expected);
        require(node.accept_block(first[depth], now).added && expected.add(first[depth], now).added,
                "reverse fork retains an equal-work losing block");
        require(node.accept_block(first[depth + 1], now).tip_changed && expected.add(first[depth + 1], now).tip_changed,
                "deep reverse fork changes the complete active suffix");
        compare_chain(node.chain(), expected);
        require(old.arrival_count() == depth * 2 && old.active_id(depth) == id(first[depth - 1]) &&
                !old.contains(id(first[depth])), "deep reorganizations preserve the copied snapshot");
        for (std::size_t i = 1; i <= depth; ++i)
            require(old.active_id(i) == id(first[i - 1]), "every copied active binding survives both reorgs");
        node.verify();
    }
    auto reopened = indexed(path, anchor);
    compare_chain(reopened.chain(), expected);
    reopened.verify();
}

void shorter_reorganization(const std::filesystem::path& path) {
    auto rules = params;
    rules.no_retarget = false;
    rules.retarget_interval = 2;
    rules.target_spacing = 10;
    Hash owner{};
    owner.back() = 2;
    Chain expected(rules);
    const auto dated = [&](const Hash& parent, std::uint64_t timestamp) {
        auto block = candidate(expected.header(parent), owner, timestamp);
        block.header.timestamp = timestamp;
        block.header.bits = required_bits(expected.validation_ancestry(parent), rules);
        block.header.nonce = 0;
        mine_header(block.header, rules);
        return block;
    };
    std::array<Hash, 4> slow{expected.genesis_id()};
    {
        Node seed(path, rules, ChainstateMode::persistent_branches);
        for (std::uint64_t height = 1; height <= 3; ++height) {
            const auto block = dated(slow[height - 1], rules.genesis_timestamp + height * 80);
            seed.accept_block(block, now);
            expected.add(block, now);
            slow[height] = id(block);
        }
    }
    {
        Node node(path, rules, ChainstateMode::indexed_metadata);
        const auto old = node.chain();
        const auto first = dated(slow.front(), rules.genesis_timestamp + 1);
        require(!node.accept_block(first, now).tip_changed && !expected.add(first, now).tip_changed,
                "shorter prefix leaves the active root unchanged");
        const auto second = dated(id(first), rules.genesis_timestamp + 2);
        require(node.accept_block(second, now).tip_changed && expected.add(second, now).tip_changed,
                "shorter higher-work branch replaces the selected height mappings");
        compare_chain(node.chain(), expected);
        rejects("height removed by shorter winner is outside the new snapshot", [&] {
            (void)node.chain().active_id(3);
        }, "outside");
        require(old.active_id(3) == slow[3] && node.chain().genesis_id() == slow[0],
                "shorter replacement preserves genesis and the old snapshot height");
        for (std::size_t height = 1; height < slow.size(); ++height)
            require(!node.chain().is_active(slow[height]), "shorter winner excludes every replaced block");
        node.verify();
    }
    Node reopened(path, rules, ChainstateMode::indexed_metadata);
    compare_chain(reopened.chain(), expected);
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

void ordered_write_failure(const std::filesystem::path& base, const Forks& fixture) {
    for (const auto tag : {"02", "03"}) {
        const auto path = base / tag;
        selected(path, fixture);
        {
            Capture capture;
            auto node = indexed(path);
            sql(capture.get(), "CREATE TEMP TRIGGER deny_ordered BEFORE INSERT ON metadata_nodes "
                "WHEN length(NEW.node)=57 AND substr(NEW.node,1,1)=X'" + std::string(tag) +
                "' BEGIN SELECT RAISE(ABORT,'ordered metadata write fault'); END");
            rejects("arrival or active preparation fails before main commit", [&] {
                node.accept_block(fixture.a5, now);
            }, "ordered metadata write fault");
            rejects("partial scratch preparation requires reopen", [&] { (void)node.chain(); });
            Database db(path);
            require(db.scalar("SELECT count(*) FROM blocks") == 4 &&
                    db.scalar("SELECT count(*) FROM branch_roots") == 4,
                    "ordered scratch failure preserves durable block and branch history");
        }
        auto node = indexed(path);
        require(node.chain().arrival_count() == 4 && node.chain().active_id(4) == id(fixture.a4) &&
                node.accept_block(fixture.a5, now).tip_changed,
                "reopen rebuilds the exact prefix before retrying the failed winner");
        node.verify();
    }
}

void main_commit_failure(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    {
        ConnectionCapture capture;
        auto node = indexed(path);
        const auto old = node.chain();
        const auto old_arrivals = arrival_ids(old);
        CommitHook fault(capture.get(), true);
        rejects("main commit fails after scratch preparation", [&] { node.accept_block(fixture.b2, now); });
        fault.stop();
        require(fault.calls == 1, "main database commit was attempted");
        require(old.tip() == id(fixture.a4) && !old.contains(id(fixture.b2)) &&
                arrival_ids(old) == old_arrivals && old.active_id(4) == id(fixture.a4),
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

void live_ordered_corruption(const std::filesystem::path& base, const Forks& fixture) {
    for (const auto tag : {"02", "03"}) {
        for (const bool stream : {false, true}) {
            const auto path = base / (std::string(tag) + (stream ? "-stream" : "-lookup"));
            selected(path, fixture);
            {
                Capture capture;
                auto node = indexed(path);
                sql(capture.get(), "DELETE FROM metadata_nodes WHERE length(node)=57 AND substr(node,1,1)=X'" +
                    std::string(tag) + "' AND substr(node,10,48)=" + blob(id(fixture.a2)));
                rejects("missing committed ordered record fails closed", [&] {
                    if (std::string_view(tag) == "03") (void)node.chain().active_id(2);
                    else if (stream) node.chain().visit_arrivals([](const Hash&) {});
                    else (void)node.chain().arrival_id(1);
                });
                rejects("ordered corruption invalidates node access", [&] { (void)node.chain(); });
                Database db(path);
                require(db.scalar("SELECT count(*) FROM blocks") == 4,
                        "ordered scratch corruption leaves durable history intact");
            }
            auto node = indexed(path);
            require(node.chain().arrival_id(1) == id(fixture.a2) && node.chain().active_id(2) == id(fixture.a2),
                    "reopen reconstructs ordered bindings from checked history");
            node.verify();
        }
    }
}

class PublicationGuard {
public:
    PublicationGuard(sqlite3* main, sqlite3* metadata) : main_(main), metadata_(metadata) {
        sqlite3_wal_hook(main_, committed, this);
    }
    ~PublicationGuard() { stop(); }
    void stop() noexcept {
        if (main_) {
            sqlite3_wal_hook(main_, nullptr, nullptr);
            sqlite3_wal_autocheckpoint(main_, 1000);
            sqlite3_set_authorizer(metadata_, nullptr, nullptr);
            main_ = nullptr;
        }
    }
    std::size_t calls = 0, reads = 0;
    int status = SQLITE_OK;
private:
    static int read(void* context, int action, const char* table, const char*, const char*, const char*) noexcept {
        if (action == SQLITE_READ && table && std::string_view(table) == "metadata_nodes") {
            ++static_cast<PublicationGuard*>(context)->reads;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    static int committed(void* context, sqlite3*, const char*, int) noexcept {
        auto& self = *static_cast<PublicationGuard*>(context);
        ++self.calls;
        self.status = sqlite3_set_authorizer(self.metadata_, read, &self);
        allocation_fault::enabled = true;
        allocation_fault::remaining = 0;
        return self.status;
    }
    sqlite3* main_;
    sqlite3* metadata_;
};

void allocation_after_ack(const std::filesystem::path& path, const Forks& fixture) {
    selected(path, fixture);
    Capture metadata;
    ConnectionCapture capture;
    StoredChain stored(path, ChainstateMode::indexed_metadata);
    const auto old = stored.chain;
    const std::array side{fixture.b2, fixture.b3, fixture.b4};
    {
        PublicationGuard hook(capture.get(), metadata.get());
        std::size_t count = 0;
        {
            allocation_fault::Scope scope;
            count = stored.storage.accept_losing_batch(stored.chain, side, now);
        }
        hook.stop();
        require(hook.calls == 1 && hook.status == SQLITE_OK && hook.reads == 0 && count == side.size(),
                "indexed batch publishes without allocation or metadata reads after commit");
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
        PublicationGuard hook(capture.get(), metadata.get());
        ChainChange change;
        {
            allocation_fault::Scope scope;
            change = stored.add(fixture.b5);
        }
        hook.stop();
        require(hook.calls == 1 && hook.status == SQLITE_OK && hook.reads == 0 && change.tip_changed,
                "indexed winner publishes without allocation or metadata reads after commit");
    }
    require_closed(capture.get());
    require(!old.contains(id(fixture.b2)) && old.arrival_count() == 4 && old.active_id(4) == id(fixture.a4) &&
            stored.chain.tip() == id(fixture.b5) &&
            stored.chain.ledger() == fixture.states.at(id(fixture.b5)),
            "publication retains old metadata snapshot and exact winning ledger");
    stored.add(fixture.a5);
    {
        PublicationGuard hook(capture.get(), metadata.get());
        ChainChange change;
        {
            allocation_fault::Scope scope;
            change = stored.add(fixture.a6);
        }
        hook.stop();
        require(hook.calls == 1 && hook.status == SQLITE_OK && hook.reads == 0 && change.tip_changed,
                "reverse indexed reorganization publishes without allocation or metadata reads after commit");
    }
    require_closed(capture.get());
    require(stored.chain.active_id(6) == id(fixture.a6) && old.active_id(4) == id(fixture.a4),
            "reverse publication changes the live active root and retains the old root");
}
} // namespace

int main() {
    try {
        require_crypto();
        bounded_history();
        path_views();
        path_corruption();
        corruption();
        ordered_corruption();
        TemporaryDirectory temp;
        const Forks fixture(KeyPair::generate(), KeyPair::generate());
        fork_and_restart(temp.path / "fork", fixture);
        deep_reorganization(temp.path / "deep");
        shorter_reorganization(temp.path / "shorter");
        scratch_failure(temp.path / "scratch-failure", fixture);
        ordered_write_failure(temp.path / "ordered-write-failure", fixture);
        main_commit_failure(temp.path / "main-failure", fixture);
        live_corruption(temp.path / "live-corruption", fixture);
        live_ordered_corruption(temp.path / "ordered-corruption", fixture);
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
