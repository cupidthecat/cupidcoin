// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "chainstate_snapshot.hpp"
#include "chainstate_sqlite.hpp"
#include "persistent_branch_tree.hpp"
#include <algorithm>
#include <optional>
#include <sqlite3.h>

namespace cupid::detail {
/** A tree operation owns at most two prepared statements and retains no
 * decoded node cache. Every lookup checks the pinned transaction and every
 * existing content-addressed row is compared byte-for-byte on deduplication.
 */
class SqliteBranchNodes final : public BranchNodeStore {
public:
    SqliteBranchNodes(sqlite3* database, bool writing,
                      const chainstate_snapshot::CoinViewScope* scope = nullptr)
        : database_(database), writing_(writing), scope_(scope) {}

    void require_readable() const override { require_transaction(); }

    Bytes read(const Hash& id) const override {
        require_transaction();
        return chainstate_snapshot::coin_view_read([&] {
            try {
                if (!read_) read_.emplace(database_, "SELECT node FROM branch_nodes WHERE hash=?1");
                read_->bytes(1, id);
                if (!read_->row()) throw Error("authenticated branch node is missing");
                auto bytes = read_->bytes(0, MAX_BRANCH_NODE_BYTES);
                if (read_->row()) throw Error("duplicate authenticated branch node");
                read_->reset();
                return bytes;
            } catch (...) { read_.reset(); throw; }
        });
    }

    void put(const Hash& id, std::span<const Byte> bytes) override {
        require_transaction();
        if (writing_) {
            chainstate_snapshot::coin_view_read([&] {
                try {
                    if (!write_) write_.emplace(database_,
                        "INSERT INTO branch_nodes(hash,node) VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
                    write_->bytes(1, id);
                    write_->bytes(2, bytes);
                    write_->done();
                    const auto count = sqlite3_changes(database_);
                    write_->reset();
                    if (count != 0 && count != 1) throw Error("unexpected branch node insertion count");
                    inserted_ += static_cast<std::size_t>(count);
                } catch (...) { write_.reset(); throw; }
            });
        }
        // Even a new row is reread: an unexpected trigger or conflicting
        // content cannot stand in for the computed canonical bytes.
        if (!std::ranges::equal(read(id), bytes))
            throw CoinViewError("stored branch node differs from computed content");
    }

    std::size_t inserted() const noexcept { return inserted_; }
    void release_statements() const noexcept { read_.reset(); write_.reset(); }
private:
    void require_transaction() const {
        if (scope_) scope_->require_pinned();
        if (sqlite3_get_autocommit(database_) != 0 ||
            sqlite3_txn_state(database_, "main") == SQLITE_TXN_NONE ||
            (writing_ && sqlite3_txn_state(database_, "main") != SQLITE_TXN_WRITE))
            throw CoinViewError("authenticated branch state requires a pinned transaction");
    }
    sqlite3* database_;
    bool writing_;
    const chainstate_snapshot::CoinViewScope* scope_;
    mutable std::optional<chainstate_sqlite::Statement> read_, write_;
    std::size_t inserted_ = 0;
};
} // namespace cupid::detail
