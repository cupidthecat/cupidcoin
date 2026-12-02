// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/node.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <new>
#include <string_view>
#include <unistd.h>

namespace allocation_fault {
inline thread_local bool enabled = false;
inline thread_local std::size_t remaining = 0;
inline void* allocate(std::size_t size) {
    if (enabled) {
        if (remaining == 0) throw std::bad_alloc();
        --remaining;
    }
    if (auto* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}
class Scope {
public:
    explicit Scope(std::size_t budget = std::numeric_limits<std::size_t>::max()) noexcept
        : previous_(enabled), previous_remaining_(remaining) {
        enabled = budget != std::numeric_limits<std::size_t>::max();
        remaining = budget;
    }
    ~Scope() { enabled = previous_; remaining = previous_remaining_; }
private:
    bool previous_;
    std::size_t previous_remaining_;
};
}

namespace persistent_test {
using namespace cupid;
inline std::size_t checks = 0;
inline void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Action> void rejects(std::string_view label, Action action, std::string_view reason = {}) {
    try { action(); }
    catch (const Error& error) {
        if (!reason.empty() && std::string_view(error.what()).find(reason) == std::string_view::npos)
            throw Error("wrong rejection for " + std::string(label) + ": " + error.what());
        ++checks;
        return;
    }
    throw Error("accepted failed operation: " + std::string(label));
}
template<class Action> void operational_rejection(std::string_view label, Action action) {
    try { action(); }
    catch (const CoinViewError&) { ++checks; return; }
    catch (const Error& error) {
        throw Error("untyped storage failure for " + std::string(label) + ": " + error.what());
    }
    throw Error("accepted failed lookup: " + std::string(label));
}
template<class Action> void consensus_rejection(std::string_view label, Action action) {
    try { action(); }
    catch (const CoinViewError& error) {
        throw Error("consensus rejection became operational for " + std::string(label) + ": " + error.what());
    }
    catch (const Error&) { ++checks; return; }
    throw Error("accepted invalid candidate: " + std::string(label));
}
inline void append_integer(Bytes& bytes, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
inline Bytes stored_point(const OutPoint& point) {
    Bytes bytes(point.txid.begin(), point.txid.end());
    append_integer(bytes, point.index, 4);
    return bytes;
}
inline Bytes stored_coin(const Coin& coin) {
    Bytes bytes;
    append_integer(bytes, coin.output.amount, 8);
    append_integer(bytes, coin.output.scheme, 2);
    bytes.insert(bytes.end(), coin.output.owner.begin(), coin.output.owner.end());
    append_integer(bytes, coin.height, 8);
    append_integer(bytes, coin.coinbase ? 1 : 0, 1);
    return bytes;
}
inline Bytes stored_delta(const LedgerDelta& delta) {
    Bytes bytes;
    append_integer(bytes, 1, 4);
    for (const auto* coins : {&delta.spent, &delta.created}) {
        append_integer(bytes, coins->size(), 4);
        for (const auto& [point, coin] : *coins) {
            const auto key = stored_point(point);
            const auto value = stored_coin(coin);
            bytes.insert(bytes.end(), key.begin(), key.end());
            bytes.insert(bytes.end(), value.begin(), value.end());
        }
    }
    append_integer(bytes, delta.transaction_ids.size(), 4);
    for (const auto& id : delta.transaction_ids) bytes.insert(bytes.end(), id.begin(), id.end());
    return bytes;
}
inline std::string blob(std::span<const Byte> bytes) { return "X'" + hex(bytes) + "'"; }
inline Hash coin_checksum(const OutPoint& point, std::span<const Byte> value) {
    auto bytes = stored_point(point);
    bytes.insert(bytes.end(), value.begin(), value.end());
    return tagged_hash("CupidCoin/chainstate-coin/v1", bytes);
}
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char pattern[] = "/tmp/cupidcoin-persistent-tip-XXXXXX";
        const auto* name = ::mkdtemp(pattern);
        if (!name) throw Error("cannot create persistent-tip test directory");
        path = name;
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};
class Query {
public:
    Query(sqlite3* database, const std::string& sql) {
        if (sqlite3_prepare_v2(database, sql.c_str(), -1, &statement_, nullptr) != SQLITE_OK)
            throw Error("cannot prepare test query: " + std::string(sqlite3_errmsg(database)));
    }
    ~Query() { sqlite3_finalize(statement_); }
    bool row() {
        const auto result = sqlite3_step(statement_);
        if (result != SQLITE_ROW && result != SQLITE_DONE) throw Error("test query failed");
        return result == SQLITE_ROW;
    }
    Bytes bytes(int column) const {
        if (sqlite3_column_type(statement_, column) != SQLITE_BLOB) throw Error("test expected a blob");
        const auto count = sqlite3_column_bytes(statement_, column);
        if (count == 0) return {};
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(statement_, column));
        if (!data || count < 0) throw Error("invalid test blob");
        return Bytes(data, data + count);
    }
    sqlite3_int64 integer(int column = 0) const { return sqlite3_column_int64(statement_, column); }
private:
    sqlite3_stmt* statement_ = nullptr;
};
class Database {
public:
    explicit Database(const std::filesystem::path& directory) : owns_(true) {
        if (sqlite3_open_v2((directory / "chainstate.sqlite").c_str(), &handle,
                            SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            sqlite3_close(handle);
            throw Error("cannot open test database");
        }
    }
    explicit Database(sqlite3* borrowed) : handle(borrowed) {}
    ~Database() { if (owns_) sqlite3_close(handle); }
    void execute(const std::string& sql) {
        if (sqlite3_exec(handle, sql.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK)
            throw Error("test SQL: " + std::string(sqlite3_errmsg(handle)));
    }
    sqlite3_int64 scalar(const std::string& sql) const {
        Query query(handle, sql);
        if (!query.row()) throw Error("missing test scalar");
        const auto value = query.integer();
        if (query.row()) throw Error("duplicate test scalar");
        return value;
    }
    Bytes bytes(const std::string& sql) const {
        Query query(handle, sql);
        if (!query.row()) throw Error("missing test bytes");
        auto value = query.bytes(0);
        if (query.row()) throw Error("duplicate test bytes");
        return value;
    }
    Hash tip() const {
        const auto value = bytes("SELECT value FROM metadata WHERE key='tip'");
        if (value.size() != Hash{}.size()) throw Error("invalid test tip");
        Hash result{};
        std::copy(value.begin(), value.end(), result.begin());
        return result;
    }
    void put_coin(const OutPoint& point, const Coin& coin) {
        const auto value = stored_coin(coin);
        execute("INSERT OR REPLACE INTO coins(outpoint,value,checksum) VALUES(" +
                blob(stored_point(point)) + "," + blob(value) + "," + blob(coin_checksum(point, value)) + ")");
    }
    void ledger(const Ledger& expected) const {
        require(scalar("SELECT count(*) FROM coins") == static_cast<sqlite3_int64>(expected.coins.size()),
                "durable coin count matches the independently specified ledger");
        for (const auto& [point, coin] : expected.coins) {
            const auto value = stored_coin(coin);
            const auto checksum = coin_checksum(point, value);
            Query query(handle, "SELECT value,checksum FROM coins WHERE outpoint=" + blob(stored_point(point)));
            require(query.row() && query.bytes(0) == value &&
                    query.bytes(1) == Bytes(checksum.begin(), checksum.end()),
                    "durable coin bytes and checksum match the expected coin");
            require(!query.row(), "durable outpoint is unique");
        }
        require(scalar("SELECT count(*) FROM transaction_ids") ==
                    static_cast<sqlite3_int64>(expected.transaction_ids.size()),
                "durable transaction history has the exact expected size");
        for (const auto& id : expected.transaction_ids)
            require(scalar("SELECT count(*) FROM transaction_ids WHERE id=" + blob(id)) == 1,
                    "durable history contains each independently specified identifier");
    }
    void checkpoint() {
        (void)scalar("SELECT count(*) FROM sqlite_schema");
        int frames = -1;
        int completed = -1;
        const auto result = sqlite3_wal_checkpoint_v2(handle, "main", SQLITE_CHECKPOINT_TRUNCATE, &frames, &completed);
        require(result == SQLITE_OK && frames == 0 && completed == 0,
                "finished operation releases the WAL snapshot and every statement");
    }
    sqlite3* handle = nullptr;
private:
    bool owns_ = false;
};

inline sqlite3* captured_connection = nullptr;
inline int capture_connection(sqlite3* database, char**, const sqlite3_api_routines*) {
    if (!captured_connection) captured_connection = database;
    return SQLITE_OK;
}
class ConnectionCapture {
public:
    ConnectionCapture() {
        if (captured_connection) throw Error("overlapping test connection capture");
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(capture_connection)) != SQLITE_OK)
            throw Error("cannot capture test connection");
    }
    ~ConnectionCapture() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(capture_connection));
        captured_connection = nullptr;
    }
    sqlite3* get() const {
        if (!captured_connection) throw Error("test connection was not captured");
        return captured_connection;
    }
};
inline void require_closed(sqlite3* database) {
    require(sqlite3_get_autocommit(database) != 0 &&
            sqlite3_txn_state(database, nullptr) == SQLITE_TXN_NONE &&
            sqlite3_next_stmt(database, nullptr) == nullptr,
            "operation leaves no transaction or prepared statement");
}

