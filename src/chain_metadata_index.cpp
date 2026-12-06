// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "chain_metadata_index.hpp"
#include "cupid/crypto.hpp"
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
#include "private_index_collection_timing.hpp"
#endif
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
#include "startup_timing.hpp"
#endif
#include <sqlite3.h>
#include <algorithm>
#include <array>
#include <exception>
#include <limits>
#include <type_traits>
#include <utility>

namespace cupid::detail {
namespace {
using namespace metadata_tree;
using CollectionBuffers = WalkBuffers;
constexpr std::string_view ROOT_LIST_TAG = "CupidCoin/metadata-collection-roots/v1";

[[noreturn]] void corrupt(const char* message) { throw CoinViewError(message); }
[[noreturn]] void sql_error(sqlite3* db, const char* action) {
    throw CoinViewError(std::string(action) + ": " + sqlite3_errmsg(db));
}
void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        sql_error(db, "metadata index SQL");
}
struct Close { void operator()(sqlite3* db) const noexcept { sqlite3_close(db); } };
struct Finalize { void operator()(sqlite3_stmt* stmt) const noexcept { sqlite3_finalize(stmt); } };
using Statement = std::unique_ptr<sqlite3_stmt, Finalize>;
Statement prepare_statement(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    const auto result = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    Statement owned(stmt);
    if (result != SQLITE_OK) sql_error(db, "prepare metadata index");
    return owned;
}
void bind_blob(sqlite3* db, sqlite3_stmt* stmt, int column, std::span<const Byte> value) {
    if (sqlite3_bind_blob(stmt, column, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
        sql_error(db, "bind metadata index");
}
void reset(sqlite3* db, sqlite3_stmt* stmt) {
    if (sqlite3_reset(stmt) != SQLITE_OK || sqlite3_clear_bindings(stmt) != SQLITE_OK)
        sql_error(db, "reset metadata index");
}
std::uint64_t number(sqlite3* db, const char* sql) {
    const auto query = prepare_statement(db, sql);
    if (sqlite3_step(query.get()) != SQLITE_ROW || sqlite3_column_type(query.get(), 0) != SQLITE_INTEGER)
        sql_error(db, "read metadata index setting");
    const auto result = sqlite3_column_int64(query.get(), 0);
    if (result < 0 || sqlite3_step(query.get()) != SQLITE_DONE)
        sql_error(db, "invalid metadata index setting");
    return static_cast<std::uint64_t>(result);
}
void changed(sqlite3* db, sqlite3_int64 before, std::uint64_t expected) {
    const auto after = sqlite3_total_changes64(db);
    if (before < 0 || after < before || sqlite3_changes64(db) < 0 ||
        static_cast<std::uint64_t>(sqlite3_changes64(db)) != expected ||
        static_cast<std::uint64_t>(after - before) != expected)
        corrupt("metadata collection changed unexpected rows");
}
std::uint64_t allocated_bytes(sqlite3* db, const char* count) {
    const auto pages = number(db, count), size = number(db, "PRAGMA page_size");
    if (size == 0 || pages > std::numeric_limits<std::uint64_t>::max() / size)
        corrupt("metadata page accounting overflows");
    return pages * size;
}
Hash root_list_step(const Hash& prior, std::uint64_t ordinal, const DescriptorBytes& descriptor) {
    const auto position = ordinal_bytes(ordinal);
    return tagged_hash_parts(ROOT_LIST_TAG, {prior, position, descriptor});
}

template<class Array>
void append(Bytes& bytes, const Array& field) { bytes.insert(bytes.end(), field.begin(), field.end()); }
} // namespace

struct MetadataLeaseIdentity {};

struct ChainMetadataIndex::Impl : metadata_tree::NodeSource {
    std::unique_ptr<sqlite3, Close> database;
    Statement read, write, remove;
    bool writing = false, failed = false;
    bool preparing = false, private_build = false, collecting = false, shadowing = false;
    std::size_t readers = 0, paths = 0;
    const std::shared_ptr<const MetadataLeaseIdentity> identity = std::make_shared<MetadataLeaseIdentity>();
    std::vector<std::weak_ptr<const MetadataLease>> leases;

    struct Reader {
        Impl& state;
        explicit Reader(Impl& value) : state(value) {
            if (state.collecting || state.shadowing || state.readers == std::numeric_limits<std::size_t>::max())
                throw Error("metadata reader cannot enter maintenance");
            ++state.readers;
        }
        ~Reader() noexcept { --state.readers; }
    };

    Impl() {
        if (sqlite3_compileoption_used("TEMP_STORE=3"))
            corrupt("metadata index requires file-backed temporary storage");
        sqlite3* db = nullptr;
        const auto result = sqlite3_open_v2("", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                          SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_FULLMUTEX, nullptr);
        database.reset(db);
        if (result != SQLITE_OK) corrupt("cannot open metadata index workspace");
        sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 4096);
        if (sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
            sql_error(db, "configure metadata index");
        execute(db, "PRAGMA trusted_schema=OFF; PRAGMA temp_store=FILE; PRAGMA cache_size=-1024;"
                    "PRAGMA auto_vacuum=NONE;"
                    "PRAGMA cache_spill=ON; PRAGMA mmap_size=0; PRAGMA synchronous=OFF");
        const auto cache = prepare_statement(db, "PRAGMA cache_size");
        if (sqlite3_step(cache.get()) != SQLITE_ROW ||
            sqlite3_column_int64(cache.get(), 0) != -METADATA_INDEX_CACHE_KIB ||
            sqlite3_step(cache.get()) != SQLITE_DONE ||
            number(db, "PRAGMA temp_store") != 1 || number(db, "PRAGMA cache_spill") == 0 ||
            number(db, "PRAGMA auto_vacuum") != 0)
            corrupt("cannot configure metadata index page cache");
        execute(db, "CREATE TABLE metadata_nodes(hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
                    "node BLOB NOT NULL CHECK(length(node) IN (57,147,349))) WITHOUT ROWID");
        // These private scratch tables share the existing bounded page cache.
        // They are empty outside maintenance; deletion releases pages for reuse.
        execute(db, "CREATE TABLE metadata_collection_roots("
                    "descriptor BLOB PRIMARY KEY NOT NULL CHECK(length(descriptor)=105),"
                    "ordinal BLOB UNIQUE NOT NULL CHECK(length(ordinal)=8)) WITHOUT ROWID;"
                    "CREATE TABLE metadata_collection_marks("
                    "hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
                    "verified INTEGER NOT NULL CHECK(verified IN (0,1))) WITHOUT ROWID");
        static_assert(ORDERED_BYTES == 57 && BRANCH_BYTES == 147 && LEAF_BYTES == 349);
        read = prepare_statement(db, "SELECT node FROM metadata_nodes WHERE hash=?1");
        write = prepare_statement(db, "INSERT INTO metadata_nodes VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
        remove = prepare_statement(db, "DELETE FROM metadata_nodes WHERE hash=?1");
        check();
    }
    sqlite3* db() const noexcept { return database.get(); }
    void retire_expired() noexcept {
        std::erase_if(leases, [](const auto& lease) { return lease.expired(); });
    }
    bool has_live_leases() const noexcept {
        return std::ranges::any_of(leases, [](const auto& lease) { return !lease.expired(); });
    }
    void check() const {
        if (failed || (sqlite3_get_autocommit(db()) == 0) != writing ||
            sqlite3_txn_state(db(), "main") != (writing ? SQLITE_TXN_WRITE : SQLITE_TXN_NONE))
            corrupt("metadata index is unavailable; reopen the node");
    }
    void invalidate() noexcept {
        failed = true;
        sqlite3_reset(read.get());
        sqlite3_reset(write.get());
        sqlite3_reset(remove.get());
        if (sqlite3_get_autocommit(db()) == 0)
            sqlite3_exec(db(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    Bytes bytes(const Hash& id) {
        auto* stmt = read.get();
        bind_blob(db(), stmt, 1, id);
        if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) != SQLITE_BLOB)
            corrupt("authenticated metadata node is missing");
        const auto size = sqlite3_column_bytes(stmt, 0);
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(stmt, 0));
        if (!data || (size != static_cast<int>(LEAF_BYTES) && size != static_cast<int>(BRANCH_BYTES) &&
                      size != static_cast<int>(ORDERED_BYTES)))
            corrupt("invalid stored metadata node length");
        Bytes result(data, data + size);
        if (sqlite3_step(stmt) != SQLITE_DONE) sql_error(db(), "finish metadata node lookup");
        reset(db(), stmt);
        return result;
    }
    Node node(const Hash& id, const Bound& bound) { return decode_node(id, bytes(id), bound); }
    std::size_t read_node(const Hash& id, std::span<Byte> destination) override {
        auto* statement = read.get();
        bind_blob(db(), statement, 1, id);
        if (sqlite3_step(statement) != SQLITE_ROW || sqlite3_column_type(statement, 0) != SQLITE_BLOB)
            corrupt("collected metadata node is missing");
        const auto size = sqlite3_column_bytes(statement, 0);
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(statement, 0));
        if (!data || size < 0 || static_cast<std::size_t>(size) > destination.size())
            corrupt("collected metadata node length is invalid");
        std::copy_n(data, static_cast<std::size_t>(size), destination.begin());
        if (sqlite3_step(statement) != SQLITE_DONE) sql_error(db(), "finish collected metadata lookup");
        reset(db(), statement);
        return static_cast<std::size_t>(size);
    }
    template<class Visit>
    void walk(const TreeDescriptor& descriptor, CollectionBuffers& buffers, const Visit& visit) {
        metadata_tree::walk(*this, descriptor, buffers,
            [&](const Hash& id, const Node&, std::span<const Byte>) { visit(id); });
    }
    Hash emit(std::span<const Byte> encoded) {
        const auto id = tagged_hash(NODE_TAG, encoded);
        if (is_zero(id)) corrupt("metadata node collides with empty root");
        auto* stmt = write.get();
        bind_blob(db(), stmt, 1, id);
        bind_blob(db(), stmt, 2, encoded);
        if (sqlite3_step(stmt) != SQLITE_DONE) sql_error(db(), "insert metadata node");
        reset(db(), stmt);
        if (!std::ranges::equal(bytes(id), encoded)) corrupt("stored metadata node differs from prepared bytes");
        return id;
    }
    Hash branch(const Hash& key, std::size_t length, const Hash& left, const Hash& right) {
        Bytes bytes{BRANCH, static_cast<Byte>(length), static_cast<Byte>(length >> 8)};
        bytes.reserve(BRANCH_BYTES);
        append(bytes, prefix(key, length));
        append(bytes, left);
        append(bytes, right);
        return emit(bytes);
    }
    void discard(const Hash& id) {
        auto* stmt = remove.get();
        bind_blob(db(), stmt, 1, id);
        if (sqlite3_step(stmt) != SQLITE_DONE || sqlite3_changes64(db()) != 1)
            sql_error(db(), "discard superseded private metadata node");
        reset(db(), stmt);
    }
    Hash add(const Hash& root, const Hash& key, std::span<const Byte> encoded,
             const Bound& bound, bool compact) {
        if (is_zero(root)) {
            if (bound.length != 0) corrupt("missing metadata child");
            return emit(encoded);
        }
        const auto current = node(root, bound);
        const auto split = common(current.key, key, current.length);
        if (split < current.length) {
            const auto leaf = emit(encoded);
            return bit(key, split) ? branch(key, split, root, leaf)
                                   : branch(key, split, leaf, root);
        }
        if (current.leaf()) corrupt("duplicate immutable metadata entry");
        const bool right = bit(key, current.length);
        const auto next = add(right ? current.right : current.left, key, encoded, child_bound(current, right), compact);
        const auto replacement = right ? branch(current.key, current.length, current.left, next)
                                       : branch(current.key, current.length, next, current.right);
        if (compact) discard(root);
        return replacement;
    }
    Hash erase(const Hash& root, const Hash& key, Byte kind, const Hash& expected, const Bound& bound) {
        if (is_zero(root)) corrupt("ordered metadata binding is missing");
        const auto current = node(root, bound);
        if (common(current.key, key, current.length) != current.length)
            corrupt("ordered metadata binding is absent from its authenticated root");
        if (current.leaf()) {
            if (current.kind != kind || current.binding != std::optional<Hash>(expected))
                corrupt("ordered metadata binding differs from the expected transition");
            return {};
        }
        const bool right = bit(key, current.length);
        const auto next = erase(right ? current.right : current.left, key, kind, expected,
                                child_bound(current, right));
        if (is_zero(next)) {
            const auto survivor = right ? current.left : current.right;
            (void)node(survivor, child_bound(current, !right));
            return survivor;
        }
        return right ? branch(current.key, current.length, current.left, next)
                     : branch(current.key, current.length, next, current.right);
    }
    std::optional<Node> lookup(const Hash& root, const Hash& key, Byte kind) {
        auto current = root;
        Bound bound;
        while (!is_zero(current)) {
            auto value = node(current, bound);
            if (value.leaf() && value.kind != kind) corrupt("metadata leaf belongs to another domain");
            if (common(value.key, key, value.length) != value.length) return std::nullopt;
            if (value.leaf()) return value;
            const bool right = bit(key, value.length);
            bound = child_bound(value, right);
            current = right ? value.right : value.left;
        }
        return std::nullopt;
    }
    void visit(const Hash& root, Byte kind, const Bound& bound,
               const std::function<void(std::uint64_t, const Hash&)>& consume) {
        if (is_zero(root)) return;
        const auto value = node(root, bound);
        if (value.leaf()) {
            if (value.kind != kind || !value.binding) corrupt("ordered metadata leaf belongs to another domain");
            consume(value.ordinal, *value.binding);
        } else {
            visit(value.left, kind, child_bound(value, false), consume);
            visit(value.right, kind, child_bound(value, true), consume);
        }
    }
};

ChainMetadataIndex::ChainMetadataIndex() : impl_(std::make_unique<Impl>()) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::register_workspace(startup_timing::Workspace::metadata, impl_->db());
#endif
}
ChainMetadataIndex::~ChainMetadataIndex() {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::unregister_workspace(startup_timing::Workspace::metadata, impl_->db());
#endif
}
ChainMetadataIndex::Preparation::Preparation(Preparation&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}
ChainMetadataIndex::Preparation::~Preparation() noexcept {
    if (owner_) {
        owner_->impl_->preparing = false;
        owner_->impl_->private_build = false;
    }
}
void ChainMetadataIndex::Preparation::publish(const MetadataLeasePtr& lease) noexcept {
    owner_->publish(lease);
}
ChainMetadataIndex::PathGuard::PathGuard(PathGuard&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)) {}
ChainMetadataIndex::PathGuard::~PathGuard() noexcept {
    if (owner_) --owner_->impl_->paths;
}
static_assert(std::is_nothrow_move_constructible_v<ChainMetadataIndex::Preparation>);
static_assert(std::is_nothrow_destructible_v<ChainMetadataIndex::Preparation>);
static_assert(std::is_nothrow_destructible_v<ChainMetadataIndex::PathGuard>);
static_assert(std::is_nothrow_move_assignable_v<MetadataLeasePtr>);

