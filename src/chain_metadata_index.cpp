// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "chain_metadata_index.hpp"
#include "cupid/crypto.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <limits>

namespace cupid::detail {
namespace {
constexpr std::size_t HASH_BYTES = Hash{}.size(), KEY_BITS = HASH_BYTES * 8;
constexpr std::size_t LEAF_BYTES = 1 + HASH_BYTES + BLOCK_HEADER_BYTES + HASH_BYTES +
                                   Work{}.size() + HASH_BYTES + 8;
constexpr std::size_t BRANCH_BYTES = 3 + 3 * HASH_BYTES;
constexpr std::size_t ORDERED_BYTES = 1 + 8 + HASH_BYTES;
constexpr std::string_view NODE_TAG = "CupidCoin/entry-index-node/v1";
constexpr Byte LEAF = 0, BRANCH = 1;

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
Statement prepare(sqlite3* db, const char* sql) {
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
    const auto query = prepare(db, sql);
    if (sqlite3_step(query.get()) != SQLITE_ROW || sqlite3_column_type(query.get(), 0) != SQLITE_INTEGER)
        sql_error(db, "read metadata index setting");
    const auto result = sqlite3_column_int64(query.get(), 0);
    if (result < 0 || sqlite3_step(query.get()) != SQLITE_DONE)
        sql_error(db, "invalid metadata index setting");
    return static_cast<std::uint64_t>(result);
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
        const auto header = decode_header(bytes.first(BLOCK_HEADER_BYTES));
        bytes = bytes.subspan(BLOCK_HEADER_BYTES);
        const auto body = fixed<HASH_BYTES>(bytes.first(HASH_BYTES));
        const auto work = fixed<Work{}.size()>(bytes.subspan(HASH_BYTES, Work{}.size()));
        const auto undo = fixed<HASH_BYTES>(bytes.subspan(HASH_BYTES + Work{}.size(), HASH_BYTES));
        std::uint64_t items = 0;
        for (std::size_t i = 0; i < 8; ++i) items |= std::uint64_t{bytes[bytes.size() - 8 + i]} << (8 * i);
        if (block_id(header) != node.key || header.height == 0 ||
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

struct ChainMetadataIndex::Impl {
    std::unique_ptr<sqlite3, Close> database;
    Statement read, write, remove;
    bool writing = false, failed = false;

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
                    "PRAGMA cache_spill=ON; PRAGMA mmap_size=0; PRAGMA synchronous=OFF");
        const auto cache = prepare(db, "PRAGMA cache_size");
        if (sqlite3_step(cache.get()) != SQLITE_ROW ||
            sqlite3_column_int64(cache.get(), 0) != -METADATA_INDEX_CACHE_KIB ||
            sqlite3_step(cache.get()) != SQLITE_DONE ||
            number(db, "PRAGMA temp_store") != 1 || number(db, "PRAGMA cache_spill") == 0)
            corrupt("cannot configure metadata index page cache");
        execute(db, "CREATE TABLE metadata_nodes(hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
                    "node BLOB NOT NULL CHECK(length(node) IN (57,147,349))) WITHOUT ROWID");
        static_assert(ORDERED_BYTES == 57 && BRANCH_BYTES == 147 && LEAF_BYTES == 349);
        read = prepare(db, "SELECT node FROM metadata_nodes WHERE hash=?1");
        write = prepare(db, "INSERT INTO metadata_nodes VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
        remove = prepare(db, "DELETE FROM metadata_nodes WHERE hash=?1");
        check();
    }
    sqlite3* db() const noexcept { return database.get(); }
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
void ChainMetadataIndex::require_usable() const { impl_->check(); }
void ChainMetadataIndex::invalidate() noexcept { impl_->invalidate(); }
void ChainMetadataIndex::begin() {
    auto& state = *impl_;
    try {
        state.check();
        if (state.writing) corrupt("metadata index already has a writer");
        execute(state.db(), "BEGIN IMMEDIATE");
        state.writing = true;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::insert(const Hash& root, const AnchoredIndexRecord& entry, bool private_build) {
    auto& state = *impl_;
    try {
        state.check();
        if (!state.writing || (private_build && published_once_))
            corrupt("invalid metadata index writer");
        const auto encoded = encode_leaf(entry);
        const auto result = state.add(root, entry.id, encoded, {}, private_build);
        state.check();
        return result;
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::insert_ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal,
                                        const Hash& id, bool private_build) {
    auto& state = *impl_;
    try {
        state.check();
        if (!state.writing || (private_build && published_once_)) corrupt("invalid ordered metadata writer");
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
    try {
        state.check();
        if (!state.writing) corrupt("ordered metadata removal requires a writer");
        const auto result = state.erase(root, ordered_key(domain, ordinal), static_cast<Byte>(domain), expected, {});
        state.check();
        return result;
    } catch (...) { state.invalidate(); throw; }
}
void ChainMetadataIndex::commit() {
    auto& state = *impl_;
    try {
        state.check();
        if (!state.writing) corrupt("metadata index has no writer");
        execute(state.db(), "COMMIT");
        state.writing = false;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
std::optional<AnchoredIndexRecord> ChainMetadataIndex::find(const Hash& root, const Hash& id) const {
    auto& state = *impl_;
    try {
        state.check();
        if (const auto value = state.lookup(root, id, LEAF)) return value->record;
        return std::nullopt;
    } catch (...) { state.invalidate(); throw; }
}
Hash ChainMetadataIndex::ordered(const Hash& root, OrderedMetadata domain, std::uint64_t ordinal) const {
    auto& state = *impl_;
    try {
        state.check();
        const auto value = state.lookup(root, ordered_key(domain, ordinal), static_cast<Byte>(domain));
        if (!value || !value->binding) corrupt("ordered metadata binding is absent from its authenticated root");
        return *value->binding;
    } catch (...) { state.invalidate(); throw; }
}
void ChainMetadataIndex::visit_ordered(const Hash& root, OrderedMetadata domain,
    const std::function<void(std::uint64_t, const Hash&)>& visit) const {
    auto& state = *impl_;
    bool caller_failed = false;
    try {
        state.check();
        (void)ordered_key(domain, 0);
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
MetadataIndexStats ChainMetadataIndex::stats() const {
    auto& state = *impl_;
    state.check();
    if (state.writing) corrupt("metadata statistics require an idle index");
    const auto pages = number(state.db(), "PRAGMA page_count");
    const auto page_size = number(state.db(), "PRAGMA page_size");
    int cache = 0, writes = 0, unused = 0;
    if (page_size == 0 || pages > std::numeric_limits<std::uint64_t>::max() / page_size ||
        sqlite3_db_status(state.db(), SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) != SQLITE_OK ||
        sqlite3_db_status(state.db(), SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) != SQLITE_OK ||
        cache < 0 || writes < 0)
        corrupt("cannot measure metadata index");
    return {pages * page_size, static_cast<std::size_t>(cache), static_cast<std::size_t>(writes),
            number(state.db(), "SELECT count(*) FROM metadata_nodes")};
}
} // namespace cupid::detail