enum class AllocationSite { none, parent_coin, insert_block, selected_coin };
class SqlAudit {
public:
    explicit SqlAudit(sqlite3* database) : database_(database) {
        if (sqlite3_set_authorizer(database_, invoke, this) != SQLITE_OK)
            throw Error("cannot install test authorizer");
    }
    ~SqlAudit() { stop(); }
    void stop() noexcept {
        if (database_) sqlite3_set_authorizer(database_, nullptr, nullptr);
        database_ = nullptr;
    }
    std::size_t begins = 0, commits = 0, rollbacks = 0;
    std::size_t parent_reads = 0, selected_reads = 0, writes = 0;
    std::size_t validation_coin_reads = 0, validation_history_reads = 0;
    bool exact_write = true, selected = false, deny_rollback = false, armed = false;
    AllocationSite allocation = AllocationSite::none;
private:
    static int invoke(void* context, int action, const char* first, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<SqlAudit*>(context);
        const auto name = first ? std::string_view(first) : std::string_view{};
        if (action == SQLITE_TRANSACTION) {
            if (name == "BEGIN") ++self.begins;
            if (name == "COMMIT") ++self.commits;
            if (name == "ROLLBACK") {
                ++self.rollbacks;
                if (self.deny_rollback) return SQLITE_DENY;
            }
        }
        if (action == SQLITE_UPDATE && name == "metadata") self.selected = true;
        const bool coin_read = action == SQLITE_READ && name == "coins";
        const bool history_read = action == SQLITE_READ && name == "transaction_ids";
        if (coin_read || history_read) {
            ++(self.selected ? self.selected_reads : self.parent_reads);
            if (!self.selected && self.writes == 0) {
                if (coin_read) ++self.validation_coin_reads;
                if (history_read) ++self.validation_history_reads;
            }
            self.exact_write = self.exact_write && sqlite3_get_autocommit(self.database_) == 0 &&
                sqlite3_txn_state(self.database_, "main") == SQLITE_TXN_WRITE;
        }
        const bool insert_block = action == SQLITE_INSERT && name == "blocks";
        if (insert_block) ++self.writes;
        const bool reached = (self.allocation == AllocationSite::parent_coin && coin_read && !self.selected && self.writes == 0) ||
            (self.allocation == AllocationSite::insert_block && insert_block) ||
            (self.allocation == AllocationSite::selected_coin && coin_read && self.selected);
        if (reached && !self.armed) {
            self.armed = true;
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
        }
        return SQLITE_OK;
    }
    sqlite3* database_;
};
class CommitHook {
public:
    explicit CommitHook(sqlite3* database, bool veto = false) : database_(database), veto_(veto) {
        sqlite3_commit_hook(database_, invoke, this);
    }
    ~CommitHook() { stop(); }
    void stop() noexcept {
        if (database_) sqlite3_commit_hook(database_, nullptr, nullptr);
        database_ = nullptr;
    }
    std::size_t calls = 0;
private:
    static int invoke(void* context) noexcept {
        auto& self = *static_cast<CommitHook*>(context);
        ++self.calls;
        return self.veto_ ? 1 : 0;
    }
    sqlite3* database_;
    bool veto_;
};
enum class WalAction { fail_acknowledgement, deny_allocation };
class WalHook {
public:
    WalHook(sqlite3* database, WalAction action) : database_(database), action_(action) {
        sqlite3_wal_hook(database_, invoke, this);
    }
    ~WalHook() { stop(); }
    void stop() noexcept {
        if (database_) {
            sqlite3_wal_hook(database_, nullptr, nullptr);
            sqlite3_wal_autocheckpoint(database_, 1000);
        }
        database_ = nullptr;
    }
    std::size_t calls = 0;
private:
    static int invoke(void* context, sqlite3*, const char*, int) noexcept {
        auto& self = *static_cast<WalHook*>(context);
        ++self.calls;
        if (self.action_ == WalAction::deny_allocation) {
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
            return SQLITE_OK;
        }
        return SQLITE_IOERR;
    }
    sqlite3* database_;
    WalAction action_;
};
// Forward the platform VFS while failing one reached pager operation. Faults are
// armed after fixture creation; no production fault switch or public raw-handle
// accessor is added.
enum class PagerFault { none, read, wal_write };
struct PagerInjection {
    PagerFault fault = PagerFault::none;
    bool active = false, fired = false;
    sqlite3_int64 read_offset = -1;
};
inline PagerInjection pager_injection;
inline sqlite3_vfs* base_vfs = nullptr;
struct WrappedFile {
    sqlite3_file file;
    sqlite3_file* real = nullptr;
    bool wal = false;
};
inline WrappedFile* wrapped(sqlite3_file* file) { return reinterpret_cast<WrappedFile*>(file); }
inline int file_close(sqlite3_file* file) { return wrapped(file)->real->pMethods->xClose(wrapped(file)->real); }
inline int file_read(sqlite3_file* file, void* bytes, int count, sqlite3_int64 offset) {
    if (pager_injection.active && !pager_injection.fired && pager_injection.fault == PagerFault::read &&
        !wrapped(file)->wal && offset == pager_injection.read_offset) {
        pager_injection.fired = true;
        return SQLITE_IOERR_READ;
    }
    return wrapped(file)->real->pMethods->xRead(wrapped(file)->real, bytes, count, offset);
}
inline int file_write(sqlite3_file* file, const void* bytes, int count, sqlite3_int64 offset) {
    if (pager_injection.active && !pager_injection.fired && pager_injection.fault == PagerFault::wal_write &&
        wrapped(file)->wal) {
        pager_injection.fired = true;
        return SQLITE_FULL;
    }
    return wrapped(file)->real->pMethods->xWrite(wrapped(file)->real, bytes, count, offset);
}
inline int file_truncate(sqlite3_file* file, sqlite3_int64 size) {
    return wrapped(file)->real->pMethods->xTruncate(wrapped(file)->real, size);
}
inline int file_sync(sqlite3_file* file, int flags) {
    return wrapped(file)->real->pMethods->xSync(wrapped(file)->real, flags);
}
inline int file_size(sqlite3_file* file, sqlite3_int64* size) {
    return wrapped(file)->real->pMethods->xFileSize(wrapped(file)->real, size);
}
inline int file_lock(sqlite3_file* file, int level) { return wrapped(file)->real->pMethods->xLock(wrapped(file)->real, level); }
inline int file_unlock(sqlite3_file* file, int level) { return wrapped(file)->real->pMethods->xUnlock(wrapped(file)->real, level); }
inline int file_reserved(sqlite3_file* file, int* result) {
    return wrapped(file)->real->pMethods->xCheckReservedLock(wrapped(file)->real, result);
}
inline int file_control(sqlite3_file* file, int operation, void* value) {
    return wrapped(file)->real->pMethods->xFileControl(wrapped(file)->real, operation, value);
}
inline int file_sector(sqlite3_file* file) { return wrapped(file)->real->pMethods->xSectorSize(wrapped(file)->real); }
inline int file_characteristics(sqlite3_file* file) { return wrapped(file)->real->pMethods->xDeviceCharacteristics(wrapped(file)->real); }
inline int file_map(sqlite3_file* file, int page, int size, int extend, void volatile** value) {
    return wrapped(file)->real->pMethods->xShmMap(wrapped(file)->real, page, size, extend, value);
}
inline int file_shm_lock(sqlite3_file* file, int offset, int count, int flags) {
    return wrapped(file)->real->pMethods->xShmLock(wrapped(file)->real, offset, count, flags);
}
inline void file_barrier(sqlite3_file* file) { wrapped(file)->real->pMethods->xShmBarrier(wrapped(file)->real); }
inline int file_unmap(sqlite3_file* file, int remove) { return wrapped(file)->real->pMethods->xShmUnmap(wrapped(file)->real, remove); }
inline int file_fetch(sqlite3_file* file, sqlite3_int64 offset, int count, void** value) {
    return wrapped(file)->real->pMethods->xFetch(wrapped(file)->real, offset, count, value);
}
inline int file_unfetch(sqlite3_file* file, sqlite3_int64 offset, void* value) {
    return wrapped(file)->real->pMethods->xUnfetch(wrapped(file)->real, offset, value);
}
inline const sqlite3_io_methods file_methods{3, file_close, file_read, file_write, file_truncate, file_sync,
    file_size, file_lock, file_unlock, file_reserved, file_control, file_sector, file_characteristics,
    file_map, file_shm_lock, file_barrier, file_unmap, file_fetch, file_unfetch};
