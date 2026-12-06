// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "restart_metadata_shadow_access.hpp"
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
using detail::MetadataShadowBinding;
using detail::MetadataShadowLimits;
using detail::MetadataShadowSession;
using detail::RestartCacheDescriptorBytes;
using Shadow = detail::RestartMetadataShadow;
constexpr MetadataShadowLimits allowance{100'000, 16 * 1024 * 1024};

// Captured handles observe the actual store and inject reached SQLite failures.
// All authority and publication assertions still use the owning Node.
class Capture {
public:
    using Authorize = int (*)(void*, sqlite3*, int, const char*, const char*) noexcept;
    using Trace = void (*)(void*, sqlite3*, sqlite3_stmt*) noexcept;
    struct Entry { Capture* owner = nullptr; sqlite3* db = nullptr; std::size_t ordinal = 0; };

    Capture() {
        require(!active_, "one connection observer owns this fixture");
        active_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened)) != SQLITE_OK) {
            active_ = nullptr;
            throw Error("cannot observe shadow integration connections");
        }
    }
    ~Capture() {
        clear();
        for (auto& entry : entries_) if (entry.db) {
            sqlite3_commit_hook(entry.db, nullptr, nullptr);
            sqlite3_set_authorizer(entry.db, nullptr, nullptr);
            sqlite3_trace_v2(entry.db, 0, nullptr, nullptr);
        }
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened));
        active_ = nullptr;
    }
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;

    sqlite3* table(const char* name) const {
        sqlite3* found = nullptr;
        std::size_t newest = 0;
        for (const auto& entry : entries_) {
            if (!entry.db) continue;
            sqlite3_stmt* statement = nullptr;
            const auto prepared = sqlite3_prepare_v2(entry.db,
                "SELECT 1 FROM sqlite_schema WHERE name=?1", -1, &statement, nullptr);
            int stepped = SQLITE_ERROR;
            if (prepared == SQLITE_OK && sqlite3_bind_text(statement, 1, name, -1, SQLITE_STATIC) == SQLITE_OK)
                stepped = sqlite3_step(statement);
            sqlite3_finalize(statement);
            if (prepared != SQLITE_OK || (stepped != SQLITE_ROW && stepped != SQLITE_DONE))
                throw Error("cannot inspect captured shadow integration connection");
            if (stepped == SQLITE_ROW && entry.ordinal > newest) {
                found = entry.db;
                newest = entry.ordinal;
            }
        }
        return found;
    }
    std::size_t live() const noexcept {
        return static_cast<std::size_t>(std::count_if(entries_.begin(), entries_.end(),
            [](const Entry& entry) { return entry.db != nullptr; }));
    }
    std::pair<std::size_t, std::size_t> sql() const noexcept { return {authorizations, statements}; }

    void hook(Authorize authorize, Trace trace, void* context) {
        authorization_ = authorize;
        statement_ = trace;
        context_ = context;
        // Reinstalling the authorizer also invalidates existing prepared queries.
        // A read denial must reach their next step, not only a future prepare.
        for (auto& entry : entries_) if (entry.db)
            require(sqlite3_set_authorizer(entry.db, authorized, &entry) == SQLITE_OK,
                    "install a reached SQL fault on existing statements");
    }
    void clear() noexcept {
        authorization_ = nullptr;
        statement_ = nullptr;
        context_ = nullptr;
        for (auto& entry : entries_) if (entry.db)
            sqlite3_set_authorizer(entry.db, authorized, &entry);
    }
    std::size_t authorizations = 0, statements = 0;
private:
    static int opened(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
        if (!active_) return SQLITE_ERROR;
        auto found = std::find_if(active_->entries_.begin(), active_->entries_.end(),
            [](const Entry& entry) { return !entry.db; });
        if (found == active_->entries_.end()) return SQLITE_ERROR;
        auto& entry = *found;
        entry.owner = active_;
        entry.ordinal = ++active_->opened_;
        const auto traced = sqlite3_trace_v2(db, SQLITE_TRACE_CLOSE | SQLITE_TRACE_STMT, traced_event, &entry);
        if (traced != SQLITE_OK) return traced;
        entry.db = db;
        return sqlite3_set_authorizer(db, authorized, &entry);
    }
    static int authorized(void* context, int action, const char* first,
                          const char* second, const char*, const char*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        auto& self = *entry.owner;
        ++self.authorizations;
        return self.authorization_ ? self.authorization_(self.context_, entry.db, action, first, second) : SQLITE_OK;
    }
    static int traced_event(unsigned event, void* context, void* statement, void*) noexcept {
        auto& entry = *static_cast<Entry*>(context);
        auto& self = *entry.owner;
        if (event == SQLITE_TRACE_CLOSE) entry.db = nullptr;
        else if (event == SQLITE_TRACE_STMT) {
            ++self.statements;
            if (self.statement_) self.statement_(self.context_, entry.db, static_cast<sqlite3_stmt*>(statement));
        }
        return 0;
    }
    inline static Capture* active_ = nullptr;
    std::array<Entry, 48> entries_{};
    std::size_t opened_ = 0;
    Authorize authorization_ = nullptr;
    Trace statement_ = nullptr;
    void* context_ = nullptr;
};

class Hook {
public:
    Hook(Capture& capture, Capture::Authorize authorize, Capture::Trace trace, void* context)
        : capture_(capture) { capture_.hook(authorize, trace, context); }
    ~Hook() { capture_.clear(); }
private:
    Capture& capture_;
};

struct Handles {
    sqlite3* primary = nullptr;
    sqlite3* metadata = nullptr;
    sqlite3* roots = nullptr;
    sqlite3* owner = nullptr;
    explicit Handles(const Capture& capture)
        : primary(capture.table("blocks")), metadata(capture.table("metadata_nodes")),
          roots(capture.table("verified")), owner(capture.table("owner_nodes")) {
        require(primary && metadata && roots, "observe the primary and both live metadata authorities");
    }
};

using Rows = std::vector<std::vector<std::string>>;
Rows rows(sqlite3* db, const char* sql) {
    sqlite3_stmt* statement = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK)
        throw Error("cannot prepare logical-row observation");
    struct Finalize { void operator()(sqlite3_stmt* value) const noexcept { sqlite3_finalize(value); } };
    const std::unique_ptr<sqlite3_stmt, Finalize> owned(statement);
    Rows result;
    for (;;) {
        const auto status = sqlite3_step(statement);
        if (status == SQLITE_DONE) break;
        if (status != SQLITE_ROW) throw Error("logical-row observation failed");
        std::vector<std::string> row;
        for (int column = 0; column < sqlite3_column_count(statement); ++column) {
            auto field = std::to_string(sqlite3_column_type(statement, column)) + ":";
            const auto* bytes = static_cast<const char*>(sqlite3_column_blob(statement, column));
            const auto size = sqlite3_column_bytes(statement, column);
            if (size < 0 || (size != 0 && !bytes)) throw Error("logical-row observation has an invalid field");
            if (size != 0) field.append(bytes, static_cast<std::size_t>(size));
            row.push_back(std::move(field));
        }
        result.push_back(std::move(row));
    }
    return result;
}
std::vector<Rows> primary_rows(sqlite3* db) {
    std::vector<Rows> result;
    for (const auto* sql : {
            "SELECT * FROM sqlite_schema ORDER BY type,name",
            "SELECT * FROM metadata ORDER BY key",
            "SELECT * FROM blocks ORDER BY arrival",
            "SELECT * FROM coins ORDER BY outpoint",
            "SELECT * FROM transaction_ids ORDER BY id",
            "SELECT * FROM branch_roots ORDER BY block_id",
            "SELECT * FROM branch_nodes ORDER BY hash"})
        result.push_back(rows(db, sql));
    return result;
}

void activate(const std::filesystem::path& path, const ConsensusParams& rules = params) {
    Node initial(path, rules, ChainstateMode::persistent_branches);
}
void seed(const std::filesystem::path& path, const Forks& fixture, std::size_t blocks) {
    Node initial(path, params, ChainstateMode::persistent_branches);
    const auto order = fixture.order();
    for (std::size_t index = 0; index < blocks; ++index) initial.accept_block(*order[index], now);
}
Node indexed(const std::filesystem::path& path, bool disk, const ConsensusParams& rules = params,
             std::optional<RestartAnchor> anchor = {}) {
    return Node(path, rules, ChainstateMode::indexed_metadata, {}, unix_time, anchor, disk);
}
VerifiedMetadataRestart restart_input(const std::filesystem::path& file,
    const RestartCacheDescriptorBytes& descriptor, const Hash& digest) {
    return {file, Bytes(descriptor.begin(), descriptor.end()), digest,
            allowance.max_nodes, allowance.max_file_bytes};
}
Node reuse(const std::filesystem::path& path, const VerifiedMetadataRestart& input,
           const ConsensusParams& rules = params) {
    return Node(path, rules, ChainstateMode::indexed_metadata, {}, unix_time, {}, true,
                OmittedBodyPolicy::require_all, input);
}
struct ImportTrace {
    sqlite3* metadata = nullptr;
    std::size_t indexes = 0, inserts = 0, removals = 0, spools = 0, commits = 0;
    static void trace(void* context, sqlite3* db, sqlite3_stmt* statement) noexcept {
        auto& self = *static_cast<ImportTrace*>(context);
        const auto* raw = sqlite3_sql(statement);
        const auto sql = raw ? std::string_view(raw) : std::string_view{};
        if (sql.starts_with("CREATE TABLE metadata_nodes(")) {
            ++self.indexes;
            self.metadata = db;
        }
        if (sql.starts_with("INSERT INTO metadata_nodes ")) ++self.inserts;
        if (sql.starts_with("DELETE FROM metadata_nodes ")) ++self.removals;
        if (sql.starts_with("CREATE TABLE metadata_shadow_nodes(")) ++self.spools;
        if (db == self.metadata && sql == "COMMIT") ++self.commits;
    }
};