MetadataShadowSession ChainMetadataIndex::shadow(std::shared_ptr<ChainMetadataIndex> owner,
                                                const MetadataLeasePtr& lease) {
    if (!owner || !lease || lease->identity_ != owner->impl_->identity)
        throw Error("metadata shadow requires a lease from its owning index");
    auto& state = *owner->impl_;
    if (state.preparing || state.private_build || state.writing || state.readers != 0 ||
        state.paths != 0 || state.collecting || state.shadowing)
        throw Error("metadata shadow requires an idle index");
    if (!owner->published_once_ || lease->snapshot() != owner->published_ ||
        lease->genesis() != owner->published_genesis_)
        throw Error("metadata shadow requires the current published generation");
    state.check();
    state.shadowing = true;
    ++state.readers;
    return MetadataShadowSession(std::move(owner), lease);
}
MetadataShadowSession::MetadataShadowSession(std::shared_ptr<ChainMetadataIndex> owner,
                                             MetadataLeasePtr lease) noexcept
    : owner_(std::move(owner)), lease_(std::move(lease)) {}
MetadataShadowSession::MetadataShadowSession(MetadataShadowSession&& other) noexcept
    : owner_(std::move(other.owner_)), lease_(std::move(other.lease_)) {}
MetadataShadowSession::~MetadataShadowSession() noexcept {
    if (owner_) {
        --owner_->impl_->readers;
        owner_->impl_->shadowing = false;
    }
}
static_assert(std::is_nothrow_move_constructible_v<MetadataShadowSession>);
static_assert(std::is_nothrow_destructible_v<MetadataShadowSession>);

