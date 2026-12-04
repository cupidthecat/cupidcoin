// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "chain_metadata_index.hpp"
#include "cupid/crypto.hpp"
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
#include "private_index_collection_timing.hpp"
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
constexpr std::size_t HASH_BYTES = Hash{}.size(), KEY_BITS = HASH_BYTES * 8;
constexpr std::size_t LEAF_BYTES = 1 + HASH_BYTES + BLOCK_HEADER_BYTES + HASH_BYTES +
                                   Work{}.size() + HASH_BYTES + 8;
constexpr std::size_t BRANCH_BYTES = 3 + 3 * HASH_BYTES;
constexpr std::size_t ORDERED_BYTES = 1 + 8 + HASH_BYTES;
constexpr std::string_view NODE_TAG = "CupidCoin/entry-index-node/v1";
constexpr Byte LEAF = 0, BRANCH = 1;
constexpr std::size_t DESCRIPTOR_BYTES = 1 + HASH_BYTES + 8 + HASH_BYTES;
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
std::array<Byte, 8> ordinal_bytes(std::uint64_t value) noexcept {
    std::array<Byte, 8> bytes{};
    for (std::size_t i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<Byte>(value >> (56 - 8 * i));
    return bytes;
}
std::uint64_t ordinal_value(std::span<const Byte> bytes) {
    if (bytes.size() != 8) corrupt("invalid metadata collection ordinal");
    std::uint64_t result = 0;
    for (const auto byte : bytes) result = (result << 8) | byte;
    return result;
}
struct TreeDescriptor {
    Byte kind = LEAF;
    Hash root{};
    std::uint64_t leaves = 0;
    Hash genesis{};
};
using DescriptorBytes = std::array<Byte, DESCRIPTOR_BYTES>;
DescriptorBytes encode_descriptor(const TreeDescriptor& value) noexcept {
    DescriptorBytes bytes{};
    bytes[0] = value.kind;
    std::copy(value.root.begin(), value.root.end(), bytes.begin() + 1);
    const auto count = ordinal_bytes(value.leaves);
    std::copy(count.begin(), count.end(), bytes.begin() + 1 + HASH_BYTES);
    std::copy(value.genesis.begin(), value.genesis.end(), bytes.end() - HASH_BYTES);
    return bytes;
}
TreeDescriptor decode_descriptor(std::span<const Byte> bytes) {
    if (bytes.size() != DESCRIPTOR_BYTES ||
        (bytes[0] != LEAF && bytes[0] != static_cast<Byte>(OrderedMetadata::arrival) &&
         bytes[0] != static_cast<Byte>(OrderedMetadata::active)))
        corrupt("invalid metadata collection descriptor");
    TreeDescriptor value;
    value.kind = bytes[0];
    std::copy_n(bytes.begin() + 1, HASH_BYTES, value.root.begin());
    value.leaves = ordinal_value(bytes.subspan(1 + HASH_BYTES, 8));
    std::copy_n(bytes.end() - HASH_BYTES, HASH_BYTES, value.genesis.begin());
    if (is_zero(value.root) != (value.leaves == 0) ||
        (value.kind == static_cast<Byte>(OrderedMetadata::active) && value.leaves == 0) ||
        (value.kind != static_cast<Byte>(OrderedMetadata::active) && !is_zero(value.genesis)))
        corrupt("metadata collection root and cardinality disagree");
    return value;
}
Hash root_list_step(const Hash& prior, std::uint64_t ordinal, const DescriptorBytes& descriptor) {
    const auto position = ordinal_bytes(ordinal);
    return tagged_hash_parts(ROOT_LIST_TAG, {prior, position, descriptor});
}

bool bit(const Hash& key, std::size_t position) noexcept {
    return (key[position / 8] & (0x80U >> (position % 8))) != 0;
}
std::size_t common(const Hash& left, const Hash& right, std::size_t limit) noexcept {
    std::size_t position = 0;
    while (position + 8 <= limit && left[position / 8] == right[position / 8]) position += 8;
    while (position < limit && bit(left, position) == bit(right, position)) ++position;
    return position;
}
Hash prefix(Hash key, std::size_t length) noexcept {
    if (length == KEY_BITS) return key;
    const auto byte = length / 8;
    key[byte] = static_cast<Byte>(key[byte] & (0xffU << (8 - length % 8)));
    std::fill(key.begin() + static_cast<std::ptrdiff_t>(byte + 1), key.end(), Byte{0});
    return key;
}
template<std::size_t N>
std::array<Byte, N> fixed(std::span<const Byte> bytes) {
    if (bytes.size() != N) corrupt("invalid metadata node field");
    std::array<Byte, N> result{};
    std::copy(bytes.begin(), bytes.end(), result.begin());
    return result;
}
template<class Array>
void append(Bytes& bytes, const Array& field) { bytes.insert(bytes.end(), field.begin(), field.end()); }

struct Bound {
    Hash key{};
    std::size_t length = 0;
};
struct WalkFrame { Hash root{}; Bound bound; };
/** Fixed working memory is allocated before maintenance makes any SQL change. */
struct CollectionBuffers {
    std::array<WalkFrame, KEY_BITS + 1> stack{};
    std::array<Byte, LEAF_BYTES> node{};
};
struct Node {
    Hash key{}, left{}, right{};
    std::size_t length = KEY_BITS;
    Byte kind = BRANCH;
    std::uint64_t ordinal = 0;
    std::optional<AnchoredIndexRecord> record;
    std::optional<Hash> binding;
    bool leaf() const noexcept { return kind != BRANCH; }
};
Bound child_bound(const Node& parent, bool right) noexcept {
    auto key = parent.key;
    if (right) key[parent.length / 8] |= static_cast<Byte>(0x80U >> (parent.length % 8));
    return {key, parent.length + 1};
}
Hash ordered_key(OrderedMetadata domain, std::uint64_t ordinal) {
    if (domain != OrderedMetadata::arrival && domain != OrderedMetadata::active)
        corrupt("invalid ordered metadata domain");
    Hash key{};
    key[0] = static_cast<Byte>(domain);
    for (std::size_t i = 0; i < 8; ++i)
        key[i + 1] = static_cast<Byte>(ordinal >> (56 - 8 * i));
    return key;
}
Bytes encode_ordered(OrderedMetadata domain, std::uint64_t ordinal, const Hash& id) {
    const auto key = ordered_key(domain, ordinal);
    Bytes bytes(key.begin(), key.begin() + 9);
    append(bytes, id);
    return bytes;
}
Bytes encode_leaf(const AnchoredIndexRecord& entry) {
    if (block_id(entry.header) != entry.id || entry.header.height == 0)
        corrupt("invalid metadata leaf identity");
    Bytes bytes{LEAF};
    bytes.reserve(LEAF_BYTES);
    append(bytes, entry.id);
    append(bytes, encode_header(entry.header));
    append(bytes, entry.body_hash);
    append(bytes, entry.work);
    append(bytes, entry.undo_hash);
    const auto items = static_cast<std::uint64_t>(entry.undo_items);
    for (unsigned i = 0; i < 8; ++i) bytes.push_back(static_cast<Byte>(items >> (8 * i)));
    return bytes;
}
Node decode_node(const Hash& id, std::span<const Byte> bytes, const Bound& bound) {
    if (bytes.empty() || tagged_hash(NODE_TAG, bytes) != id)
        corrupt("metadata node content hash mismatch");
    Node node;
    node.kind = bytes.front();
    if (bytes.front() == LEAF && bytes.size() == LEAF_BYTES) {
        node.key = fixed<HASH_BYTES>(bytes.subspan(1, HASH_BYTES));
        bytes = bytes.subspan(1 + HASH_BYTES);
        const auto header_bytes = bytes.first(BLOCK_HEADER_BYTES);
        const auto header = decode_header(header_bytes);
        bytes = bytes.subspan(BLOCK_HEADER_BYTES);
        const auto body = fixed<HASH_BYTES>(bytes.first(HASH_BYTES));
        const auto work = fixed<Work{}.size()>(bytes.subspan(HASH_BYTES, Work{}.size()));
        const auto undo = fixed<HASH_BYTES>(bytes.subspan(HASH_BYTES + Work{}.size(), HASH_BYTES));
        std::uint64_t items = 0;
        for (std::size_t i = 0; i < 8; ++i) items |= std::uint64_t{bytes[bytes.size() - 8 + i]} << (8 * i);
        // The strict fixed-width decoder consumes the canonical header bytes.
        // Hash those bytes directly so collection never allocates an encoding.
        if (tagged_hash("CupidCoin/block/v1", header_bytes) != node.key || header.height == 0 ||
            items > std::numeric_limits<std::size_t>::max())
            corrupt("invalid authenticated metadata leaf");
        node.record = AnchoredIndexRecord{node.key, header, body, work, undo, static_cast<std::size_t>(items)};
    } else if ((node.kind == static_cast<Byte>(OrderedMetadata::arrival) ||
                node.kind == static_cast<Byte>(OrderedMetadata::active)) && bytes.size() == ORDERED_BYTES) {
        for (std::size_t i = 0; i < 8; ++i) node.ordinal = (node.ordinal << 8) | bytes[i + 1];
        node.key = ordered_key(static_cast<OrderedMetadata>(node.kind), node.ordinal);
        node.binding = fixed<HASH_BYTES>(bytes.last(HASH_BYTES));
    } else if (bytes.front() == BRANCH && bytes.size() == BRANCH_BYTES) {
        node.length = static_cast<std::size_t>(bytes[1]) | (static_cast<std::size_t>(bytes[2]) << 8);
        node.key = fixed<HASH_BYTES>(bytes.subspan(3, HASH_BYTES));
        node.left = fixed<HASH_BYTES>(bytes.subspan(3 + HASH_BYTES, HASH_BYTES));
        node.right = fixed<HASH_BYTES>(bytes.last(HASH_BYTES));
        if (node.length >= KEY_BITS || prefix(node.key, node.length) != node.key ||
            is_zero(node.left) || is_zero(node.right) || node.left == node.right)
            corrupt("invalid authenticated metadata branch");
    } else corrupt("invalid metadata node encoding");
    if (node.length < bound.length || common(node.key, bound.key, bound.length) != bound.length)
        corrupt("metadata node violates authenticated prefix");
    return node;
}
} // namespace