void metadata_is(const Chain& actual, const Chain& expected) {
    require(actual.tip() == expected.tip() && actual.work() == expected.work() &&
            actual.genesis_id() == expected.genesis_id() && actual.selected_counts() == expected.selected_counts() &&
            actual.tip_header().height == expected.tip_header().height && actual.same_arrivals(expected),
            "complete public generation identity remains exact");
    const auto entry_is = [&](const Hash& id) {
        const auto left = actual.entry(id), right = expected.entry(id);
        require(encode_header(left.header) == encode_header(right.header) && left.body_hash == right.body_hash &&
                left.work == right.work && actual.is_active(id) == expected.is_active(id),
                "every retained header, body commitment, work and active membership remains exact");
        if (left.undo_hash() && right.undo_hash())
            require(left.undo_hash() == right.undo_hash() && left.undo_items() == right.undo_items(),
                    "persistent undo commitments and item counts remain exact");
    };
    entry_is(expected.genesis_id());
    expected.visit_arrivals(entry_is);
    for (std::size_t ordinal = 0; ordinal < expected.arrival_count(); ++ordinal)
        require(actual.arrival_id(ordinal) == expected.arrival_id(ordinal), "every accepted arrival ordinal remains exact");
    for (std::uint64_t height = 0; height <= expected.tip_header().height; ++height)
        require(actual.active_id(height) == expected.active_id(height), "every active-height binding remains exact");
    require(!actual.contains(Hash{}), "metadata absence remains authenticated");
}
Ledger selected_ledger(const Node& node) {
    Ledger ledger;
    const auto counts = node.visit_selected_state([&](const OutPoint& point, const Coin& coin) {
        require(ledger.coins.emplace(point, coin).second, "selected traversal emits each coin once");
    }, [&](const Hash& id) {
        require(ledger.transaction_ids.insert(id).second, "selected traversal emits each history identifier once");
    });
    require(counts == node.chain().selected_counts() &&
            counts == SelectedStateCounts{ledger.coins.size(), ledger.transaction_ids.size()},
            "selected traversal agrees with both published counts");
    return ledger;
}
void owner_ranges(const Node& node, const Ledger& ledger) {
    Hash absent{};
    absent.back() = 1;
    std::set<Hash> distinct{absent};
    std::map<WatchUtxoKey, Coin> expected;
    for (const auto& [point, coin] : ledger.coins) {
        distinct.insert(coin.output.owner);
        expected.emplace(WatchUtxoKey{coin.output.owner, point}, coin);
    }
    const std::vector<Hash> values(distinct.begin(), distinct.end());
    const WatchOwners owners(values);
    auto next = expected.begin();
    std::optional<WatchUtxoCursor> cursor;
    std::size_t pages = 0;
    do {
        const auto page = node.watch_utxos(owners, 2, cursor);
        require(page.tip == node.chain().tip() && page.owner_set == owners.commitment(),
                "owner pages remain bound to the selected chain and owner set");
        for (const auto& entry : page.entries) {
            require(next != expected.end() && entry.key == next->first &&
                    entry.amount == next->second.output.amount && entry.height == next->second.height &&
                    entry.coinbase == next->second.coinbase,
                    "owner pages preserve complete values, order and absence");
            ++next;
        }
        cursor = page.cursor;
        require(++pages <= expected.size() + 1, "owner pagination makes bounded progress");
    } while (cursor);
    require(next == expected.end(), "owner pages exhaust the independent selected range");
}
void node_is(const Node& node, const Chain& expected) {
    metadata_is(node.chain(), expected);
    const auto ledger = selected_ledger(node);
    require(ledger == expected.ledger(), "normal node state agrees with the independent resident oracle");
    owner_ranges(node, ledger);
}
MetadataShadowBinding binding_of(const Node& node) {
    MetadataShadowBinding result;
    unsigned calls = 0;
    Shadow::with_snapshot(node, node.chain(), [&](const auto& binding, const MetadataShadowSession& source) {
        ++calls;
        result = binding;
        const auto& snapshot = source.snapshot();
        require(snapshot.entries == binding.entries && snapshot.arrivals == binding.arrival_root &&
                snapshot.active == binding.active && snapshot.arrival_count == binding.arrivals &&
                snapshot.active_height == binding.height && source.genesis() == binding.genesis,
                "capture and exclusive source describe the same complete metadata generation");
    });
    require(calls == 1, "the owning bridge supplies one synchronous captured generation");
    return result;
}

struct LiveState {
    Chain copy;
    Ledger ledger;
    MetadataShadowBinding binding;
    std::vector<Rows> primary;
    Rows metadata, roots, owner;
    sqlite3_int64 primary_changes = 0, metadata_changes = 0, root_changes = 0, owner_changes = 0;
    std::size_t connections = 0;

    LiveState(const Node& node, const Capture& capture, const Handles& handles)
        : copy(node.chain()), ledger(selected_ledger(node)), binding(binding_of(node)),
          primary(primary_rows(handles.primary)), metadata(rows(handles.metadata, "SELECT * FROM metadata_nodes ORDER BY hash")),
          roots(rows(handles.roots, "SELECT * FROM verified ORDER BY id")),
          owner(handles.owner ? rows(handles.owner, "SELECT * FROM owner_nodes ORDER BY hash") : Rows{}),
          primary_changes(sqlite3_total_changes64(handles.primary)),
          metadata_changes(sqlite3_total_changes64(handles.metadata)), root_changes(sqlite3_total_changes64(handles.roots)),
          owner_changes(handles.owner ? sqlite3_total_changes64(handles.owner) : 0), connections(capture.live()) {}

    void unchanged(const Node& node, const Capture& capture, const Handles& handles) const {
        metadata_is(node.chain(), copy);
        require(selected_ledger(node) == ledger && binding_of(node) == binding,
                "shadow attempt preserves exact selected state and every published binding");
        owner_ranges(node, ledger);
        require(primary_rows(handles.primary) == primary &&
                rows(handles.metadata, "SELECT * FROM metadata_nodes ORDER BY hash") == metadata &&
                rows(handles.roots, "SELECT * FROM verified ORDER BY id") == roots &&
                (!handles.owner || rows(handles.owner, "SELECT * FROM owner_nodes ORDER BY hash") == owner),
                "shadow attempt preserves every primary row and live private node");
        require(sqlite3_total_changes64(handles.primary) == primary_changes &&
                sqlite3_total_changes64(handles.metadata) == metadata_changes &&
                sqlite3_total_changes64(handles.roots) == root_changes &&
                (!handles.owner || sqlite3_total_changes64(handles.owner) == owner_changes),
                "shadow operations perform no live database mutation");
        require(capture.live() == connections, "every isolated shadow connection closes before return");
        require_closed(handles.primary);
    }
};

template<class Action>
void refuses_without_sql(Capture& capture, std::string_view label, Action action) {
    const auto before = capture.sql();
    rejects(label, action);
    require(capture.sql() == before, "guard refusal precedes SQL preparation or execution");
}

