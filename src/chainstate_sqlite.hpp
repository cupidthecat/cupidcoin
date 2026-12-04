// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "chainstate_codec.hpp"
#include <sqlite3.h>
#include <array>
#include <span>
#include <string>

namespace cupid::chainstate_sqlite {
inline constexpr std::size_t MAX_SQL_BLOB = MAX_BLOCK_BYTES + chainstate_codec::MAX_DELTA_BYTES + 1024;

[[noreturn]] inline void database_error(sqlite3* database, const char* action) {
    throw Error(std::string(action) + ": " + sqlite3_errmsg(database));
}

/** Read small fixed fields from the existing BLOBs without allocating their
 * payloads. The caller owns a pinned read transaction and checks row types. */
class ReadBlob {
public:
    ReadBlob(sqlite3* db, const char* column, sqlite3_int64 row, const char* table = "blocks") : database_(db) {
        if (sqlite3_blob_open(db, "main", table, column, row, 0, &blob_) != SQLITE_OK)
            database_error(db, "open anchored index BLOB");
    }
    ~ReadBlob() { if (blob_) sqlite3_blob_close(blob_); }
    ReadBlob(const ReadBlob&) = delete;
    ReadBlob& operator=(const ReadBlob&) = delete;
    int size() const { return sqlite3_blob_bytes(blob_); }
    void read(std::span<Byte> bytes, int offset) const {
        if (offset < 0 || offset > size() || bytes.size() > static_cast<std::size_t>(size() - offset) ||
            sqlite3_blob_read(blob_, bytes.data(), static_cast<int>(bytes.size()), offset) != SQLITE_OK)
            throw Error("cannot read anchored index BLOB field");
    }
    std::uint32_t integer(int offset) const {
        std::array<Byte, 4> value{};
        read(value, offset);
        std::uint32_t result = 0;
        for (unsigned i = 0; i < value.size(); ++i) result |= std::uint32_t{value[i]} << (8 * i);
        return result;
    }
    void close() {
        auto* handle = blob_;
        blob_ = nullptr;
        if (sqlite3_blob_close(handle) != SQLITE_OK) database_error(database_, "close anchored index BLOB");
    }
private:
    sqlite3* database_;
    sqlite3_blob* blob_ = nullptr;
};

inline void execute(sqlite3* database, const char* sql) {
    if (sqlite3_exec(database, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
        database_error(database, "chainstate SQL");
}
class Statement {
public:
    Statement(sqlite3* database, const char* sql) : database_(database) {
        if (sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr) != SQLITE_OK)
            database_error(database, "prepare chainstate query");
    }
    ~Statement() { sqlite3_finalize(statement_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    void bytes(int index, std::span<const Byte> value) {
        if (value.size() > MAX_SQL_BLOB) throw Error("chainstate value exceeds byte limit");
        // A non-null pointer preserves the BLOB type for an empty value.
        static constexpr Byte empty = 0;
        const auto* data = value.empty() ? &empty : value.data();
        if (sqlite3_bind_blob(statement_, index, data, static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            database_error(database_, "bind chainstate value");
    }
    void text(int index, const char* value) {
        if (sqlite3_bind_text(statement_, index, value, -1, SQLITE_TRANSIENT) != SQLITE_OK)
            database_error(database_, "bind chainstate key");
    }
    void number(int index, sqlite3_int64 value) {
        if (sqlite3_bind_int64(statement_, index, value) != SQLITE_OK)
            database_error(database_, "bind chainstate number");
    }
    bool row() {
        const auto result = sqlite3_step(statement_);
        if (result == SQLITE_ROW) return true;
        if (result == SQLITE_DONE) return false;
        database_error(database_, "read chainstate query");
    }
    void done() {
        if (row()) throw Error("chainstate mutation unexpectedly returned a row");
    }
    void reset() {
        if (sqlite3_reset(statement_) != SQLITE_OK)
            database_error(database_, "reset chainstate query");
        if (sqlite3_clear_bindings(statement_) != SQLITE_OK)
            database_error(database_, "clear chainstate query bindings");
    }
    bool null(int index) const { return sqlite3_column_type(statement_, index) == SQLITE_NULL; }
    Bytes bytes(int index, std::size_t maximum) const {
        if (sqlite3_column_type(statement_, index) != SQLITE_BLOB)
            throw Error("chainstate value has the wrong storage type");
        const auto size = sqlite3_column_bytes(statement_, index);
        if (size < 0 || static_cast<std::size_t>(size) > maximum)
            throw Error("stored chainstate value exceeds byte limit");
        if (size == 0) return {};
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(statement_, index));
        if (!data) throw Error("cannot read chainstate value");
        return Bytes(data, data + size);
    }
    sqlite3_int64 number(int index) const {
        if (sqlite3_column_type(statement_, index) != SQLITE_INTEGER)
            throw Error("chainstate number has the wrong storage type");
        return sqlite3_column_int64(statement_, index);
    }
    std::string text(int index) const {
        if (sqlite3_column_type(statement_, index) != SQLITE_TEXT ||
            sqlite3_column_bytes(statement_, index) > 256)
            throw Error("chainstate query returned invalid text");
        const auto* value = sqlite3_column_text(statement_, index);
        if (!value) throw Error("cannot read chainstate text");
        return std::string(reinterpret_cast<const char*>(value),
                           static_cast<std::size_t>(sqlite3_column_bytes(statement_, index)));
    }
private:
    sqlite3* database_;
    sqlite3_stmt* statement_ = nullptr;
};
class TransactionScope {
public:
    explicit TransactionScope(sqlite3* database) : database_(database) {
        execute(database_, "BEGIN IMMEDIATE");
    }
    ~TransactionScope() {
        if (!committed_) sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
    }
    void commit() {
        execute(database_, "COMMIT");
        committed_ = true;
    }
private:
    sqlite3* database_;
    bool committed_ = false;
};

} // namespace cupid::chainstate_sqlite