struct MetadataLeaseIdentity {};

struct ChainMetadataIndex::Impl {
    std::unique_ptr<sqlite3, Close> database;
    Statement read, write, remove;
    bool writing = false, failed = false;
    bool preparing = false, private_build = false, collecting = false;
    std::size_t readers = 0, paths = 0;
    const std::shared_ptr<const MetadataLeaseIdentity> identity = std::make_shared<MetadataLeaseIdentity>();
    std::vector<std::weak_ptr<const MetadataLease>> leases;

    struct Reader {
        Impl& state;
        explicit Reader(Impl& value) : state(value) {
            if (state.collecting || state.readers == std::numeric_limits<std::size_t>::max())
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
    Node collection_node(const Hash& id, const Bound& bound, CollectionBuffers& buffers) {
        auto* statement = read.get();
        bind_blob(db(), statement, 1, id);
        if (sqlite3_step(statement) != SQLITE_ROW || sqlite3_column_type(statement, 0) != SQLITE_BLOB)
            corrupt("collected metadata node is missing");
        const auto size = sqlite3_column_bytes(statement, 0);
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(statement, 0));
        if (!data || size < 0 || static_cast<std::size_t>(size) > buffers.node.size())
            corrupt("collected metadata node length is invalid");
        std::copy_n(data, static_cast<std::size_t>(size), buffers.node.begin());
        if (sqlite3_step(statement) != SQLITE_DONE) sql_error(db(), "finish collected metadata lookup");
        reset(db(), statement);
        return decode_node(id, std::span<const Byte>(buffers.node).first(static_cast<std::size_t>(size)), bound);
    }
    template<class Visit>
    void walk(const TreeDescriptor& descriptor, CollectionBuffers& buffers, const Visit& visit) {
        std::size_t pending = 0;
        std::uint64_t leaves = 0, nodes = 0;
        if (!is_zero(descriptor.root)) buffers.stack[pending++] = {descriptor.root, {}};
        while (pending != 0) {
            const auto frame = buffers.stack[--pending];
            const auto value = collection_node(frame.root, frame.bound, buffers);
            if (nodes == std::numeric_limits<std::uint64_t>::max())
                corrupt("metadata collection node count overflows");
            ++nodes;
            visit(frame.root);
            if (value.leaf()) {
                if (value.kind != descriptor.kind || leaves >= descriptor.leaves)
                    corrupt("metadata collection leaf domain or count differs");
                if (descriptor.kind == LEAF) {
                    if (!value.record) corrupt("metadata collection entry is missing");
                } else if (!value.binding || value.ordinal != leaves ||
                           (descriptor.kind == static_cast<Byte>(OrderedMetadata::active) && leaves == 0 &&
                            *value.binding != descriptor.genesis)) {
                    corrupt("metadata collection ordinal or genesis differs");
                }
                ++leaves;
            } else {
                if (pending + 2 > buffers.stack.size())
                    corrupt("metadata collection traversal exceeds key width");
                buffers.stack[pending++] = {value.right, child_bound(value, true)};
                buffers.stack[pending++] = {value.left, child_bound(value, false)};
            }
        }
        if (leaves != descriptor.leaves ||
            (leaves != 0 && (leaves > std::numeric_limits<std::uint64_t>::max() / 2 + 1 ||
                             nodes != (leaves - 1) * 2 + 1)) ||
            (leaves == 0 && nodes != 0))
            corrupt("metadata collection tree is incomplete");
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

ChainMetadataIndex::ChainMetadataIndex() : impl_(std::make_unique<Impl>()) {}
ChainMetadataIndex::~ChainMetadataIndex() = default;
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

void ChainMetadataIndex::require_usable() const {
    if (impl_->collecting) throw Error("metadata collection excludes other index operations");
    impl_->check();
}
void ChainMetadataIndex::invalidate() noexcept { impl_->invalidate(); }
ChainMetadataIndex::Preparation ChainMetadataIndex::prepare(bool private_build) {
    auto& state = *impl_;
    if (state.preparing || state.writing || state.readers != 0 || state.collecting ||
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
    if (!state.preparing || state.writing || state.readers != 0 || state.collecting)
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
    if (!impl_->preparing || !impl_->private_build || published_once_ || impl_->collecting)
        throw Error("raw metadata roots require an exclusive private builder");
    impl_->check();
}
void ChainMetadataIndex::publish(const MetadataLeasePtr& lease) noexcept {
    // Only Preparation exposes publication. Its lifetime excludes collection,
    // and pin() completed all allocation and registration before persistence.
    if (!lease || lease->identity_ != impl_->identity || !impl_->preparing ||
        impl_->writing || impl_->collecting)
        std::terminate();
    published_ = lease->snapshot();
    published_genesis_ = lease->genesis();
    published_once_ = true;
}
void ChainMetadataIndex::require_collectable() const {
    const auto& state = *impl_;
    if (state.preparing || state.private_build || state.writing || state.readers != 0 ||
        state.paths != 0 || state.collecting || !published_once_)
        throw Error("metadata collection requires an idle published index");
    state.check();
}
void ChainMetadataIndex::begin() {
    auto& state = *impl_;
    if (!state.preparing || state.writing || state.readers != 0 || state.collecting)
        throw Error("metadata writer requires exclusive preparation");
    try {
        state.check();
        execute(state.db(), "BEGIN IMMEDIATE");
        state.writing = true;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::insert(const Hash& root, const AnchoredIndexRecord& entry, bool private_build) {
    auto& state = *impl_;
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting ||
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
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting ||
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
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting)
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
    if (!state.preparing || !state.writing || state.readers != 0 || state.collecting)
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
    int cache = 0, writes = 0, unused = 0;
    if (page_size == 0 || pages > std::numeric_limits<std::uint64_t>::max() / page_size ||
        sqlite3_db_status(state.db(), SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) != SQLITE_OK ||
        sqlite3_db_status(state.db(), SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) != SQLITE_OK ||
        cache < 0 || writes < 0)
        corrupt("cannot measure metadata index");
    const auto live = static_cast<std::size_t>(std::ranges::count_if(state.leases,
        [](const auto& lease) { return !lease.expired(); }));
    return {pages * page_size, static_cast<std::size_t>(cache), static_cast<std::size_t>(writes),
            number(state.db(), "SELECT count(*) FROM metadata_nodes"), live, state.leases.size(), state.leases.capacity()};
}
} // namespace cupid::detail