void export_reopen(const std::filesystem::path& path, const std::filesystem::path& artifacts,
                   const Forks& fixture, bool disk) {
    activate(path);
    Chain expected(params);
    std::size_t accepted = 0;
    const auto order = fixture.order();
    for (const std::size_t target : {0U, 1U, 7U, 8U, 10U}) {
        const auto file = artifacts / (std::to_string(target) + ".shadow");
        MetadataShadowBinding exported;
        detail::MetadataShadowReport report;
        RestartCacheDescriptorBytes descriptor{};
        Hash retained{};
        {
            Capture capture;
            auto node = indexed(path, disk);
            const Chain old = node.chain();
            const Chain old_expected = expected;
            while (accepted < target) {
                node.accept_block(*order[accepted], now);
                expected.add(*order[accepted], now);
                require(expected.ledger() == fixture.states.at(expected.tip()),
                        "the signed fixture's manually specified ledger agrees at each selection");
                ++accepted;
            }
            node_is(node, expected);
            const Handles handles(capture);
            const LiveState before(node, capture, handles);
            if (disk) {
                const auto captured = Shadow::export_file_with_descriptor(node, file, allowance);
                descriptor = captured.descriptor;
                report = captured.metadata;
            } else report = Shadow::export_file(node, file, allowance);
            exported = binding_of(node);
            if (disk) {
                require(Shadow::capture_descriptor(node) == descriptor,
                        "combined export and independent descriptor capture agree");
                retained = detail::restart_cache_descriptor_digest(descriptor);
                const auto parsed = detail::verify_restart_cache_descriptor(descriptor, retained);
                require(parsed.metadata == exported && parsed.owner_coins == exported.coins &&
                        is_zero(parsed.owner_root) == (target == 0),
                        "descriptor binds the complete selected owner and metadata generation");
                require(Shadow::compare_file_with_descriptor(node, file, allowance, descriptor, retained) == report,
                        "externally supplied digest qualifies the complete shadow comparison");
            }
            before.unchanged(node, capture, handles);
            require(std::filesystem::file_size(file) == detail::METADATA_SHADOW_HEADER_BYTES + report.frame_bytes &&
                    report.nodes > 0, "export reports its complete file and reachable active tree");
            if (target == 0)
                require(exported.arrivals == 0 && exported.height == 0 && exported.coins == 0 &&
                        exported.transaction_ids == 0 && is_zero(exported.entries) && is_zero(exported.arrival_root) &&
                        is_zero(exported.selected_root) && !is_zero(exported.active) &&
                        report.nodes == 1 && report.frame_bytes == 109,
                        "genesis exports one active binding and no fabricated history or selected state");
            metadata_is(old, old_expected);
            (void)node.collect_private_indexes();
            metadata_is(old, old_expected);
            require(Shadow::compare_file(node, file, allowance) == report,
                    "collection preserves the exported current generation and copied leases");
            if (disk)
                require(Shadow::capture_descriptor(node) == descriptor,
                        "collection preserves the complete restart descriptor");
        }
        {
            Capture capture;
            auto node = indexed(path, disk);
            const auto startup = node.startup_storage_report();
            require(startup && startup->anchored_blocks == 0 && startup->block_records == target &&
                    startup->branch_roots_verified == target && startup->metadata_nodes_imported == 0,
                    "ordinary reopen fully verifies history and rebuilds metadata");
            node_is(node, expected);
            const Handles handles(capture);
            const LiveState before(node, capture, handles);
            require(binding_of(node) == exported && Shadow::compare_file(node, file, allowance) == report,
                    "fresh ordinary reconstruction exactly matches the independently retained shadow");
            if (disk)
                require(Shadow::capture_descriptor(node) == descriptor &&
                        Shadow::compare_file_with_descriptor(node, file, allowance, descriptor, retained) == report,
                        "ordinary reopen independently reconstructs the complete descriptor and artifact");
            before.unchanged(node, capture, handles);
            const auto again = artifacts / (std::to_string(target) + "-again.shadow");
            require(Shadow::export_file(node, again, allowance) == report &&
                    read_file(again, allowance.max_file_bytes) == read_file(file, allowance.max_file_bytes),
                    "rebuilding the same generation produces identical canonical shadow bytes");
        }
        if (disk) {
            Capture capture;
            ImportTrace trace;
            const auto input = restart_input(file, descriptor, retained);
            std::optional<Node> node;
            {
                Hook hook(capture, nullptr, ImportTrace::trace, &trace);
                node.emplace(path, params, ChainstateMode::indexed_metadata, MempoolLimits{}, unix_time,
                             std::nullopt, true, OmittedBodyPolicy::require_all, input);
            }
            const auto startup = node->startup_storage_report();
            require(startup && startup->anchored_blocks == 0 && startup->block_records == target &&
                    startup->branch_roots_verified == target && startup->metadata_nodes_imported == report.nodes,
                    "reused index startup still fully revalidates every accepted body and root");
            require(trace.indexes == 1 && trace.inserts == report.nodes && trace.removals == 0 && trace.spools == 0,
                    "one workspace imports each artifact node once without path-copy reconstruction or a comparison spool");
            node_is(*node, expected);
            require(Shadow::capture_descriptor(*node) == descriptor,
                    "reused live index exports the identical independently retained descriptor");
            const Chain copy = node->chain();
            (void)node->collect_private_indexes();
            metadata_is(copy, expected);
            node->verify();
            node_is(*node, expected);
        }
    }
}

void descriptor_codec(const RestartCacheDescriptorBytes& bytes) {
    const auto descriptor = detail::decode_restart_cache_descriptor(bytes);
    require(detail::encode_restart_cache_descriptor(descriptor) == bytes,
            "descriptor round trip has one canonical encoding");
    const Bytes prefix{'C','P','R','C','D','S','0','1',1,0,0,0,128,2,0,0,1,0,0,0,3,0,0,0,
                       0x52,0x50,0x55,0x43,1,0,0,0};
    require(std::ranges::equal(std::span(bytes).first(prefix.size()), prefix),
            "descriptor has literal version, length, rules, schema, network and hash-domain fields");
    const auto digest = tagged_hash("CupidCoin/restart-cache-descriptor/v1", bytes);
    require(detail::restart_cache_descriptor_digest(bytes) == digest, "descriptor digest uses its own fixed domain");
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        auto modified = bytes;
        modified[i] ^= 1;
        rejects("every descriptor byte is covered by the independent digest", [&] {
            (void)detail::verify_restart_cache_descriptor(modified, digest);
        });
    }
    for (const std::size_t offset : {8U,12U,16U,20U,24U,28U,464U,520U,576U,632U}) {
        auto modified = bytes;
        modified[offset] ^= 1;
        rejects("unknown versions and contradictory cardinalities reject even with a fresh digest", [&] {
            (void)detail::verify_restart_cache_descriptor(modified,
                tagged_hash("CupidCoin/restart-cache-descriptor/v1", modified));
        });
    }
    rejects("truncated descriptor rejects", [&] { (void)detail::decode_restart_cache_descriptor(std::span(bytes).first(bytes.size()-1)); });
    Bytes trailing(bytes.begin(), bytes.end());
    trailing.push_back(0);
    rejects("trailing descriptor bytes reject", [&] { (void)detail::decode_restart_cache_descriptor(trailing); });
    rejects("absent independently retained digest rejects", [&] {
        (void)detail::verify_restart_cache_descriptor(bytes, Hash{});
    });
    for (const std::size_t offset : {135U,407U,415U}) {
        auto modified = bytes;
        modified[offset] |= 0x80;
        rejects("counts outside primary SQLite range reject", [&] {
            (void)detail::decode_restart_cache_descriptor(modified);
        });
    }
}