void MetadataShadowSession::require_active() const {
    if (!owner_ || !lease_ || !owner_->impl_->shadowing || owner_->impl_->readers != 1)
        throw Error("metadata shadow session is inactive");
    auto& state = *owner_->impl_;
    try {
        state.check();
        if (state.preparing || state.private_build || state.writing || state.collecting ||
            state.paths != 0 || !owner_->published_once_ || owner_->published_ != lease_->snapshot() ||
            owner_->published_genesis_ != lease_->genesis())
            corrupt("metadata shadow source changed during its session");
    } catch (...) { state.invalidate(); throw; }
}
const MetadataSnapshot& MetadataShadowSession::snapshot() const {
    require_active();
    return lease_->snapshot();
}
const Hash& MetadataShadowSession::genesis() const {
    require_active();
    return lease_->genesis();
}
void MetadataShadowSession::visit_tree(const TreeDescriptor& descriptor,
    const std::function<void(const Hash&, const Node&, std::span<const Byte>)>& visit) const {
    require_active();
    // Working allocation and callback construction are outside source-failure
    // handling. Every SQL statement is reset before the consumer receives data.
    auto buffers = std::make_unique<WalkBuffers>();
    auto& state = *owner_->impl_;
    bool caller_failed = false;
    try {
        Cursor cursor(state, descriptor, *buffers);
        while (cursor.next()) {
            try { visit(cursor.id(), cursor.node(), cursor.bytes()); }
            catch (...) { caller_failed = true; throw; }
        }
        state.check();
    } catch (...) {
        if (!caller_failed) state.invalidate();
        throw;
    }
}
void MetadataShadowSession::visit_nodes(
    const std::function<void(const Hash&, std::span<const Byte>)>& visit) const {
    require_active();
    const auto& selected = lease_->snapshot();
    std::array<TreeDescriptor, 3> trees;
    auto& state = *owner_->impl_;
    try {
        if (selected.active_height == std::numeric_limits<std::uint64_t>::max())
            corrupt("active metadata cardinality overflows");
        const auto count = static_cast<std::uint64_t>(selected.arrival_count);
        trees = {{{LEAF, selected.entries, count, {}},
                  {static_cast<Byte>(OrderedMetadata::arrival), selected.arrivals, count, {}},
                  {static_cast<Byte>(OrderedMetadata::active), selected.active,
                   selected.active_height + 1, lease_->genesis()}}};
        for (const auto& tree : trees) (void)decode_descriptor(encode_descriptor(tree));
    } catch (...) { state.invalidate(); throw; }
    for (const auto& tree : trees)
        visit_tree(tree, [&](const Hash& id, const Node&, std::span<const Byte> bytes) { visit(id, bytes); });
}
void MetadataShadowSession::visit_entries(
    const std::function<void(const AnchoredIndexRecord&)>& visit) const {
    require_active();
    const auto& selected = lease_->snapshot();
    visit_tree({LEAF, selected.entries, static_cast<std::uint64_t>(selected.arrival_count), {}},
        [&](const Hash&, const Node& value, std::span<const Byte>) {
            if (value.leaf()) visit(*value.record);
        });
}
void MetadataShadowSession::visit_ordered(OrderedMetadata domain,
    const std::function<void(std::uint64_t, const Hash&)>& visit) const {
    require_active();
    if (domain != OrderedMetadata::arrival && domain != OrderedMetadata::active)
        throw Error("invalid shadow metadata domain");
    const auto& selected = lease_->snapshot();
    if (domain == OrderedMetadata::active && selected.active_height == std::numeric_limits<std::uint64_t>::max()) {
        owner_->impl_->invalidate();
        corrupt("active metadata cardinality overflows");
    }
    const auto tree = domain == OrderedMetadata::arrival
        ? TreeDescriptor{static_cast<Byte>(domain), selected.arrivals,
                         static_cast<std::uint64_t>(selected.arrival_count), {}}
        : TreeDescriptor{static_cast<Byte>(domain), selected.active, selected.active_height + 1, lease_->genesis()};
    visit_tree(tree, [&](const Hash&, const Node& value, std::span<const Byte>) {
        if (value.leaf()) visit(value.ordinal, *value.binding);
    });
}
std::optional<AnchoredIndexRecord> MetadataShadowSession::find(const Hash& id) const {
    require_active();
    auto& state = *owner_->impl_;
    std::array<Byte, LEAF_BYTES> bytes{};
    try {
        auto current = lease_->snapshot().entries;
        Bound bound;
        while (!is_zero(current)) {
            const auto size = state.read_node(current, bytes);
            const auto value = decode_node(current, std::span<const Byte>(bytes).first(size), bound);
            if (value.leaf() && value.kind != LEAF) corrupt("metadata leaf belongs to another domain");
            if (common(value.key, id, value.length) != value.length) return std::nullopt;
            if (value.leaf()) return value.record;
            const bool right = bit(id, value.length);
            bound = child_bound(value, right);
            current = right ? value.right : value.left;
        }
        return std::nullopt;
    } catch (...) { state.invalidate(); throw; }
}

