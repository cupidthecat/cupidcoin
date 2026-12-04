// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"
#include "chainstate_codec.hpp"
#include "chainstate_sqlite.hpp"
#include <sqlite3.h>

namespace cupid::chainstate_snapshot {

inline Bytes encode_size(std::uint64_t value) {
    Bytes result;
    for (unsigned index = 0; index < 8; ++index)
        result.push_back(static_cast<Byte>(value >> (index * 8)));
    return result;
}

// The commitment is computed only from locally validated index entries when
// exported. During restoration it authenticates the ordered prefix before any
// suffix validation can use its roots. Every record has fixed-width fields.
class RestartCommitment {
public:
    explicit RestartCommitment(const ConsensusParams& params) {
        const auto genesis = genesis_block(params);
        tip_ = block_id(genesis.header);
        work_ = block_work(genesis.header.bits);
        const auto encoded = chainstate_codec::parameters(params);
        digest_ = tagged_hash_parts("CupidCoin/restart-prefix/start/v1", {encoded, tip_});
    }
    void add(const AnchoredIndexRecord& record, const Hash& root) {
        const auto header = encode_header(record.header);
        const auto items = encode_size(record.undo_items);
        digest_ = tagged_hash_parts("CupidCoin/restart-prefix/record/v1",
            {digest_, record.id, header, record.body_hash, record.work, record.undo_hash, items, root});
        ++count_;
        if (record.work > work_) { tip_ = record.id; work_ = record.work; }
    }
    RestartAnchor finish() const {
        const auto count = encode_size(count_);
        return {count_, tagged_hash_parts("CupidCoin/restart-prefix/end/v1", {digest_, count, tip_})};
    }
private:
    Hash digest_{}, tip_{};
    Work work_{};
    std::uint64_t count_ = 0;
};

// Translate only storage work. The consumer's consensus errors and allocation
// failures must keep their original types.
template<class Read> decltype(auto) coin_view_read(Read&& read) {
    try {
        return read();
    } catch (const CoinViewError&) {
        throw;
    } catch (const Error& error) {
        throw CoinViewError(error.what());
    }
}

class CoinViewScope {
public:
    virtual ~CoinViewScope() = default;
    virtual void require_pinned() const = 0;
};

/** Own the connection's read transaction for one synchronous callback. No write
 * is allowed on this connection until every lookup statement has finished.
 */
class ReadTransactionScope final : public CoinViewScope {
public:
    ReadTransactionScope(sqlite3* database, bool& active, bool& failed)
        : database_(database), active_(active), failed_(failed) {
        if (active_) throw CoinViewError("a chainstate coin view is already active");
        if (!idle()) {
            failed_ = true;
            throw CoinViewError("chainstate has an unexpected transaction; reopen the node");
        }
        active_ = true;
        try {
            coin_view_read([&] { chainstate_sqlite::execute(database_, "BEGIN"); });
        } catch (...) {
            close();
            throw;
        }
    }
    ~ReadTransactionScope() override { close(); }
    ReadTransactionScope(const ReadTransactionScope&) = delete;
    ReadTransactionScope& operator=(const ReadTransactionScope&) = delete;

    bool pinned() const noexcept {
        return !closed_ && sqlite3_get_autocommit(database_) == 0 &&
               sqlite3_txn_state(database_, "main") == SQLITE_TXN_READ;
    }
    void require_pinned() const override {
        if (!pinned()) throw CoinViewError("chainstate coin snapshot is no longer active");
    }
    bool close() noexcept {
        if (closed_) return cleanup_ok_;
        int result = SQLITE_OK;
        if (sqlite3_get_autocommit(database_) == 0)
            result = sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        const bool ended = idle();
        if (!ended) failed_ = true;
        cleanup_ok_ = result == SQLITE_OK && ended;
        active_ = false;
        closed_ = true;
        return cleanup_ok_;
    }
private:
    bool idle() const noexcept {
        return sqlite3_get_autocommit(database_) != 0 &&
               sqlite3_txn_state(database_, nullptr) == SQLITE_TXN_NONE;
    }
    sqlite3* database_;
    bool& active_;
    bool& failed_;
    bool closed_ = false;
    bool cleanup_ok_ = false;
};

} // namespace cupid::chainstate_snapshot
