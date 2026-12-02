// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_runtime_support.hpp"

namespace runtime_test {
enum class SqlFailure { read_once, insert_once, refused_cleanup, read_and_stop };
class SqlFault {
public:
    SqlFault(sqlite3* database, SqlFailure mode, RunControl* control = nullptr)
        : database_(database), mode_(mode), control_(control) {
        if (sqlite3_set_authorizer(database_, invoke, this) != SQLITE_OK) throw Error("cannot install runtime SQL fixture");
    }
    ~SqlFault() { sqlite3_set_authorizer(database_, nullptr, nullptr); }
    std::size_t failures = 0, refused_rollbacks = 0;
private:
    static int invoke(void* context, int action, const char* first, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<SqlFault*>(context);
        const auto name = first ? std::string_view(first) : std::string_view{};
        if (self.mode_ == SqlFailure::refused_cleanup && self.failures != 0 &&
            action == SQLITE_TRANSACTION && name == "ROLLBACK") {
            ++self.refused_rollbacks;
            return SQLITE_DENY;
        }
        const bool read = action == SQLITE_READ && name == "coins";
        const bool insert = action == SQLITE_INSERT && name == "blocks";
        const bool matches = self.mode_ == SqlFailure::insert_once ? insert : read;
        if (matches && self.failures == 0) {
            ++self.failures;
            if (self.mode_ == SqlFailure::read_and_stop && self.control_) self.control_->request_stop();
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    sqlite3* database_;
    SqlFailure mode_;
    RunControl* control_;
};
enum class AckAction { veto, error_after_commit, stop_after_commit, deny_allocation };
class AckFault {
public:
    AckFault(sqlite3* database, AckAction action, RunControl* control = nullptr)
        : database_(database), action_(action), control_(control) {
        if (action_ == AckAction::veto) sqlite3_commit_hook(database_, commit, this);
        else sqlite3_wal_hook(database_, wal, this);
    }
    ~AckFault() {
        if (action_ == AckAction::veto) sqlite3_commit_hook(database_, nullptr, nullptr);
        else { sqlite3_wal_hook(database_, nullptr, nullptr); sqlite3_wal_autocheckpoint(database_, 1000); }
    }
    std::size_t calls = 0;
private:
    static int commit(void* context) noexcept {
        ++static_cast<AckFault*>(context)->calls;
        return 1;
    }
    static int wal(void* context, sqlite3*, const char*, int) noexcept {
        auto& self = *static_cast<AckFault*>(context);
        ++self.calls;
        // Notification hooks do not query or change SQLite state.
        if (self.action_ == AckAction::error_after_commit) return SQLITE_IOERR;
        if (self.action_ == AckAction::stop_after_commit) self.control_->request_stop();
        if (self.action_ == AckAction::deny_allocation) {
            allocation_fault::enabled = true;
            allocation_fault::remaining = 0;
        }
        return SQLITE_OK;
    }
    sqlite3* database_;
    AckAction action_;
    RunControl* control_;
};
struct SignedUnit {
    Block funding, next;
    Transaction transaction;
    Ledger before, after;
    SignedUnit(const KeyPair& key, const KeyPair& recipient, const ConsensusParams& params, std::uint64_t tag) {
        funding = block(genesis_block(params).header, key.owner(), params, tag);
        transaction = payment(funding, key, recipient.owner());
        next = block(funding.header, recipient.owner(), params, tag + 1, {transaction}, 1000);
        expected_apply(before, funding);
        after = before;
        expected_apply(after, next);
    }
};
} // namespace runtime_test
