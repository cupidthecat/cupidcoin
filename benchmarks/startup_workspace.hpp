// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <sqlite3.h>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>

namespace startup_workspace {

inline constexpr std::array<const char*, 3> names{"root_authority", "metadata", "owner"};
inline constexpr std::array<const char*, 3> role_queries{
    "SELECT count(*) FROM sqlite_schema WHERE type='table' AND name='verified'",
    "SELECT count(*) FROM sqlite_schema WHERE type='table' AND name='metadata_nodes'",
    "SELECT count(*) FROM sqlite_schema WHERE type='table' AND name='owner_nodes'"};
inline constexpr std::array<const char*, 3> row_queries{
    "SELECT count(*) FROM verified", "SELECT count(*) FROM metadata_nodes", "SELECT count(*) FROM owner_nodes"};

inline void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

struct Stats {
    std::uint64_t rows = 0;
    std::uint64_t pages = 0, page_size = 0, free_pages = 0;
    std::uint64_t file_bytes = 0, reusable_bytes = 0;
    std::uint64_t cache_bytes = 0, cache_writes = 0, writes_after_diagnostics = 0;
    std::int64_t cache_size_setting = 0;
};
using Snapshot = std::array<std::optional<Stats>, 3>;

inline std::uint64_t status(sqlite3* database, int operation) {
    sqlite3_int64 current = 0, ignored = 0;
    require(sqlite3_db_status64(database, operation, &current, &ignored, 0) == SQLITE_OK && current >= 0,
            "cannot read startup workspace counter");
    return static_cast<std::uint64_t>(current);
}

inline std::int64_t scalar(sqlite3* database, const char* sql) {
    struct Finish {
        void operator()(sqlite3_stmt* statement) const noexcept { sqlite3_finalize(statement); }
    };
    sqlite3_stmt* raw = nullptr;
    const auto prepared = sqlite3_prepare_v2(database, sql, -1, &raw, nullptr);
    std::unique_ptr<sqlite3_stmt, Finish> statement(raw);
    require(prepared == SQLITE_OK && raw && sqlite3_column_count(raw) == 1,
            "cannot prepare startup workspace diagnostic");
    require(sqlite3_step(raw) == SQLITE_ROW && sqlite3_column_type(raw, 0) == SQLITE_INTEGER,
            "startup workspace diagnostic is not an integer");
    const auto value = sqlite3_column_int64(raw, 0);
    require(sqlite3_step(raw) == SQLITE_DONE, "startup workspace diagnostic did not end");
    require(sqlite3_finalize(statement.release()) == SQLITE_OK, "cannot close startup workspace diagnostic");
    return value;
}

inline void require_idle(sqlite3* database) {
    require(sqlite3_get_autocommit(database) != 0 && sqlite3_txn_state(database, nullptr) == SQLITE_TXN_NONE,
            "startup workspace is not idle");
    for (auto* statement = sqlite3_next_stmt(database, nullptr); statement;
         statement = sqlite3_next_stmt(database, statement))
        require(sqlite3_stmt_busy(statement) == 0, "startup workspace retains an active statement");
}

/** Sample all endpoint counters before the first diagnostic SQL statement.
 * The caller must first validate the capture's lifetime registry. These handles
 * remain borrowed from the live Node; this helper neither closes nor owns them.
 */
inline Snapshot sample(const std::array<sqlite3*, 3>& connections, bool disk_selected) {
    require(connections[0] && connections[1] && (connections[2] != nullptr) == disk_selected,
            "startup workspace roles are incomplete");
    Snapshot result;
    for (std::size_t index = 0; index < connections.size(); ++index) {
        auto* database = connections[index];
        if (!database) continue;
        for (std::size_t prior = 0; prior < index; ++prior)
            require(connections[prior] != database, "startup workspace roles share one connection");
        require_idle(database);
        result[index].emplace();
        result[index]->cache_bytes = status(database, SQLITE_DBSTATUS_CACHE_USED);
        result[index]->cache_writes = status(database, SQLITE_DBSTATUS_CACHE_WRITE);
    }
    for (std::size_t index = 0; index < connections.size(); ++index) {
        auto* database = connections[index];
        if (!database) continue;
        auto& value = *result[index];
        const auto* filename = sqlite3_db_filename(database, "main");
        require((!filename || *filename == '\0') && sqlite3_db_readonly(database, "main") == 0,
                "startup workspace is not a private temporary database");
        for (std::size_t role = 0; role < role_queries.size(); ++role)
            require(scalar(database, role_queries[role]) == (role == index ? 1 : 0),
                    "startup workspace schema disagrees with its registered role");
        const auto rows = scalar(database, row_queries[index]);
        const auto pages = scalar(database, "PRAGMA main.page_count");
        const auto width = scalar(database, "PRAGMA main.page_size");
        const auto free_pages = scalar(database, "PRAGMA main.freelist_count");
        value.cache_size_setting = scalar(database, "PRAGMA main.cache_size");
        require(rows >= 0 && pages >= 0 && width > 0 && free_pages >= 0 && free_pages <= pages,
                "startup workspace page or row accounting is invalid");
        value.rows = static_cast<std::uint64_t>(rows);
        value.pages = static_cast<std::uint64_t>(pages);
        value.page_size = static_cast<std::uint64_t>(width);
        value.free_pages = static_cast<std::uint64_t>(free_pages);
        require(value.pages <= std::numeric_limits<std::uint64_t>::max() / value.page_size,
                "startup workspace allocation overflows");
        value.file_bytes = value.pages * value.page_size;
        value.reusable_bytes = value.free_pages * value.page_size;
        require_idle(database);
        value.writes_after_diagnostics = status(database, SQLITE_DBSTATUS_CACHE_WRITE);
        require(value.writes_after_diagnostics == value.cache_writes,
                "startup workspace diagnostics changed pager writes");
    }
    return result;
}

inline void json(std::ostream& out, const Snapshot& values) {
    out << '[';
    bool first = true;
    for (std::size_t index = 0; index < values.size(); ++index) {
        if (!values[index]) continue;
        if (!first) out << ',';
        first = false;
        const auto& value = *values[index];
        out << "{\"role\":\"" << names[index] << "\",\"rows\":" << value.rows
            << ",\"page_count\":" << value.pages << ",\"page_size\":" << value.page_size
            << ",\"freelist_count\":" << value.free_pages
            << ",\"logical_allocated_bytes\":" << value.file_bytes
            << ",\"logical_reusable_bytes\":" << value.reusable_bytes
            << ",\"cache_size_setting\":" << value.cache_size_setting
            << ",\"connection_cache_bytes_current\":" << value.cache_bytes
            << ",\"connection_cache_writes_cumulative\":" << value.cache_writes
            << ",\"connection_cache_writes_after_diagnostics\":" << value.writes_after_diagnostics << '}';
    }
    out << ']';
}

} // namespace startup_workspace
