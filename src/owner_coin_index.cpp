// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "owner_coin_index.hpp"
#include "chainstate_codec.hpp"
#include "cupid/crypto.hpp"
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
#include "private_index_collection_timing.hpp"
#endif
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
#include "startup_timing.hpp"
#endif
#include <sqlite3.h>
#include <algorithm>
#include <limits>
#include <new>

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

/** Only the node-byte copy can raise this tag. An allocation failure while
 * reporting an SQL or authentication error must still invalidate the index. */
struct RetryableReadAllocation : std::bad_alloc {};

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
bool exact_changes(sqlite3* db, sqlite3_int64 before, sqlite3_int64 expected) noexcept {
    const auto after = sqlite3_total_changes64(db);
    return before >= 0 && expected >= 0 && after >= before && after - before == expected;
}
struct FlagGuard {
    bool& flag;
    explicit FlagGuard(bool& value) noexcept : flag(value) { flag = true; }
    ~FlagGuard() { flag = false; }
    FlagGuard(const FlagGuard&) = delete;
    FlagGuard& operator=(const FlagGuard&) = delete;
};
struct ReaderGuard {
    std::size_t& readers;
    explicit ReaderGuard(std::size_t& value) : readers(value) {
        if (readers == std::numeric_limits<std::size_t>::max()) corrupt("owner reader count overflow");
        ++readers;
    }
    ~ReaderGuard() { --readers; }
    ReaderGuard(const ReaderGuard&) = delete;
    ReaderGuard& operator=(const ReaderGuard&) = delete;
};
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
    struct Snapshot {
        Hash root{}, tip{}, primary{};
        std::size_t coins = 0;
        bool operator==(const Snapshot&) const = default;
    };
    std::unique_ptr<sqlite3, Close> database;
    Statement read, write, remove;
    Snapshot published, pending;
    bool writing = false, failed = false, built = false, ready = false;
    bool preparing = false, collecting = false, collection_reads_retryable = false;
    std::size_t readers = 0;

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
    bool rollback_collection() noexcept {
        bool clean = true;
        for (auto* statement : {read.get(), write.get(), remove.get()}) {
            if (sqlite3_reset(statement) != SQLITE_OK) clean = false;
            if (sqlite3_clear_bindings(statement) != SQLITE_OK) clean = false;
        }
        if (sqlite3_get_autocommit(db()) == 0 &&
            sqlite3_exec(db(), "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK) clean = false;
        if (sqlite3_get_autocommit(db()) == 0 || sqlite3_txn_state(db(), nullptr) != SQLITE_TXN_NONE) clean = false;
        if (clean) writing = false;
        return clean;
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
    struct Space { std::uint64_t file, reusable; int auto_vacuum; };
    Space space() const {
        const auto pages = number(db(), "PRAGMA main.page_count");
        const auto page_size = number(db(), "PRAGMA main.page_size");
        const auto free = number(db(), "PRAGMA main.freelist_count");
        const auto vacuum = number(db(), "PRAGMA main.auto_vacuum");
        if (pages < 0 || page_size <= 0 || free < 0 || free > pages || vacuum < 0 || vacuum > 2 ||
            static_cast<std::uint64_t>(pages) > std::numeric_limits<std::uint64_t>::max() /
                                               static_cast<std::uint64_t>(page_size))
            corrupt("invalid owner page accounting");
        return {static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page_size),
                static_cast<std::uint64_t>(free) * static_cast<std::uint64_t>(page_size),
                static_cast<int>(vacuum)};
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
        Bytes result;
        try { result.assign(data, data + size); }
        catch (const std::bad_alloc&) {
            if (collecting && collection_reads_retryable) throw RetryableReadAllocation{};
            throw;
        }
        if (sqlite3_step(stmt) != SQLITE_DONE) sql_error(db(), "finish owner node lookup");
        reset(db(), stmt);
        return result;
    }
    Node node(const Hash& id, const Bound& bound) {
        // Keep external charge/consumer callbacks outside this failure boundary.
        try { check(); return decode(id, bytes(id), bound); }
        catch (const RetryableReadAllocation&) { throw; }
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
    struct TreeSize {
        std::uint64_t nodes = 0, coins = 0;
        bool operator==(const TreeSize&) const = default;
    };
    template<class Visitor> TreeSize walk(const Hash& root, const Visitor& visit) {
        TreeSize size;
        if (is_zero(root)) return size;
        struct Frame { Hash id; Bound bound; };
        // Each child adds a prefix bit. The pending sibling stack therefore
        // depends on key width, not the number of coins or obsolete paths.
        std::array<Frame, KEY_BITS + 1> stack{};
        std::size_t used = 1;
        stack[0] = {root, {}};
        while (used != 0) {
            const auto frame = stack[--used];
            const auto current = node(frame.id, frame.bound);
            if (size.nodes == std::numeric_limits<std::uint64_t>::max())
                corrupt("owner collection node count overflow");
            ++size.nodes;
            visit(frame.id, current);
            if (current.leaf()) {
                if (size.coins == std::numeric_limits<std::uint64_t>::max())
                    corrupt("owner collection coin count overflow");
                ++size.coins;
            } else {
                if (used > stack.size() - 2) corrupt("owner collection traversal exceeds key width");
                stack[used++] = {current.right, child_bound(current, true)};
                stack[used++] = {current.left, child_bound(current, false)};
            }
        }
        return size;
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

OwnerCoinIndex::OwnerCoinIndex() : impl_(std::make_unique<Impl>()) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::register_workspace(startup_timing::Workspace::owner, impl_->db());
#endif
}
OwnerCoinIndex::~OwnerCoinIndex() {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::unregister_workspace(startup_timing::Workspace::owner, impl_->db());
#endif
}
void OwnerCoinIndex::build(const Hash& tip, const Hash& primary, const CoinSource& source) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::PhaseScope timing(startup_timing::Phase::owner_build);
#endif
    auto& state = *impl_;
    if (state.preparing || state.collecting || state.readers != 0)
        corrupt("owner build requires no active operation");
    const FlagGuard preparing(state.preparing);
    try {
        if (state.built || state.ready) corrupt("owner index was already built");
        state.begin();
        const auto count = source([&](const OutPoint& point, const Coin& coin) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
            startup_timing::PhaseScope insertion(startup_timing::Phase::owner_build);
#endif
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
    if (state.preparing || state.collecting || state.readers != 0)
        corrupt("owner preparation requires no active operation");
    const FlagGuard preparing(state.preparing);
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
    if (state.collecting) corrupt("owner query cannot run during collection");
    state.source(tip, primary);
    if (coins != state.published.coins) corrupt("owner index cardinality differs from selected state");
    const ReaderGuard reader(state.readers);
    return state.visit(state.published.root, {}, owner_key(owner), consume, charge);
}
void OwnerCoinIndex::require_usable() const {
    try { impl_->check(); }
    catch (...) { impl_->invalidate(); throw; }
}
void OwnerCoinIndex::require_collectable() const {
    const auto& state = *impl_;
    // Check activity before transaction bookkeeping: SQLite callbacks can run
    // while BEGIN or COMMIT is changing the connection's transaction state.
    if (state.preparing || state.writing || state.ready || state.readers != 0 || state.collecting || !state.built)
        corrupt("owner collection requires an idle built index");
    require_usable();
}
Hash OwnerCoinIndex::verified_root(const Hash& tip, const Hash& primary, std::size_t coins,
                                   const CoinView& selected) const {
    auto& state = *impl_;
    require_collectable();
    state.source(tip, primary);
    const auto snapshot = state.published;
    if (snapshot.coins != coins) corrupt("owner index cardinality differs from selected state");
    const ReaderGuard reader(state.readers);
    const auto size = state.walk(snapshot.root, [&](const Hash&, const Node& node) {
        if (!node.leaf()) return;
        const auto point = codec::outpoint(std::span(node.key).subspan(HASH_BYTES));
        const auto coin = codec::coin(node.value);
        if (selected.coin(point) != std::optional<Coin>(coin)) {
            state.invalidate();
            corrupt("owner index coin differs from authenticated selected state");
        }
    });
    if (size.coins != coins || snapshot != state.published) {
        state.invalidate();
        corrupt("owner index coverage differs from selected state");
    }
    return snapshot.root;
}
IndexCollectionReport OwnerCoinIndex::collect(const Hash& tip, const Hash& primary, std::size_t coins) {
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
    private_index_timing::CollectorScope timing(private_index_timing::Index::owner);
#endif
    auto& state = *impl_;
    require_collectable();
    state.source(tip, primary);
    if (coins != state.published.coins) corrupt("owner index cardinality differs from selected state");
    const FlagGuard collecting(state.collecting);
    const FlagGuard retryable_reads(state.collection_reads_retryable);
    const auto snapshot = state.published;
    try {
        const auto before = state.space();
        if (number(state.db(), "PRAGMA temp_store") != 1)
            corrupt("owner collection requires file-backed temporary storage");
        execute(state.db(), "PRAGMA temp.cache_size=-1024; PRAGMA temp.cache_spill=ON");
        if (number(state.db(), "PRAGMA temp.cache_size") != -OWNER_INDEX_CACHE_KIB ||
            number(state.db(), "PRAGMA temp.cache_spill") <= 0)
            corrupt("cannot configure owner collection page cache");
        state.begin();
        execute(state.db(), "CREATE TEMP TABLE owner_gc_marks("
                            "hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48)) WITHOUT ROWID");
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.next(private_index_timing::Phase::mark);
#endif
        const auto changes_before_mark = sqlite3_total_changes64(state.db());
        Impl::TreeSize marked;
        {
            const auto mark = prepare_sql(state.db(), "INSERT INTO temp.owner_gc_marks VALUES(?1)");
            marked = state.walk(snapshot.root, [&](const Hash& id, const Node&) {
                bind_blob(state.db(), mark.get(), 1, id);
                if (sqlite3_step(mark.get()) != SQLITE_DONE || sqlite3_changes64(state.db()) != 1)
                    sql_error(state.db(), "mark owner collection node");
                reset(state.db(), mark.get());
            });
        }
        const auto retained = number(state.db(), "SELECT count(*) FROM temp.owner_gc_marks");
        const auto total = number(state.db(), "SELECT count(*) FROM owner_nodes");
        if (retained < 0 || total < retained || marked.coins != snapshot.coins ||
            marked.nodes != static_cast<std::uint64_t>(retained) ||
            !exact_changes(state.db(), changes_before_mark, retained))
            corrupt("owner collection marks differ from the authenticated tree");
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.next(private_index_timing::Phase::sweep);
#endif
        const auto removed = total - retained;
        const auto changes_before_sweep = sqlite3_total_changes64(state.db());
        state.collection_reads_retryable = false;
        execute(state.db(), "DELETE FROM owner_nodes WHERE NOT EXISTS "
                            "(SELECT 1 FROM temp.owner_gc_marks WHERE owner_gc_marks.hash=owner_nodes.hash)");
        if (sqlite3_changes64(state.db()) != removed ||
            !exact_changes(state.db(), changes_before_sweep, removed) ||
            number(state.db(), "SELECT count(*) FROM owner_nodes") != retained ||
            number(state.db(), "SELECT count(*) FROM temp.owner_gc_marks WHERE NOT EXISTS "
                               "(SELECT 1 FROM owner_nodes WHERE owner_nodes.hash=owner_gc_marks.hash)") != 0)
            corrupt("owner collection sweep differs from authenticated marks");
        const auto changes_after_sweep = sqlite3_total_changes64(state.db());
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.next(private_index_timing::Phase::rewalk);
#endif
        // Authenticate the retained tree again without using marks to skip any
        // child. A mistaken deletion must fail while rollback is available.
        if (state.walk(snapshot.root, [](const Hash&, const Node&) {}) != marked || state.published != snapshot ||
            sqlite3_total_changes64(state.db()) != changes_after_sweep)
            corrupt("owner collection changed the published tree");
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.next(private_index_timing::Phase::finalization);
#endif
        execute(state.db(), "DROP TABLE temp.owner_gc_marks");
        if (sqlite3_total_changes64(state.db()) != changes_after_sweep)
            corrupt("owner collection cleanup changed stored nodes");
        state.commit();
        const auto after = state.space();
#if defined(CUPID_PRIVATE_INDEX_PHASE_TIMING) && CUPID_PRIVATE_INDEX_PHASE_TIMING
        timing.success();
#endif
        return {1, static_cast<std::uint64_t>(retained), static_cast<std::uint64_t>(removed),
                before.file, after.file, before.reusable, after.reusable};
    } catch (const RetryableReadAllocation&) {
        if (!state.rollback_collection() || state.published != snapshot) state.invalidate();
        throw;
    } catch (...) { state.invalidate(); throw; }
}
OwnerIndexStats OwnerCoinIndex::stats() const {
    auto& state = *impl_;
    if (state.collecting) corrupt("owner statistics cannot run during collection");
    state.check();
    if (state.writing) corrupt("owner statistics require an idle connection");
    const auto space = state.space();
    const auto nodes = number(state.db(), "SELECT count(*) FROM owner_nodes");
    sqlite3_int64 cache = 0, writes = 0, unused = 0;
    if (nodes < 0 ||
        sqlite3_db_status64(state.db(), SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) != SQLITE_OK ||
        sqlite3_db_status64(state.db(), SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) != SQLITE_OK || cache < 0 || writes < 0)
        corrupt("cannot measure owner index workspace");
    return {state.published.coins, space.file, static_cast<std::uint64_t>(cache),
            static_cast<std::uint64_t>(writes), static_cast<std::uint64_t>(nodes), space.reusable, space.auto_vacuum};
}
} // namespace cupid::detail
