// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "root_authority.hpp"
#include "cupid/consensus.hpp"
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
#include "startup_timing.hpp"
#endif
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <sqlite3.h>
#include <algorithm>
#include <limits>

namespace cupid::detail {
namespace {
[[noreturn]] void sql_error(sqlite3* db, const char* operation) {
    throw CoinViewError(std::string(operation) + ": " + sqlite3_errmsg(db));
}
void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        sql_error(db, "root authority SQL");
}
struct Close {
    void operator()(sqlite3* db) const noexcept { sqlite3_close(db); }
};
struct Finalize {
    void operator()(sqlite3_stmt* stmt) const noexcept { sqlite3_finalize(stmt); }
};
using Statement = std::unique_ptr<sqlite3_stmt, Finalize>;
Statement prepare(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    const auto result = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    Statement owned(stmt);
    if (result != SQLITE_OK) sql_error(db, "prepare root authority");
    return owned;
}
void bind(sqlite3* db, sqlite3_stmt* stmt, int column, const Hash& value) {
    if (sqlite3_bind_blob(stmt, column, value.data(), static_cast<int>(value.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK)
        sql_error(db, "bind root authority");
}
Hash field(sqlite3_stmt* stmt, int column) {
    if (sqlite3_column_type(stmt, column) != SQLITE_BLOB ||
        sqlite3_column_bytes(stmt, column) != static_cast<int>(Hash{}.size()))
        throw CoinViewError("root authority field has an invalid encoding");
    const auto* data = static_cast<const Byte*>(sqlite3_column_blob(stmt, column));
    if (!data) throw CoinViewError("root authority field is unreadable");
    Hash value{};
    std::copy_n(data, value.size(), value.begin());
    return value;
}
void reset(sqlite3* db, sqlite3_stmt* stmt) {
    if (sqlite3_reset(stmt) != SQLITE_OK || sqlite3_clear_bindings(stmt) != SQLITE_OK)
        sql_error(db, "reset root authority");
}
sqlite3_int64 number(sqlite3* db, const char* sql) {
    auto query = prepare(db, sql);
    if (sqlite3_step(query.get()) != SQLITE_ROW || sqlite3_column_type(query.get(), 0) != SQLITE_INTEGER)
        sql_error(db, "read root authority setting");
    const auto result = sqlite3_column_int64(query.get(), 0);
    if (sqlite3_step(query.get()) != SQLITE_DONE) sql_error(db, "finish root authority setting");
    return result;
}
class Key {
public:
    Key() {
        if (RAND_priv_bytes(bytes_.data(), static_cast<int>(bytes_.size())) != 1) {
            OPENSSL_cleanse(bytes_.data(), bytes_.size());
            throw CoinViewError("cannot generate private root authority key");
        }
    }
    ~Key() { OPENSSL_cleanse(bytes_.data(), bytes_.size()); }
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    Hash tag(const Hash& id, const Hash& root) const {
        // The fixed-width message has a single purpose and the key is unique
        // to this authority, never exported or reused by another protocol.
        std::array<Byte, 2 * Hash{}.size()> message{};
        std::copy(id.begin(), id.end(), message.begin());
        std::copy(root.begin(), root.end(), message.begin() + static_cast<std::ptrdiff_t>(id.size()));
        Hash result{};
        std::size_t size = 0;
        if (!EVP_Q_mac(nullptr, "HMAC", nullptr, "SHA3-384", nullptr,
                       bytes_.data(), bytes_.size(), message.data(), message.size(),
                       result.data(), result.size(), &size) || size != result.size())
            throw CoinViewError("cannot authenticate root authority record");
        return result;
    }
private:
    Hash bytes_{};
};
} // namespace

struct RootAuthority::Impl {
    Key key;
    std::unique_ptr<sqlite3, Close> database;
    Statement read, write;
    std::size_t count = 0;
    bool writing = false, failed = false;

    Impl() {
        if (sqlite3_compileoption_used("TEMP_STORE=3"))
            throw CoinViewError("root authority requires file-backed SQLite temporary storage");
        sqlite3* db = nullptr;
        const auto result = sqlite3_open_v2("", &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                           SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_FULLMUTEX, nullptr);
        database.reset(db);
        if (result != SQLITE_OK) throw CoinViewError("cannot open private root authority workspace");
        sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 4096);
        if (sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
            sql_error(db, "configure root authority");
        execute(db, "PRAGMA trusted_schema=OFF; PRAGMA temp_store=FILE; PRAGMA cache_size=-1024;"
                    "PRAGMA cache_spill=ON; PRAGMA mmap_size=0; PRAGMA synchronous=OFF");
        if (number(db, "PRAGMA temp_store") != 1 || number(db, "PRAGMA cache_size") != -ROOT_AUTHORITY_CACHE_KIB ||
            number(db, "PRAGMA cache_spill") <= 0)
            throw CoinViewError("cannot configure root authority page cache");
        execute(db, "CREATE TABLE verified(id BLOB PRIMARY KEY NOT NULL CHECK(length(id)=48),"
                    "root BLOB NOT NULL CHECK(length(root)=48),tag BLOB NOT NULL CHECK(length(tag)=48)) WITHOUT ROWID");
        read = prepare(db, "SELECT root,tag FROM verified WHERE id=?1");
        write = prepare(db, "INSERT INTO verified VALUES(?1,?2,?3)");
        check();
    }
    sqlite3* db() const noexcept { return database.get(); }
    void check() const {
        if (failed || (sqlite3_get_autocommit(db()) == 0) != writing ||
            sqlite3_txn_state(db(), "main") != (writing ? SQLITE_TXN_WRITE : SQLITE_TXN_NONE))
            throw CoinViewError("root authority is unavailable; reopen the node");
    }
    void invalidate() noexcept {
        failed = true;
        sqlite3_reset(read.get());
        sqlite3_reset(write.get());
        if (sqlite3_get_autocommit(db()) == 0)
            sqlite3_exec(db(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
};

RootAuthority::RootAuthority() : impl_(std::make_unique<Impl>()) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::register_workspace(startup_timing::Workspace::root_authority, impl_->db());
#endif
}
RootAuthority::~RootAuthority() {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::unregister_workspace(startup_timing::Workspace::root_authority, impl_->db());
#endif
}
void RootAuthority::begin() {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::PhaseScope timing(startup_timing::Phase::root_authority_build);
#endif
    auto& state = *impl_;
    try {
        state.check();
        if (state.writing) throw CoinViewError("root authority already has a writer");
        execute(state.db(), "BEGIN IMMEDIATE");
        state.writing = true;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
void RootAuthority::insert(const Hash& id, const Hash& root) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::PhaseScope timing(startup_timing::Phase::root_authority_build);
#endif
    auto& state = *impl_;
    try {
        state.check();
        if (!state.writing || state.count == std::numeric_limits<std::size_t>::max())
            throw CoinViewError("root authority has no writer or exhausted its record count");
        const auto tag = state.key.tag(id, root);
        auto* stmt = state.write.get();
        bind(state.db(), stmt, 1, id);
        bind(state.db(), stmt, 2, root);
        bind(state.db(), stmt, 3, tag);
        if (sqlite3_step(stmt) != SQLITE_DONE || sqlite3_changes64(state.db()) != 1)
            sql_error(state.db(), "insert verified root");
        reset(state.db(), stmt);
        ++state.count;
        if (require(id) != root) throw CoinViewError("root authority publication differs from validated root");
    } catch (...) { state.invalidate(); throw; }
}
void RootAuthority::commit() {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::PhaseScope timing(startup_timing::Phase::root_authority_build);
#endif
    auto& state = *impl_;
    try {
        state.check();
        if (!state.writing) throw CoinViewError("root authority has no writer");
        execute(state.db(), "COMMIT");
        state.writing = false;
        state.check();
    } catch (...) { state.invalidate(); throw; }
}
Hash RootAuthority::require(const Hash& id) const {
    auto& state = *impl_;
    try {
        state.check();
        auto* stmt = state.read.get();
        bind(state.db(), stmt, 1, id);
        if (sqlite3_step(stmt) != SQLITE_ROW) throw CoinViewError("authenticated parent root was not verified");
        const auto root = field(stmt, 0);
        const auto tag = field(stmt, 1);
        const auto expected = state.key.tag(id, root);
        if (CRYPTO_memcmp(tag.data(), expected.data(), tag.size()) != 0)
            throw CoinViewError("root authority record authentication failed");
        if (sqlite3_step(stmt) != SQLITE_DONE) sql_error(state.db(), "finish verified root lookup");
        reset(state.db(), stmt);
        state.check();
        return root;
    } catch (...) { state.invalidate(); throw; }
}
std::size_t RootAuthority::size() const {
    impl_->check();
    return impl_->count;
}
RootAuthorityStats RootAuthority::stats() const {
    auto& state = *impl_;
    state.check();
    if (state.writing) throw CoinViewError("root authority statistics require an idle connection");
    const auto pages = number(state.db(), "PRAGMA page_count");
    const auto page_size = number(state.db(), "PRAGMA page_size");
    sqlite3_int64 cache = 0, writes = 0, unused = 0;
    if (pages < 0 || page_size <= 0 ||
        static_cast<std::uint64_t>(pages) > std::numeric_limits<std::uint64_t>::max() /
                                           static_cast<std::uint64_t>(page_size) ||
        sqlite3_db_status64(state.db(), SQLITE_DBSTATUS_CACHE_USED, &cache, &unused, 0) != SQLITE_OK ||
        sqlite3_db_status64(state.db(), SQLITE_DBSTATUS_CACHE_WRITE, &writes, &unused, 0) != SQLITE_OK ||
        cache < 0 || writes < 0)
        throw CoinViewError("cannot measure root authority workspace");
    return {state.count, static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page_size),
            static_cast<std::uint64_t>(cache), static_cast<std::uint64_t>(writes)};
}
} // namespace cupid::detail