void descriptor_generations(const std::filesystem::path& base, const Forks& fixture, const Hash& owner) {
    const auto left_path = base / "left", right_path = base / "right";
    seed(left_path, fixture, 4);
    seed(right_path, fixture, 4);
    const auto old_file = base / "old.shadow", new_file = base / "new.shadow";
    const auto alternate = candidate(fixture.funding.header, owner, 94);
    RestartCacheDescriptorBytes old{}, current{};
    Hash old_digest{}, current_digest{};
    {
        Capture capture;
        auto left = indexed(left_path, true);
        const Handles handles(capture);
        old = Shadow::capture_descriptor(left);
        old_digest = detail::restart_cache_descriptor_digest(old);
        descriptor_codec(old);
        (void)Shadow::export_file(left, old_file, allowance);
        require(!left.accept_block(fixture.b2, now).tip_changed, "descriptor fixture advances an unchanged-tip losing generation");
        current = Shadow::capture_descriptor(left);
        current_digest = detail::restart_cache_descriptor_digest(current);
        (void)Shadow::export_file(left, new_file, allowance);
        const auto earlier = detail::decode_restart_cache_descriptor(old);
        const auto latest = detail::decode_restart_cache_descriptor(current);
        require(earlier.metadata.tip == latest.metadata.tip && earlier.metadata.selected_root == latest.metadata.selected_root &&
                earlier.owner_root == latest.owner_root && earlier.metadata.arrivals + 1 == latest.metadata.arrivals &&
                earlier.root_map != latest.root_map && old_digest != current_digest,
                "root-map transcript and retained digest advance even for a losing arrival");
        // Independent SQL scan supplies literal transcript input; do not use the
        // implementation's RootMapCommitment helper to build the expectation.
        const Hash empty{};
        auto transcript = tagged_hash_parts("CupidCoin/restart-root-map/start/v1", {latest.metadata.genesis, empty});
        std::uint64_t seen = 0;
        {
            Query records(handles.primary, "SELECT b.arrival,b.id,r.root FROM blocks b JOIN branch_roots r "
                                           "ON b.id=r.block_id ORDER BY b.arrival");
            while (records.row()) {
                require(records.integer() == static_cast<sqlite3_int64>(seen + 1), "independent map scan is complete");
                Bytes position;
                append_integer(position, seen++, 8);
                const auto id = records.bytes(1), root = records.bytes(2);
                transcript = tagged_hash_parts("CupidCoin/restart-root-map/record/v1", {transcript, position, id, root});
            }
        }
        Bytes count;
        append_integer(count, seen, 8);
        require(seen == latest.metadata.arrivals &&
                latest.root_map == tagged_hash_parts("CupidCoin/restart-root-map/end/v1", {transcript, count}),
                "descriptor root-map transcript binds every independently enumerated primary pair");
        const LiveState before(left, capture, handles);
        refuses_without_sql(capture, "incorrect independently retained digest rejects before any live reads", [&] {
            (void)Shadow::compare_file_with_descriptor(left, new_file, allowance, current, old_digest);
        });
        rejects("stale descriptor cannot qualify current shadow", [&] {
            (void)Shadow::compare_file_with_descriptor(left, new_file, allowance, old, old_digest);
        }, "verified generation");
        rejects("current descriptor cannot qualify stale metadata artifact", [&] {
            (void)Shadow::compare_file_with_descriptor(left, old_file, allowance, current, current_digest);
        }, "captured binding");
        for (const std::size_t offset : {32U,80U,136U,184U,232U,288U,352U,416U,472U,528U,584U}) {
            auto replacement = current;
            replacement[offset] ^= 1;
            const auto digest = detail::restart_cache_descriptor_digest(replacement);
            rejects("a structurally valid rehashed descriptor still needs exact generation agreement", [&] {
                (void)Shadow::compare_file_with_descriptor(left, new_file, allowance, replacement, digest);
            }, "verified generation");
        }
        before.unchanged(left, capture, handles);
    }
    {
        auto right = indexed(right_path, true);
        require(Shadow::compare_file_with_descriptor(right, old_file, allowance, old, old_digest).nodes > 0,
                "an independently retained older descriptor matches its actual older fully verified generation");
        rejects("rolled back primary and cache cannot satisfy a newer retained descriptor", [&] {
            (void)Shadow::compare_file_with_descriptor(right, old_file, allowance, current, current_digest);
        }, "verified generation");
    }
    rejects("newer retained descriptor cannot authorize older primary startup", [&] {
        (void)reuse(right_path, restart_input(old_file, current, current_digest));
    }, "exact primary generation");
    {
        auto right = reuse(right_path, restart_input(old_file, old, old_digest));
        const Chain copy = right.chain();
        require(!right.accept_block(alternate, now).tip_changed, "equal-count competing descriptor fixture loses");
        require(copy.arrival_count() == 4 && right.chain().arrival_count() == 5,
                "live losing import extends the reused index while preserving the copied generation");
        rejects("equal count and same tip cannot substitute a different arrival history", [&] {
            (void)Shadow::compare_file_with_descriptor(right, new_file, allowance, current, current_digest);
        }, "verified generation");
    }
    rejects("reused startup rejects same-tip equal-count conflicting arrival history", [&] {
        (void)reuse(right_path, restart_input(new_file, current, current_digest));
    }, "arrival differs");
    rejects("reused startup rejects an intact newer suffix after the retained generation", [&] {
        (void)reuse(left_path, restart_input(old_file, old, old_digest));
    }, "exact primary generation");
    {
        auto left = indexed(left_path, true);
        require(Shadow::compare_file_with_descriptor(left, new_file, allowance, current, current_digest).nodes > 0,
                "current independently retained descriptor survives complete reconstruction");
    }
    {
        auto left = reuse(left_path, restart_input(new_file, current, current_digest));
        const Chain copy = left.chain();
        left.accept_block(fixture.b3, now);
        left.accept_block(fixture.b4, now);
        require(left.accept_block(fixture.b5, now).tip_changed, "winning reorganization updates the reused index");
        require(copy.arrival_count() == 5 && copy.tip() == id(fixture.a4) &&
                left.chain().tip() == id(fixture.b5) && left.chain().arrival_count() == 8,
                "old and current live metadata leases remain exact across reused-index reorganization");
        left.verify();
        (void)left.collect_private_indexes();
        require(copy.active_id(4) == id(fixture.a4) && left.chain().active_id(4) == id(fixture.b4),
                "collection retains both imported and subsequently published metadata generations");
    }
    {
        auto resident = indexed(left_path, false);
        rejects("resident index has no owner-root descriptor", [&] { (void)Shadow::capture_descriptor(resident); }, "disk-selected");
    }
    {
        RestartAnchor anchor;
        { auto left = indexed(left_path, true); anchor = left.restart_anchor(); }
        auto anchored = indexed(left_path, true, params, anchor);
        rejects("anchored open cannot export descriptor authority", [&] { (void)Shadow::capture_descriptor(anchored); }, "unanchored");
    }
}

void descriptor_live_corruption(const std::filesystem::path& base, const Forks& fixture) {
    const auto path = base / "store";
    seed(path, fixture, 4);
    RestartCacheDescriptorBytes good{};
    {
        Capture capture;
        auto node = indexed(path, true);
        const Handles handles(capture);
        good = Shadow::capture_descriptor(node);
        const auto descriptor = detail::decode_restart_cache_descriptor(good);
        Database primary(handles.primary);
        const auto identity = " WHERE arrival=1";
        const auto old = primary.bytes(std::string("SELECT body_hash FROM blocks") + identity);
        auto replacement = old;
        replacement[0] ^= 1;
        primary.execute("UPDATE blocks SET body_hash=" + blob(replacement) + identity);
        rejects("primary arrival commitment differs inside the pinned snapshot", [&] {
            (void)Shadow::capture_descriptor(node);
        }, "primary arrivals");
        require_closed(handles.primary);
        primary.execute("UPDATE blocks SET body_hash=" + blob(old) + identity);
        require(Shadow::capture_descriptor(node) == good, "clean primary retry restores exact descriptor");
        const auto root_condition = " WHERE block_id=" + blob(id(fixture.funding));
        const auto old_root = primary.bytes("SELECT root FROM branch_roots" + root_condition);
        auto changed_root = old_root;
        changed_root[0] ^= 1;
        primary.execute("UPDATE branch_roots SET root=" + blob(changed_root) + root_condition);
        rejects("changed primary root binding cannot be exported under the process authority", [&] {
            (void)Shadow::capture_descriptor(node);
        }, "stored branch root");
        require_closed(handles.primary);
        primary.execute("UPDATE branch_roots SET root=" + blob(old_root) + root_condition);
        require(Shadow::capture_descriptor(node) == good, "restored primary root agrees with the independent authority");
        Database owner(handles.owner);
        owner.execute("DELETE FROM owner_nodes WHERE hash=" + blob(descriptor.owner_root));
        const auto primary_before = primary_rows(handles.primary);
        rejects("missing live owner dependency rejects descriptor capture", [&] {
            (void)Shadow::capture_descriptor(node);
        }, "owner node is missing");
        require(primary_rows(handles.primary) == primary_before, "failed owner dependency read does not modify primary");
        require_closed(handles.primary);
        rejects("failed owner authority requires reopening", [&] { (void)node.chain(); }, "reopen");
    }
    auto reopened = indexed(path, true);
    require(Shadow::capture_descriptor(reopened) == good, "normal reopen reconstructs damaged private owner workspace");
}

enum class ForgedMetadata { entry, arrival, active, losing_body };

// Construct a separately consistent artifact and digest without going through
// the owning Node export. Its tree shape and inventory are valid, but the
// candidate semantics need not agree with independently replayed history.
VerifiedMetadataRestart forged_metadata(const Node& node, const std::filesystem::path& path,
    detail::RestartCacheDescriptor descriptor, ForgedMetadata kind,
    std::optional<AnchoredIndexRecord> replacement = {}) {
    const auto& chain = node.chain();
    auto index = std::make_shared<detail::ChainMetadataIndex>();
    detail::MetadataSnapshot snapshot;
    snapshot.arrival_count = chain.arrival_count();
    snapshot.active_height = chain.tip_header().height;
    detail::MetadataLeasePtr lease;
    {
        auto preparation = index->prepare(true);
        index->begin();
        for (std::size_t ordinal = 0; ordinal < chain.arrival_count(); ++ordinal) {
            const auto id = chain.arrival_id(ordinal);
            const auto entry = chain.entry(id);
            AnchoredIndexRecord record{id, entry.header, entry.body_hash, entry.work,
                                       *entry.undo_hash(), entry.undo_items()};
            if (kind == ForgedMetadata::entry && ordinal == 0) ++record.undo_items;
            if (kind == ForgedMetadata::losing_body && ordinal + 1 == chain.arrival_count())
                record = *replacement;
            snapshot.entries = index->insert(snapshot.entries, record, true);
            auto ordered = record.id;
            if (kind == ForgedMetadata::arrival && ordinal < 2) ordered = chain.arrival_id(1 - ordinal);
            snapshot.arrivals = index->insert_ordered(snapshot.arrivals, detail::OrderedMetadata::arrival,
                static_cast<std::uint64_t>(ordinal), ordered, true);
        }
        for (std::uint64_t height = 0; height <= snapshot.active_height; ++height) {
            const auto id = kind == ForgedMetadata::active && height == 1 ? chain.genesis_id() : chain.active_id(height);
            snapshot.active = index->insert_ordered(snapshot.active, detail::OrderedMetadata::active, height, id, true);
        }
        index->commit();
        lease = index->pin(snapshot, chain.genesis_id());
        preparation.publish(lease);
    }
    descriptor.metadata.entries = snapshot.entries;
    descriptor.metadata.arrival_root = snapshot.arrivals;
    descriptor.metadata.active = snapshot.active;
    {
        auto source = detail::ChainMetadataIndex::shadow(index, lease);
        (void)detail::export_metadata_shadow(path, descriptor.metadata, source, allowance);
    }
    const auto bytes = detail::encode_restart_cache_descriptor(descriptor);
    return restart_input(path, bytes, detail::restart_cache_descriptor_digest(bytes));
}

