// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "persistent_undo.hpp"
#include "chainstate_codec.hpp"
#include "chainstate_sqlite.hpp"
#include "chainstate_undo_omission.hpp"
#include <sqlite3.h>
#include <algorithm>

namespace cupid::detail {
namespace {
namespace codec = chainstate_codec;
namespace omitted = chainstate_undo_omission;

[[noreturn]] void query_error(sqlite3* db) {
    throw CoinViewError("read persistent undo: " + std::string(sqlite3_errmsg(db)));
}
class Query {
public:
    Query(sqlite3* database, const Hash& id) : database_(database) {
        sqlite3_stmt* statement = nullptr;
        const auto rc = sqlite3_prepare_v2(database,
            "SELECT work,undo,state_hash FROM blocks WHERE id=?1", -1, &statement, nullptr);
        statement_.reset(statement);
        if (rc != SQLITE_OK ||
            sqlite3_bind_blob(statement_.get(), 1, id.data(), static_cast<int>(id.size()),
                              SQLITE_TRANSIENT) != SQLITE_OK)
            query_error(database_);
    }
    bool row() {
        const auto rc = sqlite3_step(statement_.get());
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        query_error(database_);
    }
    std::span<const Byte> bytes(int column, std::size_t maximum) const {
        if (sqlite3_column_type(statement_.get(), column) != SQLITE_BLOB)
            throw CoinViewError("persistent undo has the wrong storage type");
        const auto size = sqlite3_column_bytes(statement_.get(), column);
        if (size < 0 || static_cast<std::size_t>(size) > maximum)
            throw CoinViewError("persistent undo exceeds its byte limit");
        if (size == 0) return {};
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(statement_.get(), column));
        if (!data) query_error(database_);
        return {data, static_cast<std::size_t>(size)};
    }
private:
    struct Finalize {
        void operator()(sqlite3_stmt* statement) const noexcept { sqlite3_finalize(statement); }
    };
    sqlite3* database_;
    std::unique_ptr<sqlite3_stmt, Finalize> statement_;
};

class SqliteUndoSource final : public UndoSource {
public:
    SqliteUndoSource(sqlite3* database, const bool& loaded, const bool& operation_active, bool& failed,
                     const std::optional<std::uint64_t>& omission_prefix, UndoReplay replay)
        : database_(database), loaded_(loaded), operation_active_(operation_active), failed_(failed),
          omission_prefix_(omission_prefix), replay_(std::move(replay)) {}

    std::shared_ptr<const LedgerDelta> read(const Chain& chain, const Hash& id, const Work& work,
                                           const Hash& expected_hash) const override {
        if (failed_) throw CoinViewError("chainstate is unavailable; reopen the node");
        const auto before = sqlite3_txn_state(database_, "main");
        const bool autocommit = sqlite3_get_autocommit(database_) != 0;
        const bool owned = operation_active_ || !loaded_;
        // A cached startup pins the read snapshot before its first delta
        // lookup. A normal standalone read uses a single implicit snapshot.
        if (owned ? (autocommit || before == SQLITE_TXN_NONE)
                  : (!autocommit || before != SQLITE_TXN_NONE))
            lost_transaction();
        const auto require_snapshot = [&] {
            if ((sqlite3_get_autocommit(database_) != 0) != autocommit ||
                sqlite3_txn_state(database_, "main") != before)
                lost_transaction();
        };
        std::shared_ptr<const LedgerDelta> result;
        std::optional<std::size_t> omitted_items;
        try {
            Query query(database_, id);
            if (!query.row()) throw CoinViewError("persistent undo record is missing");
            const auto stored_work = query.bytes(0, work.size());
            const auto undo = query.bytes(1, codec::MAX_DELTA_BYTES);
            const auto hash = query.bytes(2, expected_hash.size());
            if (!std::ranges::equal(stored_work, work) || !std::ranges::equal(hash, expected_hash))
                throw CoinViewError("persistent undo commitment differs from the loaded chain index");
            if (omission_prefix_ && undo.size() == omitted::SIZE) {
                // The original read still owns its snapshot while the marker
                // path looks up the arrival. Retained undo needs no extra read.
                chainstate_sqlite::Statement index(database_, "SELECT arrival FROM blocks WHERE id=?1");
                index.bytes(1, id);
                if (!index.row()) throw CoinViewError("persistent undo arrival is missing");
                const auto position = index.number(0);
                if (position <= 0 || index.row()) throw CoinViewError("persistent undo has an invalid arrival");
                const auto arrival = static_cast<std::uint64_t>(position);
                if (arrival > *omission_prefix_) throw CoinViewError("undo omission is outside the restart anchor");
                omitted_items = omitted::check(undo, arrival, id, expected_hash);
            } else {
                if (codec::state_hash(id, work, undo) != expected_hash)
                    throw CoinViewError("persistent undo commitment differs from the loaded chain index");
                result = std::make_shared<const LedgerDelta>(codec::delta(undo));
            }
            if (query.row()) throw CoinViewError("persistent undo record is duplicated");
        } catch (const CoinViewError&) {
            throw;
        } catch (const Error& error) {
            throw CoinViewError(error.what());
        }
        // The statement is now finalized. Preserve the existing transaction;
        // do not acquire or silently substitute a different snapshot.
        require_snapshot();
        if (omitted_items) {
            auto delta = replay_(chain, id, *omitted_items);
            if (undo_commitment(id, work, delta) != expected_hash)
                throw CoinViewError("replayed undo differs from the loaded chain index");
            require_snapshot();
            result = std::make_shared<const LedgerDelta>(std::move(delta));
        }
        return result;
    }
private:
    [[noreturn]] void lost_transaction() const {
        failed_ = true;
        throw CoinViewError("persistent undo transaction is unavailable; reopen the node");
    }
    sqlite3* database_;
    const bool& loaded_;
    const bool& operation_active_;
    bool& failed_;
    const std::optional<std::uint64_t>& omission_prefix_;
    UndoReplay replay_;
};
} // namespace

std::shared_ptr<const UndoSource> make_undo_source(sqlite3* database, const bool& loaded,
                                                  const bool& operation_active, bool& failed,
                                                  const std::optional<std::uint64_t>& omission_prefix,
                                                  UndoReplay replay) {
    return std::make_shared<const SqliteUndoSource>(database, loaded, operation_active, failed, omission_prefix,
                                                   std::move(replay));
}
Hash undo_commitment(const Hash& id, const Work& work, const LedgerDelta& delta) {
    return codec::state_hash(id, work, codec::delta(delta));
}
} // namespace cupid::detail
