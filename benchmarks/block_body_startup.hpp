// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once

#include <sqlite3.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace block_body_startup {

struct PointReads {
    std::uint64_t bodies = 0;
    std::uint64_t undo = 0;
    std::uint64_t roots = 0;
    std::uint64_t branch_nodes = 0;
};

struct Counts {
    std::uint64_t primary_connections = 0;
    std::uint64_t ordered_scans_started = 0;
    std::uint64_t ordered_statement_ends = 0;
    PointReads total;
    PointReads before_scan;
    PointReads during_scan;
    PointReads after_scan;
    std::uint32_t errors = 0;
    bool queries_pinned = true;
    bool ordered_scan_active_at_return = false;
};

/** Count primary-store queries without allocating in SQLite callbacks.
 * Register before Node construction, then arm only around its constructor.
 * PROFILE identifies the ordered statement's observed end, not an independent
 * proof of row exhaustion or a disjoint SQL-only timing phase.
 */
class Observer {
public:
    static constexpr std::size_t max_path_bytes = 4096;

    explicit Observer(std::string_view primary_filename) {
        if (current_ || primary_filename.empty() || primary_filename.size() >= filename_.size())
            throw std::runtime_error("invalid or overlapping startup observation");
        std::memcpy(filename_.data(), primary_filename.data(), primary_filename.size());
        current_ = this;
        if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(opened)) != SQLITE_OK) {
            current_ = nullptr;
            throw std::runtime_error("cannot register SQLite startup observation");
        }
        registered_ = true;
    }
    Observer(const Observer&) = delete;
    Observer& operator=(const Observer&) = delete;
    ~Observer() { finish(); }

    void arm() noexcept { armed_ = true; }
    void stop() noexcept {
        counts_.ordered_scan_active_at_return = ordered_ != nullptr;
        armed_ = false;
    }
    void finish() noexcept {
        stop();
        if (primary_) {
            if (sqlite3_trace_v2(primary_, 0, nullptr, nullptr) != SQLITE_OK) counts_.errors |= detach_error;
            primary_ = nullptr;
        }
        if (registered_) {
            if (sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(opened)) != 1)
                counts_.errors |= registration_error;
            registered_ = false;
            current_ = nullptr;
        }
    }
    const Counts& counts() const noexcept { return counts_; }
    bool complete() const noexcept {
        return !armed_ && !registered_ && counts_.errors == 0 && counts_.primary_connections == 1 &&
               counts_.ordered_scans_started == 1 && counts_.ordered_statement_ends == 1 &&
               !counts_.ordered_scan_active_at_return && counts_.queries_pinned;
    }

private:
    static constexpr std::uint32_t overflow_error = 1;
    static constexpr std::uint32_t duplicate_error = 2;
    static constexpr std::uint32_t attach_error = 4;
    static constexpr std::uint32_t detach_error = 8;
    static constexpr std::uint32_t registration_error = 16;
    static constexpr std::uint32_t scan_error = 32;
    static constexpr std::uint32_t close_error = 64;
    inline static thread_local Observer* current_ = nullptr;

    void increment(std::uint64_t& value) noexcept {
        if (value == std::numeric_limits<std::uint64_t>::max()) counts_.errors |= overflow_error;
        else ++value;
    }
    void point(std::uint64_t PointReads::* member) noexcept {
        increment(counts_.total.*member);
        if (ordered_) increment(counts_.during_scan.*member);
        else if (counts_.ordered_statement_ends != 0) increment(counts_.after_scan.*member);
        else increment(counts_.before_scan.*member);
    }
    void pinned(sqlite3* database) noexcept {
        counts_.queries_pinned &= sqlite3_get_autocommit(database) == 0 &&
                                  sqlite3_txn_state(database, "main") == SQLITE_TXN_READ;
    }
    static int opened(sqlite3* database, char**, const sqlite3_api_routines*) noexcept {
        auto* self = current_;
        if (!self || !self->armed_) return SQLITE_OK;
        const auto* filename = sqlite3_db_filename(database, "main");
        if (!filename || std::string_view(filename) != self->filename_.data()) return SQLITE_OK;
        self->increment(self->counts_.primary_connections);
        if (self->primary_) {
            self->counts_.errors |= duplicate_error;
            return SQLITE_OK;
        }
        if (sqlite3_trace_v2(database, SQLITE_TRACE_STMT | SQLITE_TRACE_PROFILE | SQLITE_TRACE_CLOSE,
                             traced, self) != SQLITE_OK) self->counts_.errors |= attach_error;
        else self->primary_ = database;
        // An observation failure rejects the benchmark result after construction;
        // it must not manufacture a storage failure inside the Node.
        return SQLITE_OK;
    }
    static int traced(unsigned event, void* context, void* handle, void*) noexcept {
        auto& self = *static_cast<Observer*>(context);
        if (event == SQLITE_TRACE_CLOSE) {
            if (self.armed_) self.counts_.errors |= close_error;
            self.primary_ = nullptr;
            return 0;
        }
        if (!self.armed_) return 0;
        auto* statement = static_cast<sqlite3_stmt*>(handle);
        if (event == SQLITE_TRACE_PROFILE) {
            if (statement == self.ordered_) {
                self.increment(self.counts_.ordered_statement_ends);
                self.ordered_ = nullptr;
            }
            return 0;
        }
        if (event != SQLITE_TRACE_STMT) return 0;
        const auto* text = sqlite3_sql(statement);
        if (!text) return 0;
        const std::string_view sql(text);
        if (sql == "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival" ||
            sql == "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks WHERE arrival>?1 ORDER BY arrival") {
            if (self.ordered_ || self.counts_.ordered_statement_ends != 0) self.counts_.errors |= scan_error;
            self.increment(self.counts_.ordered_scans_started);
            self.ordered_ = statement;
        } else if (sql == "SELECT body,body_hash FROM blocks WHERE id=?1") self.point(&PointReads::bodies);
        else if (sql == "SELECT work,undo,state_hash FROM blocks WHERE id=?1") self.point(&PointReads::undo);
        else if (sql == "SELECT root FROM branch_roots WHERE block_id=?1") self.point(&PointReads::roots);
        else if (sql == "SELECT node FROM branch_nodes WHERE hash=?1") self.point(&PointReads::branch_nodes);
        else return 0;
        self.pinned(sqlite3_db_handle(statement));
        return 0;
    }

    std::array<char, max_path_bytes> filename_{};
    sqlite3* primary_ = nullptr;
    sqlite3_stmt* ordered_ = nullptr;
    Counts counts_;
    bool registered_ = false;
    bool armed_ = false;
};

} // namespace block_body_startup