void reuse_rejections(const std::filesystem::path& base, const Forks& fixture) {
    const auto path = base / "store", file = base / "valid.shadow";
    seed(path, fixture, 6); // selected a4, signed losing b3 is the last arrival
    VerifiedMetadataRestart valid, wrong_entry, wrong_arrival, wrong_active, wrong_signature;
    auto invalid_block = fixture.b3;
    invalid_block.transactions[1].inputs[0].signature.front() ^= 1;
    remine(invalid_block);
    const auto invalid_id = id(invalid_block);
    const auto bad_body = encode_block(invalid_block);
    const auto bad_hash = block_body_checksum(bad_body);
    const auto original_id = id(fixture.b3);
    Work losing_work{};
    Hash bad_undo_hash{};
    {
        auto node = indexed(path, true);
        const auto exported = Shadow::export_file_with_descriptor(node, file, allowance);
        const auto descriptor = detail::decode_restart_cache_descriptor(exported.descriptor);
        valid = restart_input(file, exported.descriptor, detail::restart_cache_descriptor_digest(exported.descriptor));
        wrong_entry = forged_metadata(node, base / "wrong-entry", descriptor, ForgedMetadata::entry);
        wrong_arrival = forged_metadata(node, base / "wrong-arrival", descriptor, ForgedMetadata::arrival);
        wrong_active = forged_metadata(node, base / "wrong-active", descriptor, ForgedMetadata::active);
        const auto old = node.chain().entry(original_id);
        losing_work = old.work;
        const auto delta = stored_delta(fixture.deltas.at(original_id));
        bad_undo_hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {invalid_id, losing_work, delta});
        require(invalid_id != original_id &&
                transaction_id(invalid_block.transactions[1]) == transaction_id(fixture.b3.transactions[1]),
                "invalid witness changes block commitment but preserves base transaction identifier and undo");
        wrong_signature = forged_metadata(node, base / "wrong-signature", descriptor, ForgedMetadata::losing_body,
            AnchoredIndexRecord{invalid_id, invalid_block.header, bad_hash, losing_work, bad_undo_hash, old.undo_items()});
    }
    rejects("fully authenticated imported entry must equal independent replay", [&] {
        (void)reuse(path, wrong_entry);
    }, "entry differs");
    rejects("fully authenticated imported arrival must equal independent replay", [&] {
        (void)reuse(path, wrong_arrival);
    }, "arrival differs");
    rejects("fully authenticated imported active binding must equal independent ancestry", [&] {
        (void)reuse(path, wrong_active);
    }, "active ancestry differs");
    auto wrong = valid;
    wrong.retained_digest.front() ^= 1;
    rejects("wrong independently retained digest rejects startup", [&] { (void)reuse(path, wrong); }, "retained digest");
    wrong = valid;
    wrong.artifact = base / "absent";
    rejects("missing supplied artifact rejects without fallback", [&] { (void)reuse(path, wrong); });
    wrong = valid;
    wrong.max_nodes = 1;
    rejects("explicit node allowance rejects oversized artifact", [&] { (void)reuse(path, wrong); }, "caller limits");
    wrong = valid;
    wrong.max_file_bytes = std::filesystem::file_size(file) - 1;
    rejects("complete file allowance rejects oversized artifact", [&] { (void)reuse(path, wrong); }, "file length");
    for (const std::size_t offset : {184U,584U}) {
        wrong = valid;
        wrong.descriptor[offset] ^= 1;
        wrong.retained_digest = detail::restart_cache_descriptor_digest(wrong.descriptor);
        rejects("matching forged digest cannot replace independently checked root bindings", [&] {
            (void)reuse(path, wrong);
        }, "independent replay");
    }
    auto bad = read_file(file, allowance.max_file_bytes);
    bad.pop_back();
    wrong = valid;
    wrong.artifact = base / "truncated";
    write_file_new(wrong.artifact, bad);
    rejects("truncated supplied artifact rejects startup", [&] { (void)reuse(path, wrong); });
    auto rules = params;
    ++rules.coinbase_maturity;
    rejects("other parameters cannot reuse this generation", [&] { (void)reuse(path, valid, rules); });
    rejects("cache reuse cannot silently enable disk-selected mode", [&] {
        (void)Node(path, params, ChainstateMode::indexed_metadata, {}, unix_time, {}, false,
                   OmittedBodyPolicy::require_all, valid);
    }, "unanchored disk-selected");
    {
        Database db(path);
        const auto original_body = db.bytes("SELECT body FROM blocks WHERE arrival=6");
        const auto original_hash = db.bytes("SELECT body_hash FROM blocks WHERE arrival=6");
        const auto original_undo = db.bytes("SELECT state_hash FROM blocks WHERE arrival=6");
        db.execute("UPDATE blocks SET id=" + blob(invalid_id) + ",body=" + blob(bad_body) +
                   ",body_hash=" + blob(bad_hash) + ",state_hash=" + blob(bad_undo_hash) + " WHERE arrival=6");
        db.execute("UPDATE branch_roots SET block_id=" + blob(invalid_id) + " WHERE block_id=" + blob(original_id));
        rejects("signed inactive block still receives independent signature verification", [&] {
            (void)reuse(path, wrong_signature);
        }, "signature");
        db.execute("UPDATE blocks SET id=" + blob(original_id) + ",body=" + blob(original_body) +
                   ",body_hash=" + blob(original_hash) + ",state_hash=" + blob(original_undo) + " WHERE arrival=6");
        db.execute("UPDATE branch_roots SET block_id=" + blob(original_id) + " WHERE block_id=" + blob(invalid_id));
        db.execute("UPDATE blocks SET arrival=1000 WHERE arrival=1");
        db.execute("UPDATE blocks SET arrival=1 WHERE arrival=2");
        db.execute("UPDATE blocks SET arrival=2 WHERE arrival=1000");
        rejects("future imported parent cannot supply unverified ancestry", [&] {
            (void)reuse(path, wrong_arrival);
        }, "parent root was not verified");
        db.execute("UPDATE blocks SET arrival=1000 WHERE arrival=2");
        db.execute("UPDATE blocks SET arrival=2 WHERE arrival=1");
        db.execute("UPDATE blocks SET arrival=1 WHERE arrival=1000");
        const auto& first = *fixture.states.at(id(fixture.a4)).coins.begin();
        auto changed = first.second;
        --changed.output.amount;
        db.put_coin(first.first, changed);
        rejects("consistent SQL checksum does not replace independent selected ledger comparison", [&] {
            (void)reuse(path, valid);
        }, "selected UTXO table differs");
        db.put_coin(first.first, first.second);
    }
    auto node = reuse(path, valid);
    node.verify();
    require(Shadow::capture_descriptor(node) == detail::encode_restart_cache_descriptor(
                detail::decode_restart_cache_descriptor(valid.descriptor)),
            "clean retry after failed startup recovers the original exact generation");
}

void reuse_partial_import_failure(const std::filesystem::path& base, const Hash& owner) {
    const auto path = base / "store", file = base / "large.shadow";
    {
        Node node(path, params, ChainstateMode::persistent_branches);
        for (std::uint64_t position = 1; position <= 64; ++position) {
            const auto block = candidate(node.chain().tip_header(), owner, position);
            node.accept_block(block, now);
        }
    }
    VerifiedMetadataRestart valid;
    std::uint64_t total_nodes = 0;
    {
        auto node = indexed(path, true);
        const auto exported = Shadow::export_file_with_descriptor(node, file, allowance);
        valid = restart_input(file, exported.descriptor, detail::restart_cache_descriptor_digest(exported.descriptor));
        total_nodes = exported.metadata.nodes;
    }
    require(total_nodes > detail::METADATA_INDEX_BUILD_BATCH, "large artifact reaches multiple committed private batches");
    auto bytes = read_file(file, allowance.max_file_bytes);
    bytes.back() ^= 1;
    auto invalid = valid;
    invalid.artifact = base / "late-corruption.shadow";
    write_file_new(invalid.artifact, bytes);
    {
        Capture capture;
        ImportTrace trace;
        {
            Hook hook(capture, nullptr, ImportTrace::trace, &trace);
            rejects("late corruption after committed private import batches rejects startup", [&] {
                (void)reuse(path, invalid);
            }, "content hash");
        }
        require(trace.inserts >= detail::METADATA_INDEX_BUILD_BATCH && trace.commits != 0 &&
                trace.indexes == 1 && trace.spools == 0 && capture.live() == 0,
                "failed import discards its partially committed private workspace and closes every connection");
    }
    auto node = reuse(path, valid);
    require(node.startup_storage_report()->metadata_nodes_imported == total_nodes &&
            node.startup_storage_report()->branch_roots_verified == 64,
            "retry imports the entire artifact and revalidates the complete primary history");
    node.verify();
}

void refusal_modes(const std::filesystem::path& base, bool disk) {
    const auto path = base / "store";
    activate(path);
    RestartAnchor empty;
    {
        Node node(path, params);
        empty = node.restart_anchor();
        require(empty.blocks == 0, "supplied-zero-anchor refusal has an actual zero-record anchor");
        const auto file = base / "nonindexed.shadow";
        rejects("nonindexed node cannot export shadow metadata", [&] { (void)Shadow::export_file(node, file, allowance); });
        require(!std::filesystem::exists(file), "nonindexed refusal precedes output creation");
    }
    {
        Capture capture;
        auto node = indexed(path, disk, params, empty);
        const auto file = base / "anchored-zero.shadow";
        refuses_without_sql(capture, "explicit zero-record anchor is still an anchored open", [&] {
            (void)Shadow::export_file(node, file, allowance);
        });
        require(!std::filesystem::exists(file), "zero-anchor refusal precedes output creation");
        require(node.chain().arrival_count() == 0, "refusing shadow does not poison the valid anchored node");
    }
    Hash owner{};
    owner.back() = 7;
    const auto block = candidate(genesis_block(params).header, owner, 70);
    {
        auto node = indexed(path, disk);
        node.accept_block(block, now);
        empty = node.restart_anchor();
    }
    {
        Capture capture;
        auto node = indexed(path, disk, params, empty);
        const auto file = base / "anchored-history.shadow";
        refuses_without_sql(capture, "nonempty anchored opens cannot export a shadow", [&] {
            (void)Shadow::export_file(node, file, allowance);
        });
        require(!std::filesystem::exists(file) && node.chain().arrival_count() == 1,
                "anchored refusal preserves both output absence and node usability");
    }
}