void ChainMetadataIndex::require_usable() const {
    if (impl_->collecting || impl_->shadowing)
        throw Error("metadata maintenance or shadow session excludes other index operations");
    impl_->check();
}
void ChainMetadataIndex::invalidate() noexcept { impl_->invalidate(); }
ChainMetadataIndex::Preparation ChainMetadataIndex::prepare(bool private_build) {
    auto& state = *impl_;
    if (state.preparing || state.writing || state.readers != 0 || state.collecting || state.shadowing ||
        (private_build && published_once_))
        throw Error("metadata preparation requires an idle index");
    state.check();
    state.retire_expired();
    state.preparing = true;
    state.private_build = private_build;
    return Preparation(*this);
}
MetadataLeasePtr ChainMetadataIndex::pin(const MetadataSnapshot& snapshot, const Hash& genesis) {
    auto& state = *impl_;
    if (!state.preparing || state.writing || state.readers != 0 || state.collecting || state.shadowing)
        throw Error("metadata lease requires completed private preparation");
    state.check();
    for (const auto& weak : state.leases) {
        if (auto lease = weak.lock(); lease && lease->snapshot() == snapshot && lease->genesis() == genesis)
            return lease;
    }
    // These allocations occur outside the SQL mutation handlers. Failure leaves
    // old leases and committed immutable nodes usable for a later retry.
    MetadataLeasePtr lease(new MetadataLease(snapshot, genesis, state.identity));
    state.leases.emplace_back(lease);
    return lease;
}
void ChainMetadataIndex::require_lease(const MetadataLeasePtr& lease) const {
    if (!lease || lease->identity_ != impl_->identity)
        throw Error("metadata lease belongs to another index");
    require_usable();
}
ChainMetadataIndex::PathGuard ChainMetadataIndex::hold_path(const MetadataLeasePtr& lease) const {
    require_lease(lease);
    if (impl_->paths == std::numeric_limits<std::size_t>::max())
        throw Error("metadata path guard count overflows");
    ++impl_->paths;
    return PathGuard(*this);
}
void ChainMetadataIndex::require_private_builder() const {
    if (!impl_->preparing || !impl_->private_build || published_once_ || impl_->collecting || impl_->shadowing)
        throw Error("raw metadata roots require an exclusive private builder");
    impl_->check();
}
void ChainMetadataIndex::publish(const MetadataLeasePtr& lease) noexcept {
    // Only Preparation exposes publication. Its lifetime excludes collection,
    // and pin() completed all allocation and registration before persistence.
    if (!lease || lease->identity_ != impl_->identity || !impl_->preparing ||
        impl_->writing || impl_->collecting || impl_->shadowing)
        std::terminate();
    published_ = lease->snapshot();
    published_genesis_ = lease->genesis();
    published_once_ = true;
}
void ChainMetadataIndex::require_collectable() const {
    const auto& state = *impl_;
    if (state.preparing || state.private_build || state.writing || state.readers != 0 ||
        state.paths != 0 || state.collecting || state.shadowing || !published_once_)
        throw Error("metadata collection requires an idle published index");
    state.check();
}
void ChainMetadataIndex::begin() {
    auto& state = *impl_;
    if (!state.preparing || state.writing || state.readers != 0 || state.collecting || state.shadowing)
        throw Error("metadata writer requires exclusive preparation");
    try {
        state.check();
        execute(state.db(), "BEGIN IMMEDIATE");
        state.writing = true;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
void ChainMetadataIndex::import_private(const MetadataSnapshot& snapshot, const Hash& genesis,
                                        const ImportNodes& source) {
    require_private_builder();
    auto& state = *impl_;
    if (state.writing || state.readers != 0 || state.has_live_leases() ||
        number(state.db(), "SELECT count(*) FROM metadata_nodes") != 0)
        throw Error("metadata import requires an empty private builder");
    try {
        if (snapshot.active_height == std::numeric_limits<std::uint64_t>::max() ||
            snapshot.active_height > snapshot.arrival_count ||
            !std::in_range<std::uint64_t>(snapshot.arrival_count))
            corrupt("metadata import snapshot counts are invalid");
        const auto arrivals = static_cast<std::uint64_t>(snapshot.arrival_count);
        const std::array<TreeDescriptor, 3> trees{{
            {LEAF, snapshot.entries, arrivals, {}},
            {static_cast<Byte>(OrderedMetadata::arrival), snapshot.arrivals, arrivals, {}},
            {static_cast<Byte>(OrderedMetadata::active), snapshot.active, snapshot.active_height + 1, genesis}
        }};
        for (const auto& tree : trees) (void)decode_descriptor(encode_descriptor(tree));
        std::uint64_t inserted = 0;
        Hash previous{};
        const auto declared = source([&](const Hash& id, std::span<const Byte> bytes) {
            if (is_zero(id) || (inserted != 0 && !(previous < id)) ||
                inserted == std::numeric_limits<std::uint64_t>::max())
                corrupt("metadata import node sequence is invalid");
            (void)decode_node(id, bytes, {});
            if (!state.writing) begin();
            const auto before = sqlite3_total_changes64(state.db());
            if (state.emit(bytes) != id) corrupt("metadata import content identity differs");
            changed(state.db(), before, 1);
            previous = id;
            if (++inserted % METADATA_INDEX_BUILD_BATCH == 0) commit();
        });
        if (state.writing) commit();
        if (inserted != declared || number(state.db(), "SELECT count(*) FROM metadata_nodes") != inserted)
            corrupt("metadata import node count differs");
        // Within one tree a shared node would occupy two incompatible binary
        // prefixes, rejected by Cursor. Across these three trees a shared
        // subtree would contain a leaf of the wrong domain. Hence complete
        // traversals count disjoint nodes; equality proves the exact union
        // without a second index or a history-sized resident mark set.
        const auto before = sqlite3_total_changes64(state.db());
        auto buffers = std::make_unique<WalkBuffers>();
        std::uint64_t visited = 0;
        for (const auto& tree : trees) {
            Cursor cursor(state, tree, *buffers);
            while (cursor.next()) {
                if (visited == inserted) corrupt("metadata import dependency count exceeds its inventory");
                ++visited;
            }
        }
        if (visited != inserted || sqlite3_total_changes64(state.db()) != before ||
            number(state.db(), "SELECT count(*) FROM metadata_nodes") != inserted)
            corrupt("metadata import contains unreachable nodes or changed dependencies");
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::insert(const Hash& root, const AnchoredIndexRecord& entry, bool private_build) {
    auto& state = *impl_;
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting || state.shadowing ||
        (private_build && (!state.private_build || published_once_ || state.has_live_leases())))
        throw Error("invalid metadata index writer");
    try {
        state.check();
        const auto encoded = encode_leaf(entry);
        const auto result = state.add(root, entry.id, encoded, {}, private_build);
        state.check();
        return result;
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::insert_ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal,
                                        const Hash& id, bool private_build) {
    auto& state = *impl_;
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting || state.shadowing ||
        (private_build && (!state.private_build || published_once_ || state.has_live_leases())))
        throw Error("invalid ordered metadata writer");
    try {
        state.check();
        const auto key = ordered_key(domain, ordinal);
        const auto encoded = encode_ordered(domain, ordinal, id);
        const auto result = state.add(root, key, encoded, {}, private_build);
        state.check();
        return result;
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::erase_ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal,
                                       const Hash& expected) {
    auto& state = *impl_;
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting || state.shadowing)
        throw Error("ordered metadata removal requires exclusive preparation");
    try {
        state.check();
        const auto result = state.erase(root, ordered_key(domain, ordinal), static_cast<Byte>(domain), expected, {});
        state.check();
        return result;
    } catch (...) { state.invalidate(); throw; }
}
void ChainMetadataIndex::commit() {
    auto& state = *impl_;
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting || state.shadowing)
        throw Error("metadata commit requires exclusive preparation");
    try {
        state.check();
        execute(state.db(), "COMMIT");
        state.writing = false;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
std::optional<AnchoredIndexRecord> ChainMetadataIndex::find(const MetadataLeasePtr& lease, const Hash& id) const {
    require_lease(lease);
    auto& state = *impl_;
    const Impl::Reader reader(state);
    try {
        state.check();
        if (const auto value = state.lookup(lease->snapshot().entries, id, LEAF)) return value->record;
        return std::nullopt;
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::ordered(const MetadataLeasePtr& lease, OrderedMetadata domain, std::uint64_t ordinal) const {
    require_lease(lease);
    auto& state = *impl_;
    const Impl::Reader reader(state);
    try {
        state.check();
        const auto& root = domain == OrderedMetadata::arrival ? lease->snapshot().arrivals : lease->snapshot().active;
        const auto value = state.lookup(root, ordered_key(domain, ordinal), static_cast<Byte>(domain));
        if (!value || !value->binding) corrupt("ordered metadata binding is absent from its authenticated root");
        return *value->binding;
    } catch (...) { state.invalidate(); throw; }
}
void ChainMetadataIndex::visit_ordered(const MetadataLeasePtr& lease, OrderedMetadata domain,
    const std::function<void(std::uint64_t, const Hash&)>& visit) const {
    require_lease(lease);
    const auto pinned = lease;
    auto& state = *impl_;
    const Impl::Reader reader(state);
    bool caller_failed = false;
    try {
        state.check();
        (void)ordered_key(domain, 0);
        const auto& root = domain == OrderedMetadata::arrival ? pinned->snapshot().arrivals : pinned->snapshot().active;
        state.visit(root, static_cast<Byte>(domain), {}, [&](std::uint64_t ordinal, const Hash& id) {
            try { visit(ordinal, id); }
            catch (...) { caller_failed = true; throw; }
        });
        state.check();
    } catch (...) {
        if (!caller_failed) state.invalidate();
        throw;
    }
}
std::optional<AnchoredIndexRecord> ChainMetadataIndex::find_private(const Hash& root, const Hash& id) const {
    require_private_builder();
    auto& state = *impl_;
    const Impl::Reader reader(state);
    try {
        if (const auto value = state.lookup(root, id, LEAF)) return value->record;
        return std::nullopt;
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::ordered_private(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal) const {
    require_private_builder();
    auto& state = *impl_;
    const Impl::Reader reader(state);
    try {
        const auto value = state.lookup(root, ordered_key(domain, ordinal), static_cast<Byte>(domain));
        if (!value || !value->binding) corrupt("private ordered metadata binding is absent");
        return *value->binding;
    } catch (...) { state.invalidate(); throw; }
}
IndexCollectionReport ChainMetadataIndex::collect() {
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    private_index_timing::CollectorScope timing(private_index_timing::Index::metadata);
#endif
    require_collectable();
    // The sole ordinary C++ working allocation precedes SQL and is retryable.
    // Traversal and transcript buffers have capacity fixed by the key width.
    auto buffers = std::make_unique<CollectionBuffers>();
    auto& state = *impl_;
    state.retire_expired();
    state.collecting = true;
    struct Exit { bool& flag; ~Exit() noexcept { flag = false; } } exit{state.collecting};
    const auto published = published_;
    const auto genesis = published_genesis_;
    IndexCollectionReport report;
    try {
        state.check();
        report.file_bytes_before = allocated_bytes(state.db(), "PRAGMA page_count");
        report.reusable_bytes_before = allocated_bytes(state.db(), "PRAGMA freelist_count");
        const auto initial_nodes = number(state.db(), "SELECT count(*) FROM metadata_nodes");
        execute(state.db(), "BEGIN IMMEDIATE");
        state.writing = true;
        state.check();
        const auto clear = [&](const char* count, const char* erase) {
            const auto rows = number(state.db(), count);
            const auto before = sqlite3_total_changes64(state.db());
            execute(state.db(), erase);
            changed(state.db(), before, rows);
            if (number(state.db(), count) != 0) corrupt("metadata collection scratch rows remain");
        };
        clear("SELECT count(*) FROM metadata_collection_roots", "DELETE FROM metadata_collection_roots");
        clear("SELECT count(*) FROM metadata_collection_marks", "DELETE FROM metadata_collection_marks");

#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.next(private_index_timing::Phase::mark);
#endif
        std::uint64_t captured = 0, marked = 0;
        Hash commitment{};
        {
            const auto insert_root = prepare_statement(state.db(),
                "INSERT INTO metadata_collection_roots VALUES(?1,?2) ON CONFLICT(descriptor) DO NOTHING");
            const auto existing_root = prepare_statement(state.db(),
                "SELECT ordinal FROM metadata_collection_roots WHERE descriptor=?1");
            const auto capture = [&](const TreeDescriptor& tree) {
                const auto encoded = encode_descriptor(tree);
                (void)decode_descriptor(encoded);
                if (captured == std::numeric_limits<std::uint64_t>::max())
                    corrupt("metadata collection root count overflows");
                const auto ordinal = ordinal_bytes(captured);
                bind_blob(state.db(), insert_root.get(), 1, encoded);
                bind_blob(state.db(), insert_root.get(), 2, ordinal);
                const auto before = sqlite3_total_changes64(state.db());
                if (sqlite3_step(insert_root.get()) != SQLITE_DONE)
                    sql_error(state.db(), "capture metadata collection root");
                const auto inserted = sqlite3_changes64(state.db());
                if (inserted != 0 && inserted != 1) corrupt("metadata root capture changed unexpected rows");
                changed(state.db(), before, static_cast<std::uint64_t>(inserted));
                reset(state.db(), insert_root.get());
                if (inserted == 1) {
                    commitment = root_list_step(commitment, captured, encoded);
                    ++captured;
                } else {
                    bind_blob(state.db(), existing_root.get(), 1, encoded);
                    if (sqlite3_step(existing_root.get()) != SQLITE_ROW ||
                        sqlite3_column_type(existing_root.get(), 0) != SQLITE_BLOB ||
                        sqlite3_column_bytes(existing_root.get(), 0) != 8)
                        corrupt("duplicate metadata root capture is missing");
                    const auto* data = static_cast<const Byte*>(sqlite3_column_blob(existing_root.get(), 0));
                    if (!data || ordinal_value({data, 8}) >= captured ||
                        sqlite3_step(existing_root.get()) != SQLITE_DONE)
                        corrupt("duplicate metadata root ordinal differs");
                    reset(state.db(), existing_root.get());
                }
            };
            const auto capture_snapshot = [&](const MetadataSnapshot& snapshot, const Hash& origin) {
                if (snapshot.active_height == std::numeric_limits<std::uint64_t>::max())
                    corrupt("active metadata cardinality overflows");
                capture({LEAF, snapshot.entries, static_cast<std::uint64_t>(snapshot.arrival_count), {}});
                capture({static_cast<Byte>(OrderedMetadata::arrival), snapshot.arrivals,
                         static_cast<std::uint64_t>(snapshot.arrival_count), {}});
                capture({static_cast<Byte>(OrderedMetadata::active), snapshot.active,
                         snapshot.active_height + 1, origin});
            };
            capture_snapshot(published, genesis);
            for (const auto& weak : state.leases)
                if (const auto lease = weak.lock()) capture_snapshot(lease->snapshot(), lease->genesis());
        }

        {
            const auto roots = prepare_statement(state.db(),
                "SELECT ordinal,descriptor FROM metadata_collection_roots ORDER BY ordinal");
            const auto insert_mark = prepare_statement(state.db(),
                "INSERT INTO metadata_collection_marks VALUES(?1,0) ON CONFLICT(hash) DO NOTHING");
            const auto read_mark = prepare_statement(state.db(),
                "SELECT verified FROM metadata_collection_marks WHERE hash=?1");
            const auto verify_mark = prepare_statement(state.db(),
                "UPDATE metadata_collection_marks SET verified=1 WHERE hash=?1");
            const auto traverse = [&](bool verify) {
                Hash observed{};
                std::uint64_t count = 0;
                for (;;) {
                    const auto status = sqlite3_step(roots.get());
                    if (status == SQLITE_DONE) break;
                    if (status != SQLITE_ROW || sqlite3_column_type(roots.get(), 0) != SQLITE_BLOB ||
                        sqlite3_column_type(roots.get(), 1) != SQLITE_BLOB ||
                        sqlite3_column_bytes(roots.get(), 0) != 8 ||
                        sqlite3_column_bytes(roots.get(), 1) != static_cast<int>(DESCRIPTOR_BYTES))
                        corrupt("invalid captured metadata root row");
                    const auto* ordinal = static_cast<const Byte*>(sqlite3_column_blob(roots.get(), 0));
                    const auto* data = static_cast<const Byte*>(sqlite3_column_blob(roots.get(), 1));
                    if (!ordinal || !data || count >= captured || ordinal_value({ordinal, 8}) != count)
                        corrupt("captured metadata root sequence is incomplete");
                    DescriptorBytes encoded{};
                    std::copy_n(data, encoded.size(), encoded.begin());
                    observed = root_list_step(observed, count, encoded);
                    ++count;
                    state.walk(decode_descriptor(encoded), *buffers, [&](const Hash& id) {
                        auto* statement = verify ? verify_mark.get() : insert_mark.get();
                        bind_blob(state.db(), statement, 1, id);
                        const auto before = sqlite3_total_changes64(state.db());
                        if (sqlite3_step(statement) != SQLITE_DONE)
                            sql_error(state.db(), "record metadata collection reachability");
                        const auto affected = sqlite3_changes64(state.db());
                        if ((verify && affected != 1) || (!verify && affected != 0 && affected != 1))
                            corrupt("metadata collection mark is missing or duplicated");
                        changed(state.db(), before, static_cast<std::uint64_t>(affected));
                        reset(state.db(), statement);
                        if (!verify) {
                            if (affected == 1) {
                                if (marked == std::numeric_limits<std::uint64_t>::max())
                                    corrupt("metadata collection mark count overflows");
                                ++marked;
                            } else {
                                bind_blob(state.db(), read_mark.get(), 1, id);
                                if (sqlite3_step(read_mark.get()) != SQLITE_ROW ||
                                    sqlite3_column_type(read_mark.get(), 0) != SQLITE_INTEGER ||
                                    sqlite3_column_int64(read_mark.get(), 0) != 0 ||
                                    sqlite3_step(read_mark.get()) != SQLITE_DONE)
                                    corrupt("metadata collection duplicate mark differs");
                                reset(state.db(), read_mark.get());
                            }
                        }
                    });
                }
                reset(state.db(), roots.get());
                if (count != captured || observed != commitment)
                    corrupt("captured metadata roots differ from their trusted transcript");
            };
            traverse(false);
            if (number(state.db(), "SELECT count(*) FROM metadata_collection_roots") != captured ||
                number(state.db(), "SELECT count(*) FROM metadata_collection_marks") != marked ||
                number(state.db(), "SELECT count(*) FROM metadata_nodes") != initial_nodes || marked > initial_nodes)
                corrupt("metadata collection counts changed before sweep");
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
            timing.next(private_index_timing::Phase::sweep);
#endif
            const auto removed = initial_nodes - marked;
            const auto before = sqlite3_total_changes64(state.db());
            execute(state.db(), "DELETE FROM metadata_nodes WHERE NOT EXISTS "
                "(SELECT 1 FROM metadata_collection_marks WHERE metadata_collection_marks.hash=metadata_nodes.hash)");
            changed(state.db(), before, removed);
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
            timing.next(private_index_timing::Phase::rewalk);
#endif
            // Do not skip shared subtrees or trust the first mark pass as proof.
            traverse(true);
            if (number(state.db(), "SELECT count(*) FROM metadata_nodes") != marked ||
                number(state.db(), "SELECT count(*) FROM metadata_collection_marks") != marked ||
                number(state.db(), "SELECT count(*) FROM metadata_collection_marks WHERE verified<>1") != 0 ||
                number(state.db(), "SELECT count(*) FROM metadata_nodes WHERE NOT EXISTS "
                    "(SELECT 1 FROM metadata_collection_marks WHERE metadata_collection_marks.hash=metadata_nodes.hash)") != 0)
                corrupt("metadata collection sweep differs from independently verified reachability");
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
            timing.next(private_index_timing::Phase::finalization);
#endif
            report.roots_verified = captured;
            report.nodes_retained = marked;
            report.nodes_removed = removed;
        }
        clear("SELECT count(*) FROM metadata_collection_marks", "DELETE FROM metadata_collection_marks");
        clear("SELECT count(*) FROM metadata_collection_roots", "DELETE FROM metadata_collection_roots");
        if (published_ != published || published_genesis_ != genesis ||
            number(state.db(), "SELECT count(*) FROM metadata_nodes") != report.nodes_retained)
            corrupt("metadata collection changed published state or retained nodes");
        execute(state.db(), "COMMIT");
        state.writing = false;
        state.check();
        report.file_bytes_after = allocated_bytes(state.db(), "PRAGMA page_count");
        report.reusable_bytes_after = allocated_bytes(state.db(), "PRAGMA freelist_count");
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.success();
#endif
        return report;
    } catch (...) { state.invalidate(); throw; }
}
MetadataIndexStats ChainMetadataIndex::stats() const {
    auto& state = *impl_;
    require_usable();
    if (state.writing) corrupt("metadata statistics require an idle index");
    const auto pages = number(state.db(), "PRAGMA page_count");
    const auto page_size = number(state.db(), "PRAGMA page_size");
    sqlite3_int64 cache = 0, writes = 0, unused = 0;
    if (page_size == 0 || pages > std::numeric_limits<std::uint64_t>::max() / page_size ||
        sqlite3_db_status64(state.db(), SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) != SQLITE_OK ||
        sqlite3_db_status64(state.db(), SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) != SQLITE_OK ||
        cache < 0 || writes < 0)
        corrupt("cannot measure metadata index");
    const auto live = static_cast<std::size_t>(std::ranges::count_if(state.leases,
        [](const auto& lease) { return !lease.expired(); }));
    return {pages * page_size, static_cast<std::uint64_t>(cache), static_cast<std::uint64_t>(writes),
            number(state.db(), "SELECT count(*) FROM metadata_nodes"), live, state.leases.size(), state.leases.capacity()};
}
} // namespace cupid::detail
