// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "owner_coin_index.hpp"
#include "chainstate_codec.hpp"
#include "cupid/crypto.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <limits>

namespace cupid::detail {
namespace {
namespace codec = chainstate_codec;
constexpr std::size_t HASH_BYTES = Hash{}.size(), OWNER_BITS = 8 * HASH_BYTES;
constexpr std::size_t KEY_BYTES = HASH_BYTES + 52, KEY_BITS = 8 * KEY_BYTES;
using Key = std::array<Byte, KEY_BYTES>;
using Value = std::array<Byte, 67>;
constexpr std::size_t LEAF_BYTES = 1 + KEY_BYTES + Value{}.size();
constexpr std::size_t BRANCH_BYTES = 3 + KEY_BYTES + 2 * HASH_BYTES;
constexpr Byte LEAF = 0, BRANCH = 1;
constexpr std::string_view NODE_TAG = "CupidCoin/owner-coin-index-node/v1";

[[noreturn]] void corrupt(const char* message) { throw CoinViewError(message); }
[[noreturn]] void sql_error(sqlite3* db, const char* action) {
    throw CoinViewError(std::string(action) + ": " + sqlite3_errmsg(db));
}
void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        sql_error(db, "owner index SQL");
}
struct Close { void operator()(sqlite3* db) const noexcept { sqlite3_close(db); } };
struct Finalize { void operator()(sqlite3_stmt* stmt) const noexcept { sqlite3_finalize(stmt); } };
using Statement = std::unique_ptr<sqlite3_stmt, Finalize>;
Statement prepare_sql(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    const auto status = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    Statement owned(stmt);
    if (status != SQLITE_OK) sql_error(db, "prepare owner index");
    return owned;
}
void bind_blob(sqlite3* db, sqlite3_stmt* stmt, int column, std::span<const Byte> value) {
    if (sqlite3_bind_blob(stmt, column, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
        sql_error(db, "bind owner index");
}
void reset(sqlite3* db, sqlite3_stmt* stmt) {
    if (sqlite3_reset(stmt) != SQLITE_OK || sqlite3_clear_bindings(stmt) != SQLITE_OK)
        sql_error(db, "reset owner index");
}
sqlite3_int64 number(sqlite3* db, const char* sql) {
    const auto query = prepare_sql(db, sql);
    if (sqlite3_step(query.get()) != SQLITE_ROW || sqlite3_column_type(query.get(), 0) != SQLITE_INTEGER)
        sql_error(db, "read owner index setting");
    const auto result = sqlite3_column_int64(query.get(), 0);
    if (sqlite3_step(query.get()) != SQLITE_DONE) sql_error(db, "finish owner index setting");
    return result;
}
template<std::size_t N>
std::array<Byte, N> fixed(std::span<const Byte> bytes) {
    if (bytes.size() != N) corrupt("invalid owner node field");
    std::array<Byte, N> result{};
    std::copy(bytes.begin(), bytes.end(), result.begin());
    return result;
}
bool bit(const Key& key, std::size_t position) noexcept {
    return (key[position / 8] & (0x80U >> (position % 8))) != 0;
}
std::size_t common(const Key& left, const Key& right, std::size_t limit) noexcept {
    std::size_t position = 0;
    while (position + 8 <= limit && left[position / 8] == right[position / 8]) position += 8;
    while (position < limit && bit(left, position) == bit(right, position)) ++position;
    return position;
}
Key prefix(Key key, std::size_t length) noexcept {
    if (length == KEY_BITS) return key;
    const auto byte = length / 8;
    key[byte] = static_cast<Byte>(key[byte] & (0xffU << (8 - length % 8)));
    std::fill(key.begin() + static_cast<std::ptrdiff_t>(byte + 1), key.end(), Byte{0});
    return key;
}
Key owner_key(const Hash& owner) noexcept {
    Key key{};
    std::copy(owner.begin(), owner.end(), key.begin());
    return key;
}
Key coin_key(const OutPoint& point, const Coin& coin) {
    // OutPoint order agrees with byte order because every valid output index
    // occupies only the first byte of its four-byte little-endian encoding.
    static_assert(MAX_OUTPUTS <= 256);
    auto key = owner_key(coin.output.owner);
    const auto bytes = codec::outpoint(point);
    (void)codec::outpoint(bytes);
    std::copy(bytes.begin(), bytes.end(), key.begin() + HASH_BYTES);
    return key;
}
Value coin_value(const Coin& coin) {
    const auto bytes = codec::coin(coin);
    (void)codec::coin(bytes);
    return fixed<Value{}.size()>(bytes);
}
struct Bound { Key key{}; std::size_t length = 0; };
struct Node {
    Key key{};
    std::size_t length = KEY_BITS;
    Value value{};
    Hash left{}, right{};
    bool leaf() const noexcept { return length == KEY_BITS; }
};
Bound child_bound(const Node& parent, bool right) noexcept {
    auto key = parent.key;
    if (right) key[parent.length / 8] |= static_cast<Byte>(0x80U >> (parent.length % 8));
    return {key, parent.length + 1};
}
Node decode(const Hash& id, std::span<const Byte> bytes, const Bound& bound) {
    if (is_zero(id) || bytes.empty() || tagged_hash(NODE_TAG, bytes) != id)
        corrupt("owner node content hash mismatch");
    Node node;
    if (bytes.front() == LEAF && bytes.size() == LEAF_BYTES) {
        node.key = fixed<KEY_BYTES>(bytes.subspan(1, KEY_BYTES));
        node.value = fixed<Value{}.size()>(bytes.last(Value{}.size()));
        (void)codec::outpoint(std::span(node.key).subspan(HASH_BYTES));
        const auto coin = codec::coin(node.value);
        if (!std::equal(coin.output.owner.begin(), coin.output.owner.end(), node.key.begin()))
            corrupt("owner leaf key disagrees with its coin");
    } else if (bytes.front() == BRANCH && bytes.size() == BRANCH_BYTES) {
        node.length = static_cast<std::size_t>(bytes[1]) | (static_cast<std::size_t>(bytes[2]) << 8);
        node.key = fixed<KEY_BYTES>(bytes.subspan(3, KEY_BYTES));
        node.left = fixed<HASH_BYTES>(bytes.subspan(3 + KEY_BYTES, HASH_BYTES));
        node.right = fixed<HASH_BYTES>(bytes.last(HASH_BYTES));
        if (node.length >= KEY_BITS || prefix(node.key, node.length) != node.key ||
            is_zero(node.left) || is_zero(node.right) || node.left == node.right)
            corrupt("noncanonical owner branch");
    } else corrupt("invalid owner node encoding");
    if (node.length < bound.length || common(node.key, bound.key, bound.length) != bound.length)
        corrupt("owner node violates its authenticated prefix");
    return node;
}
} // namespace

struct OwnerCoinIndex::Impl {
    struct Snapshot { Hash root{}, tip{}, primary{}; std::size_t coins = 0; };
    std::unique_ptr<sqlite3, Close> database;
    Statement read, write, remove;
    Snapshot published, pending;
    bool writing = false, failed = false, built = false, ready = false;

    Impl() {
        if (sqlite3_compileoption_used("TEMP_STORE=3"))
            corrupt("owner index requires file-backed temporary storage");
        sqlite3* handle = nullptr;
        const auto status = sqlite3_open_v2("", &handle, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                          SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_FULLMUTEX, nullptr);
        database.reset(handle);
        if (status != SQLITE_OK) corrupt("cannot open owner index workspace");
        sqlite3_limit(db(), SQLITE_LIMIT_LENGTH, 4096);
        if (sqlite3_db_config(db(), SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
            sql_error(db(), "configure owner index");
        execute(db(), "PRAGMA trusted_schema=OFF; PRAGMA temp_store=FILE; PRAGMA cache_size=-1024;"
                      "PRAGMA cache_spill=ON; PRAGMA mmap_size=0; PRAGMA synchronous=OFF");
        if (number(db(), "PRAGMA cache_size") != -OWNER_INDEX_CACHE_KIB ||
            number(db(), "PRAGMA temp_store") != 1 || number(db(), "PRAGMA cache_spill") <= 0)
            corrupt("cannot configure owner index page cache");
        static_assert(LEAF_BYTES == 168 && BRANCH_BYTES == 199);
        execute(db(), "CREATE TABLE owner_nodes(hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
                      "node BLOB NOT NULL CHECK(length(node) IN (168,199))) WITHOUT ROWID");
        read = prepare_sql(db(), "SELECT node FROM owner_nodes WHERE hash=?1");
        write = prepare_sql(db(), "INSERT INTO owner_nodes VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
        remove = prepare_sql(db(), "DELETE FROM owner_nodes WHERE hash=?1");
        check();
    }
    sqlite3* db() const noexcept { return database.get(); }
    void check() const {
        if (failed || (sqlite3_get_autocommit(db()) == 0) != writing ||
            sqlite3_txn_state(db(), "main") != (writing ? SQLITE_TXN_WRITE : SQLITE_TXN_NONE))
            corrupt("owner index is unavailable; reopen the node");
    }
    void invalidate() noexcept {
        failed = true;
        sqlite3_reset(read.get());
        sqlite3_reset(write.get());
        sqlite3_reset(remove.get());
        if (sqlite3_get_autocommit(db()) == 0) sqlite3_exec(db(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void begin() {
        check();
        if (writing) corrupt("owner index already has a writer");
        execute(db(), "BEGIN IMMEDIATE");
        writing = true;
        check();
    }
    void commit() {
        check();
        if (!writing) corrupt("owner index has no writer");
        execute(db(), "COMMIT");
        writing = false;
        check();
    }
    void source(const Hash& tip, const Hash& primary) const {
        check();
        if (!built || published.tip != tip || published.primary != primary)
            corrupt("owner index does not match the selected primary root");
    }
    Bytes bytes(const Hash& id) {
        auto* stmt = read.get();
        bind_blob(db(), stmt, 1, id);
        if (sqlite3_step(stmt) != SQLITE_ROW || sqlite3_column_type(stmt, 0) != SQLITE_BLOB)
            corrupt("authenticated owner node is missing");
        const auto size = sqlite3_column_bytes(stmt, 0);
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(stmt, 0));
        if (!data || (size != static_cast<int>(LEAF_BYTES) && size != static_cast<int>(BRANCH_BYTES)))
            corrupt("invalid stored owner node length");
        Bytes result(data, data + size);
        if (sqlite3_step(stmt) != SQLITE_DONE) sql_error(db(), "finish owner node lookup");
        reset(db(), stmt);
        return result;
    }
    Node node(const Hash& id, const Bound& bound) {
        // Keep external charge/consumer callbacks outside this failure boundary.
        try { check(); return decode(id, bytes(id), bound); }
        catch (...) { invalidate(); throw; }
    }
    Hash emit(std::span<const Byte> bytes_to_store) {
        const auto id = tagged_hash(NODE_TAG, bytes_to_store);
        if (is_zero(id)) corrupt("owner node collides with empty root");
        auto* stmt = write.get();
        bind_blob(db(), stmt, 1, id);
        bind_blob(db(), stmt, 2, bytes_to_store);
        if (sqlite3_step(stmt) != SQLITE_DONE) sql_error(db(), "insert owner node");
        reset(db(), stmt);
        if (!std::ranges::equal(bytes(id), bytes_to_store)) corrupt("stored owner node differs from prepared bytes");
        return id;
    }
    Hash leaf(const Key& key, const Value& value) {
        std::array<Byte, LEAF_BYTES> encoded{};
        encoded.front() = LEAF;
        std::copy(key.begin(), key.end(), encoded.begin() + 1);
        std::copy(value.begin(), value.end(), encoded.begin() + 1 + KEY_BYTES);
        return emit(encoded);
    }
    Hash branch(const Key& key, std::size_t length, const Hash& left, const Hash& right) {
        if (is_zero(left)) return right;
        if (is_zero(right)) return left;
        if (left == right || length >= KEY_BITS) corrupt("invalid owner branch construction");
        std::array<Byte, BRANCH_BYTES> encoded{};
        encoded.front() = BRANCH;
        encoded[1] = static_cast<Byte>(length);
        encoded[2] = static_cast<Byte>(length >> 8);
        const auto key_prefix = prefix(key, length);
        std::copy(key_prefix.begin(), key_prefix.end(), encoded.begin() + 3);
        std::copy(left.begin(), left.end(), encoded.begin() + 3 + KEY_BYTES);
        std::copy(right.begin(), right.end(), encoded.end() - HASH_BYTES);
        return emit(encoded);
    }
    Hash change(const Hash& root, const Bound& bound, const Key& key,
                const std::optional<Value>& before, const std::optional<Value>& after, bool private_build) {
        if (is_zero(root)) {
            if (before || !after) corrupt("owner delta removes an absent key");
            return leaf(key, *after);
        }
        const auto old = node(root, bound);
        const auto length = common(old.key, key, old.length);
        Hash next{};
        if (length < old.length) {
            if (before || !after) corrupt("owner delta removes an absent key");
            const auto added = leaf(key, *after);
            return bit(key, length) ? branch(key, length, root, added) : branch(key, length, added, root);
        }
        if (old.leaf()) {
            if (before != std::optional<Value>(old.value))
                corrupt("owner delta disagrees with the authenticated previous coin");
            if (after) next = leaf(key, *after);
        } else {
            const bool right = bit(key, old.length);
            const auto changed = change(right ? old.right : old.left, child_bound(old, right),
                                        key, before, after, private_build);
            if (is_zero(changed)) (void)node(right ? old.left : old.right, child_bound(old, !right));
            next = branch(old.key, old.length, right ? old.left : changed, right ? changed : old.right);
        }
        // During startup no root is published. Reclaim replaced path nodes so
        // the completed build occupies exactly one compact tree on disk.
        if (private_build && next != root) {
            bind_blob(db(), remove.get(), 1, root);
            if (sqlite3_step(remove.get()) != SQLITE_DONE || sqlite3_changes64(db()) != 1)
                sql_error(db(), "remove superseded private owner node");
            reset(db(), remove.get());
        }
        return next;
    }
    void add(const OutPoint& point, const Coin& coin, bool private_build) {
        if (pending.coins == std::numeric_limits<std::size_t>::max()) corrupt("owner coin count overflow");
        pending.root = change(pending.root, {}, coin_key(point, coin), std::nullopt, coin_value(coin), private_build);
        ++pending.coins;
    }
    void erase(const OutPoint& point, const Coin& coin) {
        if (pending.coins == 0) corrupt("owner coin count underflow");
        pending.root = change(pending.root, {}, coin_key(point, coin), coin_value(coin), std::nullopt, false);
        --pending.coins;
    }
    bool visit(const Hash& root, const Bound& bound, const Key& owner,
               const std::function<bool(const OutPoint&, const Coin&)>& consume,
               const std::function<void()>& charge) {
        if (is_zero(root)) return true;
        if (charge) charge();
        const auto current = node(root, bound);
        const auto owner_prefix = std::min(current.length, OWNER_BITS);
        if (common(current.key, owner, owner_prefix) != owner_prefix) return true;
        if (current.leaf())
            return consume(codec::outpoint(std::span(current.key).subspan(HASH_BYTES)), codec::coin(current.value));
        if (current.length < OWNER_BITS) {
            const bool right = bit(owner, current.length);
            return visit(right ? current.right : current.left, child_bound(current, right), owner, consume, charge);
        }
        return visit(current.left, child_bound(current, false), owner, consume, charge) &&
               visit(current.right, child_bound(current, true), owner, consume, charge);
    }
};

OwnerCoinIndex::OwnerCoinIndex() : impl_(std::make_unique<Impl>()) {}
OwnerCoinIndex::~OwnerCoinIndex() = default;
void OwnerCoinIndex::build(const Hash& tip, const Hash& primary, const CoinSource& source) {
    auto& state = *impl_;
    try {
        if (state.built || state.ready) corrupt("owner index was already built");
        state.begin();
        const auto count = source([&](const OutPoint& point, const Coin& coin) {
            state.add(point, coin, true);
            if (state.pending.coins % OWNER_INDEX_BUILD_BATCH == 0) { state.commit(); state.begin(); }
        });
        if (state.pending.coins != count) corrupt("owner build disagrees with independently counted primary coins");
        state.pending.tip = tip;
        state.pending.primary = primary;
        state.commit();
        state.ready = true;
        publish();
        state.built = true;
    } catch (...) { state.invalidate(); throw; }
}
void OwnerCoinIndex::prepare(const Hash& old_tip, const Hash& old_primary,
                            const Hash& tip, const Hash& primary, const DeltaSource& source) {
    auto& state = *impl_;
    try {
        state.source(old_tip, old_primary);
        if (state.ready) corrupt("owner index has an unpublished preparation");
        state.pending = state.published;
        state.begin();
        source([&](const LedgerDelta& delta, bool reverse) {
            for (const auto& [point, coin] : reverse ? delta.created : delta.spent) state.erase(point, coin);
            for (const auto& [point, coin] : reverse ? delta.spent : delta.created) state.add(point, coin, false);
        });
        state.pending.tip = tip;
        state.pending.primary = primary;
        state.commit();
        state.ready = true;
    } catch (...) { state.invalidate(); throw; }
}
void OwnerCoinIndex::publish() noexcept {
    auto& state = *impl_;
    if (state.ready) { state.published = state.pending; state.ready = false; }
}
bool OwnerCoinIndex::visit(const Hash& tip, const Hash& primary, std::size_t coins, const Hash& owner,
                          const std::function<bool(const OutPoint&, const Coin&)>& consume,
                          const std::function<void()>& charge) const {
    auto& state = *impl_;
    state.source(tip, primary);
    if (coins != state.published.coins) corrupt("owner index cardinality differs from selected state");
    return state.visit(state.published.root, {}, owner_key(owner), consume, charge);
}
void OwnerCoinIndex::require_usable() const {
    try { impl_->check(); }
    catch (...) { impl_->invalidate(); throw; }
}
OwnerIndexStats OwnerCoinIndex::stats() const {
    auto& state = *impl_;
    state.check();
    if (state.writing) corrupt("owner statistics require an idle connection");
    const auto pages = number(state.db(), "PRAGMA page_count"), page_size = number(state.db(), "PRAGMA page_size");
    const auto nodes = number(state.db(), "SELECT count(*) FROM owner_nodes");
    int cache = 0, writes = 0, unused = 0;
    if (pages < 0 || page_size <= 0 || nodes < 0 ||
        static_cast<std::uint64_t>(pages) > std::numeric_limits<std::uint64_t>::max() / static_cast<std::uint64_t>(page_size) ||
        sqlite3_db_status(state.db(), SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) != SQLITE_OK ||
        sqlite3_db_status(state.db(), SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) != SQLITE_OK || cache < 0 || writes < 0)
        corrupt("cannot measure owner index workspace");
    return {state.published.coins, static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page_size),
            static_cast<std::size_t>(cache), static_cast<std::size_t>(writes), static_cast<std::uint64_t>(nodes)};
}
} // namespace cupid::detail