void generation_refusals(const std::filesystem::path& base, const Forks& fixture,
                         const Hash& alternate_owner, bool disk) {
    const auto left_path = base / "left", right_path = base / "right";
    seed(left_path, fixture, 4);
    seed(right_path, fixture, 4);
    const auto stale_file = base / "before-losing.shadow";
    const auto left_file = base / "left.shadow";
    const auto alternate = candidate(fixture.funding.header, alternate_owner, 94);
    {
        Capture capture;
        auto left = indexed(left_path, disk);
        const Handles handles(capture);
        const Chain stale = left.chain();
        const auto old = binding_of(left);
        (void)Shadow::export_file(left, stale_file, allowance);
        require(!left.accept_block(fixture.b2, now).tip_changed, "losing import preserves the selected tip");
        const auto current = binding_of(left);
        require(current.tip == old.tip && current.selected_root == old.selected_root &&
                current.arrivals == old.arrivals + 1 && current.anchor != old.anchor &&
                current.entries != old.entries && current.arrival_root != old.arrival_root,
                "same-tip import advances the complete generation binding");
        {
            const LiveState before(left, capture, handles);
            rejects("old same-tip artifact is not the current generation", [&] {
                (void)Shadow::compare_file(left, stale_file, allowance);
            });
            bool called = false;
            refuses_without_sql(capture, "superseded same-tip Chain cannot provide shadow authority", [&] {
                Shadow::with_snapshot(left, stale, [&](const auto&, const auto&) { called = true; });
            });
            require(!called, "superseded capture never invokes the consumer");
            before.unchanged(left, capture, handles);
            Chain prior(params);
            for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4}) prior.add(*block, now);
            metadata_is(stale, prior);
        }
        (void)Shadow::export_file(left, left_file, allowance);
        auto right = indexed(right_path, disk);
        require(!right.accept_block(alternate, now).tip_changed, "alternate accepted record is also losing");
        const auto other = binding_of(right);
        require(other.arrivals == current.arrivals && other.tip == current.tip &&
                other.selected_root == current.selected_root && other.anchor != current.anchor,
                "conflicting arrival sets can have equal counts and identical selected state");
        const Handles right_handles(capture);
        const LiveState right_before(right, capture, right_handles);
        rejects("equal-count conflicting arrival history rejects the artifact", [&] {
            (void)Shadow::compare_file(right, left_file, allowance);
        });
        right_before.unchanged(right, capture, right_handles);
        const LiveState left_before(left, capture, handles);
        bool called = false;
        refuses_without_sql(capture, "foreign metadata backend is not the owning source", [&] {
            Shadow::with_snapshot(left, right.chain(), [&](const auto&, const auto&) { called = true; });
        });
        require(!called, "foreign capture never invokes the consumer");
        left_before.unchanged(left, capture, handles);
        left.accept_block(fixture.b3, now);
        require(left.chain().contains(id(fixture.b3)), "normal acceptance continues after rejected shadow identities");
    }
    const auto empty_file = base / "empty.shadow";
    const auto empty_path = base / "empty";
    activate(empty_path);
    {
        auto node = indexed(empty_path, disk);
        (void)Shadow::export_file(node, empty_file, allowance);
    }
    for (const bool network : {false, true}) {
        auto rules = params;
        if (network) rules.network = PRIVATE_TEST_NETWORK;
        else ++rules.max_future_seconds;
        const auto path = base / (network ? "network" : "parameters");
        activate(path, rules);
        Capture capture;
        auto node = indexed(path, disk, rules);
        const Handles handles(capture);
        const LiveState before(node, capture, handles);
        rejects("foreign network or rule parameters cannot match an empty shadow", [&] {
            (void)Shadow::compare_file(node, empty_file, allowance);
        });
        before.unchanged(node, capture, handles);
    }
}

struct CallerFailure { const void* identity = nullptr; };

void session_reentry(const std::filesystem::path& base, const Forks& fixture, bool populated, bool disk) {
    const auto path = base / "store";
    seed(path, fixture, populated ? 1 : 0);
    Capture capture;
    auto node = indexed(path, disk);
    const Handles handles(capture);
    const LiveState before(node, capture, handles);
    Chain copy = node.chain();
    const auto& next = populated ? fixture.a2 : fixture.funding;
    const auto nested = base / "nested.shadow", inside = base / "inside.shadow";
    const auto binding = before.binding;
    const auto copied = copy;
    std::size_t visited = 0;
    Shadow::with_snapshot(node, copy, [&](const auto& captured, const MetadataShadowSession& source) {
        require(captured == binding, "session starts at the exact captured generation");
        refuses_without_sql(capture, "Node acceptance is excluded by the active shadow session", [&] {
            node.accept_block(next, now);
        });
        refuses_without_sql(capture, "private maintenance is excluded by the active shadow session", [&] {
            (void)node.collect_private_indexes();
        });
        refuses_without_sql(capture, "copied-chain preparation is excluded by the source reader", [&] {
            copy.add(next, now);
        });
        refuses_without_sql(capture, "ordinary empty/current metadata visits cannot bypass the session", [&] {
            copy.visit_arrivals([](const Hash&) {});
        });
        refuses_without_sql(capture, "nested shadow capture cannot reenter its owner", [&] {
            Shadow::with_snapshot(node, copy, [](const auto&, const auto&) {});
        });
        refuses_without_sql(capture, "nested shadow export refuses before output creation", [&] {
            (void)Shadow::export_file(node, nested, allowance);
        });
        require(!std::filesystem::exists(nested), "reentrant export creates no file");
        int marker = 0;
        bool caught = false;
        try {
            source.visit_nodes([&](const Hash&, std::span<const Byte>) { throw CallerFailure{&marker}; });
        } catch (const CallerFailure& error) { caught = error.identity == &marker; }
        require(caught, "a reached source consumer exception retains its type and identity");
        source.visit_ordered(detail::OrderedMetadata::active, [&](std::uint64_t ordinal, const Hash& id) {
            require(ordinal == visited && (ordinal != 0 || id == binding.genesis),
                    "the same session remains readable after caught refusal and early visitor exit");
            ++visited;
        });
        const auto report = detail::export_metadata_shadow(inside, captured, source, allowance);
        require(report.nodes > 0, "the held source still completes a real export");
    });
    require(visited == binding.height + 1, "session traverses the complete active range including empty genesis");
    before.unchanged(node, capture, handles);
    metadata_is(copy, copied);
    require(Shadow::compare_file(node, inside, allowance).nodes > 0,
            "real export within the guarded callback remains a valid isolated artifact");
    int marker = 0;
    bool caught = false;
    try {
        Shadow::with_snapshot(node, copy, [&](const auto&, const auto&) { throw CallerFailure{&marker}; });
    } catch (const CallerFailure& error) { caught = error.identity == &marker; }
    require(caught, "outer callback failure is preserved after primary read cleanup");
    before.unchanged(node, capture, handles);
    if (populated) {
        bool reached = false;
        copy.visit_arrivals([&](const Hash&) {
            if (reached) return;
            reached = true;
            refuses_without_sql(capture, "borrowed metadata reader cannot start shadow capture", [&] {
                (void)Shadow::export_file(node, nested, allowance);
            });
        });
        require(reached && !std::filesystem::exists(nested), "borrowed-reader refusal is reached before output");
    }
    node.accept_block(next, now);
    require(node.chain().contains(id(next)), "normal acceptance resumes after the shadow reader is released");
    metadata_is(copy, copied);
}

struct SqlFault {
    sqlite3* target = nullptr;
    const char* denied_read = nullptr;
    bool deny_end = false, deny_shadow_insert = false, veto_shadow_commit = false;
    std::size_t reads = 0, ends = 0, inserts = 0, commits = 0;
    sqlite3* hooked = nullptr;
    static int commit(void* context) noexcept {
        auto& self = *static_cast<SqlFault*>(context);
        ++self.commits;
        return 1;
    }
    static int authorize(void* context, sqlite3* db, int action, const char* first, const char*) noexcept {
        auto& self = *static_cast<SqlFault*>(context);
        const auto name = first ? std::string_view(first) : std::string_view{};
        if (db == self.target && self.deny_end && action == SQLITE_TRANSACTION &&
            (name == "ROLLBACK" || name == "COMMIT")) {
            ++self.ends;
            return SQLITE_DENY;
        }
        if (db == self.target && action == SQLITE_READ && self.denied_read && name == self.denied_read) {
            ++self.reads;
            return SQLITE_DENY;
        }
        if (action == SQLITE_INSERT && name == "metadata_shadow_nodes") {
            ++self.inserts;
            if (self.deny_shadow_insert) return SQLITE_DENY;
            if (self.veto_shadow_commit && !self.hooked) {
                self.hooked = db;
                sqlite3_commit_hook(db, commit, &self);
            }
        }
        return SQLITE_OK;
    }
};