inline int file_open(sqlite3_vfs*, const char* name, sqlite3_file* file, int flags, int* output) {
    auto* wrapper = wrapped(file);
    wrapper->file.pMethods = nullptr;
    wrapper->real = reinterpret_cast<sqlite3_file*>(reinterpret_cast<Byte*>(file) + sizeof(WrappedFile));
    wrapper->wal = (flags & SQLITE_OPEN_WAL) != 0;
    const auto result = base_vfs->xOpen(base_vfs, name, wrapper->real, flags, output);
    if (result == SQLITE_OK) wrapper->file.pMethods = &file_methods;
    return result;
}
class FaultVfs {
public:
    FaultVfs() {
        base_vfs = sqlite3_vfs_find(nullptr);
        if (!base_vfs) throw Error("missing default test VFS");
        vfs_ = *base_vfs;
        vfs_.zName = "cupid-persistent-tip-faults";
        vfs_.szOsFile += static_cast<int>(sizeof(WrappedFile));
        vfs_.xOpen = file_open;
        if (sqlite3_vfs_register(&vfs_, 1) != SQLITE_OK) throw Error("cannot install test VFS");
    }
    ~FaultVfs() {
        pager_injection.active = false;
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(base_vfs, 1);
    }
private:
    sqlite3_vfs vfs_{};
};
struct DisablePagerFault {
    ~DisablePagerFault() { pager_injection.active = false; }
};
} // namespace persistent_test