void isolated_failures(const std::filesystem::path& base, const Forks& fixture, bool disk) {
    const auto path = base / "store", valid = base / "valid.shadow";
    seed(path, fixture, 1);
    Capture capture;
    auto node = indexed(path, disk);
    const Handles handles(capture);
    const auto report = Shadow::export_file(node, valid, allowance);
    const auto bytes = read_file(valid, allowance.max_file_bytes);
    const LiveState before(node, capture, handles);
    require(report.nodes > 0 && report.frame_bytes > 0, "populated export has nonempty reachable metadata");
    rejects("missing shadow input does not affect the already verified node", [&] {
        (void)Shadow::compare_file(node, base / "missing.shadow", allowance);
    });
    before.unchanged(node, capture, handles);
    for (unsigned kind = 0; kind < 3; ++kind) {
        auto bad = bytes;
        if (kind == 0) bad.front() ^= 1;
        else if (kind == 1) bad.pop_back();
        else bad.push_back(0);
        const auto file = base / ("malformed-" + std::to_string(kind));
        write_file_new(file, bad);
        rejects("malformed shadow rejects without changing live authority", [&] {
            (void)Shadow::compare_file(node, file, allowance);
        });
        before.unchanged(node, capture, handles);
    }
    rejects("existing output is never replaced", [&] { (void)Shadow::export_file(node, valid, allowance); });
    require(read_file(valid, allowance.max_file_bytes) == bytes, "exclusive export preserves prior artifact bytes");
    before.unchanged(node, capture, handles);
    const auto total = detail::METADATA_SHADOW_HEADER_BYTES + report.frame_bytes;
    require(Shadow::compare_file(node, valid, {report.nodes, total}) == report,
            "exact explicit node and complete-file budgets admit the artifact");
    for (const auto limits : {MetadataShadowLimits{0, total}, MetadataShadowLimits{report.nodes, 0},
                             MetadataShadowLimits{report.nodes - 1, total},
                             MetadataShadowLimits{report.nodes, total - 1}}) {
        rejects("shadow resource limits do not authorize partial comparison", [&] {
            (void)Shadow::compare_file(node, valid, limits);
        });
        before.unchanged(node, capture, handles);
    }
    const auto allocation_file = base / "allocation.shadow";
    bool allocation_failed = false;
    try {
        Shadow::with_snapshot(node, node.chain(), [&](const auto& binding, const MetadataShadowSession& source) {
            allocation_fault::Scope fail_next(0);
            (void)detail::export_metadata_shadow(allocation_file, binding, source, allowance);
        });
    } catch (const std::bad_alloc&) { allocation_failed = true; }
    require(allocation_failed, "isolated export reaches an actual denied C++ allocation after capture");
    before.unchanged(node, capture, handles);
    for (const bool commit : {false, true}) {
        SqlFault fault;
        fault.deny_shadow_insert = !commit;
        fault.veto_shadow_commit = commit;
        {
            Hook hook(capture, SqlFault::authorize, nullptr, &fault);
            rejects("reached isolated scratch failure rejects only comparison", [&] {
                (void)Shadow::compare_file(node, valid, allowance);
            });
        }
        require(fault.inserts > 0 && (!commit || fault.commits == 1),
                "isolated fault reaches the actual import insertion or commit");
        before.unchanged(node, capture, handles);
        require(Shadow::compare_file(node, valid, allowance) == report,
                "fresh isolated scratch immediately retries the identical artifact");
    }
    node.accept_block(fixture.a2, now);
    Chain expected(params);
    expected.add(fixture.funding, now);
    expected.add(fixture.a2, now);
    node_is(node, expected);
}

void primary_read_retry(const std::filesystem::path& base, const Forks& fixture, bool disk) {
    const auto path = base / "store", file = base / "retry.shadow";
    seed(path, fixture, 1);
    Capture capture;
    auto node = indexed(path, disk);
    const Handles handles(capture);
    const LiveState before(node, capture, handles);
    SqlFault fault;
    fault.target = handles.primary;
    fault.denied_read = "branch_roots";
    {
        Hook hook(capture, SqlFault::authorize, nullptr, &fault);
        rejects("transient primary capture read cannot produce an export", [&] {
            (void)Shadow::export_file(node, file, allowance);
        });
    }
    require(fault.reads > 0 && !std::filesystem::exists(file),
            "primary fault is reached before opening an output");
    before.unchanged(node, capture, handles);
    require(Shadow::export_file(node, file, allowance).nodes > 0,
            "verified rollback permits an immediate primary capture retry");
    node.accept_block(fixture.a2, now);
}

struct PageTrigger {
    sqlite3* primary = nullptr;
    std::size_t calls = 0;
    static void trace(void* context, sqlite3* db, sqlite3_stmt* statement) noexcept {
        auto& self = *static_cast<PageTrigger*>(context);
        const auto* raw = sqlite3_sql(statement);
        const auto sql = raw ? std::string_view(raw) : std::string_view{};
        if (db == self.primary && self.calls == 0 && sql == "SELECT count(*) FROM branch_roots") {
            ++self.calls;
            pager_injection.active = true;
        }
    }
};
void primary_pager_retry(const std::filesystem::path& base, const Forks& fixture, bool disk) {
    const auto path = base / "store", file = base / "pager.shadow";
    seed(path, fixture, 1);
    { Database database(path); database.checkpoint(); }
    FaultVfs vfs;
    Capture capture;
    auto node = indexed(path, disk);
    const Handles handles(capture);
    const LiveState before(node, capture, handles);
    Database primary(handles.primary);
    const auto root_page = primary.scalar("SELECT rootpage FROM sqlite_schema WHERE name='branch_roots'");
    const auto page_size = primary.scalar("PRAGMA page_size");
    require(root_page > 1 && page_size > 0, "pager fixture identifies a real primary branch-root page");
    require(sqlite3_db_release_memory(handles.primary) == SQLITE_OK, "release the primary page cache before its read fault");
    pager_injection = {PagerFault::read, false, false, (root_page - 1) * page_size};
    PageTrigger trigger{handles.primary};
    {
        DisablePagerFault disable;
        Hook hook(capture, nullptr, PageTrigger::trace, &trigger);
        rejects("actual primary xRead failure rejects shadow capture", [&] {
            (void)Shadow::export_file(node, file, allowance);
        });
    }
    require(trigger.calls == 1 && pager_injection.fired && !std::filesystem::exists(file),
            "the fault reaches the primary branch-root page during pinned capture");
    before.unchanged(node, capture, handles);
    require(Shadow::export_file(node, file, allowance).nodes > 0,
            "closed primary snapshot remains retryable after the reached pager error");
}

void metadata_read_failure(const std::filesystem::path& base, const Forks& fixture, bool disk) {
    const auto path = base / "store";
    seed(path, fixture, 1);
    Chain expected(params);
    expected.add(fixture.funding, now);
    {
        Capture capture;
        auto node = indexed(path, disk);
        const Handles handles(capture);
        const auto durable = primary_rows(handles.primary);
        const auto changes = sqlite3_total_changes64(handles.primary);
        SqlFault fault;
        fault.target = handles.metadata;
        fault.denied_read = "metadata_nodes";
        rejects("live authenticated metadata SQL failure is not an isolated-input rejection", [&] {
            Shadow::with_snapshot(node, node.chain(), [&](const auto&, const MetadataShadowSession& source) {
                Hook hook(capture, SqlFault::authorize, nullptr, &fault);
                source.visit_nodes([](const Hash&, std::span<const Byte>) {});
            });
        });
        require(fault.reads > 0, "live metadata failure reaches a source-node read while the session is held");
        require(primary_rows(handles.primary) == durable && sqlite3_total_changes64(handles.primary) == changes,
                "source failure never mutates durable history or selected state");
        require_closed(handles.primary);
        rejects("failed live metadata source requires reopen", [&] { (void)node.chain(); }, "reopen");
    }
    auto reopened = indexed(path, disk);
    node_is(reopened, expected);
    reopened.accept_block(fixture.a2, now);
    expected.add(fixture.a2, now);
    node_is(reopened, expected);
}

void primary_cleanup_failure(const std::filesystem::path& path, bool disk, bool caller_fails) {
    activate(path);
    {
        Capture capture;
        auto node = indexed(path, disk);
        const Handles handles(capture);
        const auto durable = primary_rows(handles.primary);
        SqlFault fault;
        fault.target = handles.primary;
        bool visited = false, caught = false;
        int marker = 0;
        {
            Hook hook(capture, SqlFault::authorize, nullptr, &fault);
            const auto call = [&] {
                Shadow::with_snapshot(node, node.chain(), [&](const auto&, const MetadataShadowSession& source) {
                    source.visit_ordered(detail::OrderedMetadata::active, [&](std::uint64_t ordinal, const Hash&) {
                        require(ordinal == 0, "cleanup fixture reaches its authenticated genesis binding");
                        visited = true;
                    });
                    fault.deny_end = true;
                    if (caller_fails) throw CallerFailure{&marker};
                });
            };
            if (caller_fails) {
                try { call(); } catch (const CallerFailure& error) { caught = error.identity == &marker; }
                require(caught, "cleanup failure preserves a pending callback exception");
            } else operational_rejection("successful comparison still requires primary read cleanup", call);
        }
        require(visited && fault.ends > 0 && sqlite3_get_autocommit(handles.primary) == 0 &&
                sqlite3_txn_state(handles.primary, "main") == SQLITE_TXN_READ,
                "denied cleanup leaves a reached unresolved primary read transaction");
        rejects("unresolved primary cleanup requires reopening", [&] { (void)node.chain(); }, "reopen");
        Database(handles.primary).execute("ROLLBACK");
        require_closed(handles.primary);
        require(primary_rows(handles.primary) == durable, "manual test cleanup confirms unchanged durable state");
        rejects("manual SQL cleanup does not clear the unavailable-store flag", [&] { (void)node.chain(); }, "reopen");
    }
    auto reopened = indexed(path, disk);
    Chain expected(params);
    node_is(reopened, expected);
}

void concurrent_writer(const std::filesystem::path& base, const Forks& fixture, bool disk) {
    const auto path = base / "store", file = base / "pinned.shadow";
    seed(path, fixture, 1);
    Capture capture;
    auto node = indexed(path, disk);
    const Handles handles(capture);
    Database writer(path);
    const LiveState before(node, capture, handles);
    Database primary(handles.primary);
    const auto sql = "SELECT root FROM branch_roots WHERE block_id=" + blob(id(fixture.funding));
    const auto original = writer.bytes(sql);
    std::size_t callbacks = 0;
    Shadow::with_snapshot(node, node.chain(), [&](const auto& binding, const MetadataShadowSession& source) {
        ++callbacks;
        require(sqlite3_get_autocommit(handles.primary) == 0 &&
                sqlite3_txn_state(handles.primary, "main") == SQLITE_TXN_READ,
                "capture has pinned a primary read before entering its consumer");
        writer.execute("BEGIN IMMEDIATE");
        writer.execute("UPDATE branch_roots SET root=zeroblob(48) WHERE block_id=" + blob(id(fixture.funding)));
        writer.execute("COMMIT");
        require(writer.bytes(sql) == Bytes(48, 0) && primary.bytes(sql) == original,
                "an independent committed WAL writer cannot change the active primary snapshot");
        (void)detail::export_metadata_shadow(file, binding, source, allowance);
        writer.execute("BEGIN IMMEDIATE");
        writer.execute("UPDATE branch_roots SET root=" + blob(original) + " WHERE block_id=" + blob(id(fixture.funding)));
        writer.execute("COMMIT");
        require(primary.bytes(sql) == original, "the same pinned reader stays on its original WAL end mark");
    });
    require(callbacks == 1, "concurrent-writer probe executes inside one owning snapshot");
    before.unchanged(node, capture, handles);
    require(Shadow::compare_file(node, file, allowance).nodes > 0, "pinned export compares after the writer restores its test mutation");
    writer.checkpoint();
    node.accept_block(fixture.a2, now);
}

void uncheckpointed_open(const std::filesystem::path& base, const Forks& fixture, bool disk) {
    const auto path = base / "store", file = base / "wal.shadow";
    activate(path);
    {
        Capture capture;
        auto node = indexed(path, disk);
        const Handles handles(capture);
        int enabled = 0;
        require(sqlite3_db_config(handles.primary, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, &enabled) == SQLITE_OK &&
                enabled == 1 && sqlite3_wal_autocheckpoint(handles.primary, 0) == SQLITE_OK,
                "fixture disables automatic and close-time checkpointing on its primary connection");
        node.accept_block(fixture.funding, now);
    }
    require(std::filesystem::file_size(path / "chainstate.sqlite-wal") > 32,
            "a committed WAL remains after every node handle closes");
    sqlite3* immutable = nullptr;
    const auto uri = "file:" + (path / "chainstate.sqlite").string() + "?immutable=1";
    const auto opened = sqlite3_open_v2(uri.c_str(), &immutable, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
    if (opened != SQLITE_OK) {
        sqlite3_close(immutable);
        throw Error("cannot inspect the checkpointed main file independently of WAL");
    }
    {
        struct Close { void operator()(sqlite3* db) const noexcept { sqlite3_close(db); } };
        const std::unique_ptr<sqlite3, Close> owned(immutable);
        require(Database(immutable).scalar("SELECT count(*) FROM blocks") == 0,
                "the checkpointed main file does not yet contain the accepted funding block");
    }
    Capture capture;
    auto node = indexed(path, disk);
    Chain expected(params);
    expected.add(fixture.funding, now);
    node_is(node, expected);
    const Handles handles(capture);
    const LiveState before(node, capture, handles);
    const auto report = Shadow::export_file(node, file, allowance);
    require(Shadow::compare_file(node, file, allowance) == report,
            "normal WAL recovery establishes authority before shadow export and comparison");
    before.unchanged(node, capture, handles);
}

void shorter_reorganization(const std::filesystem::path& base, bool disk) {
    auto rules = params;
    rules.no_retarget = false;
    rules.retarget_interval = 2;
    rules.target_spacing = 10;
    Hash slow{}, fast{};
    slow.back() = 2;
    fast.back() = 3;
    Chain expected(rules);
    const auto dated = [&](const Hash& parent, std::uint64_t timestamp, const Hash& owner) {
        auto block = candidate(expected.header(parent), owner, timestamp);
        block.header.timestamp = timestamp;
        block.header.bits = required_bits(expected.validation_ancestry(parent), rules);
        block.header.nonce = 0;
        mine_header(block.header, rules);
        return block;
    };
    const auto path = base / "store", file = base / "shorter.shadow";
    RestartCacheDescriptorBytes descriptor{};
    {
        Node node(path, rules, ChainstateMode::persistent_branches);
        for (std::uint64_t height = 1; height <= 3; ++height) {
            const auto block = dated(expected.tip(), rules.genesis_timestamp + height * 80, slow);
            node.accept_block(block, now);
            expected.add(block, now);
        }
    }
    {
        Capture capture;
        auto node = indexed(path, disk, rules);
        const Chain old = node.chain(), old_expected = expected;
        const auto first = dated(expected.genesis_id(), rules.genesis_timestamp + 1, fast);
        require(!node.accept_block(first, now).tip_changed && !expected.add(first, now).tip_changed,
                "genesis-adjacent prefix first enters as a losing branch");
        const auto second = dated(id(first), rules.genesis_timestamp + 2, fast);
        require(node.accept_block(second, now).tip_changed && expected.add(second, now).tip_changed &&
                node.chain().tip_header().height == 2 && node.chain().work() > old.work(),
                "shorter higher-work branch becomes the selected generation");
        node_is(node, expected);
        const Handles handles(capture);
        const LiveState before(node, capture, handles);
        if (disk) descriptor = Shadow::export_file_with_descriptor(node, file, allowance).descriptor;
        else (void)Shadow::export_file(node, file, allowance);
        require(Shadow::compare_file(node, file, allowance).nodes > 0, "shorter generation has complete current shadow metadata");
        before.unchanged(node, capture, handles);
        metadata_is(old, old_expected);
        require(old.active_id(3) == old_expected.tip(), "copied lease retains the removed active height");
        rejects("current shorter index has no surplus height", [&] { (void)node.chain().active_id(3); });
    }
    auto reopened = indexed(path, disk, rules);
    node_is(reopened, expected);
    require(Shadow::compare_file(reopened, file, allowance).nodes > 0,
            "ordinary reopen reconstructs the exact shorter winning metadata");
    if (disk)
        require(Shadow::compare_file_with_descriptor(reopened, file, allowance, descriptor,
                    detail::restart_cache_descriptor_digest(descriptor)).nodes > 0,
                "descriptor matches shorter higher-work selection after complete reopen");
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        descriptor_generations(temporary.path / "descriptor-generations", fixture, bob.owner());
        descriptor_live_corruption(temporary.path / "descriptor-corruption", fixture);
        reuse_rejections(temporary.path / "reuse-rejections", fixture);
        reuse_partial_import_failure(temporary.path / "reuse-partial", alice.owner());
        for (const bool disk : {false, true}) {
            const auto base = temporary.path / (disk ? "disk" : "resident");
            std::filesystem::create_directories(base / "history-files");
            export_reopen(base / "history", base / "history-files", fixture, disk);
            refusal_modes(base / "refused", disk);
            generation_refusals(base / "generations", fixture, bob.owner(), disk);
            session_reentry(base / "session-empty", fixture, false, disk);
            session_reentry(base / "session-populated", fixture, true, disk);
            isolated_failures(base / "isolated", fixture, disk);
            primary_read_retry(base / "primary-read", fixture, disk);
            primary_pager_retry(base / "primary-pager", fixture, disk);
            metadata_read_failure(base / "metadata-read", fixture, disk);
            primary_cleanup_failure(base / "cleanup-return", disk, false);
            primary_cleanup_failure(base / "cleanup-throw", disk, true);
            concurrent_writer(base / "writer", fixture, disk);
            uncheckpointed_open(base / "uncheckpointed", fixture, disk);
            shorter_reorganization(base / "shorter", disk);
        }
        std::cout << "restart metadata shadow integration: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
