// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "reorg_workspace.hpp"
#include "chainstate_sqlite.hpp"

#include <algorithm>
#include <limits>
#include <new>
#include <type_traits>
#include <utility>

namespace cupid::detail {
namespace {
using chainstate_sqlite::Statement;
using chainstate_sqlite::execute;
[[noreturn]] void corrupt(const char* message) { throw CoinViewError(message); }
struct Close { void operator()(sqlite3* database) const noexcept { sqlite3_close(database); } };

sqlite3_int64 number(sqlite3* database, const char* sql) {
    Statement query(database, sql);
    if (!query.row()) corrupt("missing reorganization workspace setting");
    const auto result = query.number(0);
    if (query.row()) corrupt("duplicate reorganization workspace setting");
    return result;
}

SelectedStateCounts next_counts(SelectedStateCounts counts, const LedgerDelta& delta, bool reverse) {
    const auto removed = reverse ? delta.created.size() : delta.spent.size();
    const auto added = reverse ? delta.spent.size() : delta.created.size();
    if (removed > counts.coins) corrupt("reorganization coin count underflow");
    counts.coins -= removed;
    if (added > std::numeric_limits<std::size_t>::max() - counts.coins)
        corrupt("reorganization coin count overflow");
    counts.coins += added;
    if (reverse) {
        if (delta.transaction_ids.size() > counts.transaction_ids)
            corrupt("reorganization history count underflow");
        counts.transaction_ids -= delta.transaction_ids.size();
    } else {
        if (delta.transaction_ids.size() > std::numeric_limits<std::size_t>::max() - counts.transaction_ids)
            corrupt("reorganization history count overflow");
        counts.transaction_ids += delta.transaction_ids.size();
    }
    return counts;
}
} // namespace

struct ReorgWorkspace::Impl final : BranchNodeStore {
    enum class Phase { idle, composing, sealed };
    bool& failed;
    std::unique_ptr<sqlite3, Close> database;
    const BranchNodeStore* primary = nullptr;
    mutable std::optional<Statement> read_query, write_query;
    Hash current_root{};
    SelectedStateCounts current_counts{};
    Phase phase = Phase::idle;

    explicit Impl(bool& unavailable) : failed(unavailable) {
        if (failed) corrupt("reorganization workspace owner is unavailable; reopen the node");
        if (sqlite3_compileoption_used("TEMP_STORE=3"))
            corrupt("reorganization workspace requires file-backed temporary storage");
        sqlite3* opened = nullptr;
        const auto status = sqlite3_open_v2("", &opened, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                                           SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_FULLMUTEX, nullptr);
        database.reset(opened);
        if (status != SQLITE_OK) corrupt("cannot open private reorganization workspace");
        sqlite3_limit(db(), SQLITE_LIMIT_LENGTH, 4096);
        if (sqlite3_db_config(db(), SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
            corrupt("cannot configure reorganization workspace");
        execute(db(), "PRAGMA trusted_schema=OFF; PRAGMA temp_store=FILE; PRAGMA cache_size=-1024;"
                      "PRAGMA cache_spill=ON; PRAGMA mmap_size=0; PRAGMA synchronous=OFF");
        if (number(db(), "PRAGMA temp_store") != 1 ||
            number(db(), "PRAGMA cache_size") != -REORG_WORKSPACE_CACHE_KIB ||
            number(db(), "PRAGMA cache_spill") <= 0)
            corrupt("cannot configure reorganization page cache");
        static_assert(MAX_BRANCH_NODE_BYTES == 152);
        execute(db(), "CREATE TABLE reorg_nodes(hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
                      "node BLOB NOT NULL CHECK(length(node)>0 AND length(node)<=152)) WITHOUT ROWID");
        check();
    }
    sqlite3* db() const noexcept { return database.get(); }
    void check() const {
        const bool composing = phase == Phase::composing;
        if (failed || (sqlite3_get_autocommit(db()) == 0) != composing ||
            sqlite3_txn_state(db(), "main") != (composing ? SQLITE_TXN_WRITE : SQLITE_TXN_NONE))
            corrupt("reorganization workspace is unavailable; reopen the node");
    }
    void require_readable() const override {
        if (!primary || phase == Phase::idle) corrupt("reorganization workspace has no bound primary view");
        primary->require_readable();
        check();
    }
    void release() const noexcept {
        read_query.reset();
        write_query.reset();
    }
    template<class Action> auto run(Action&& action) -> std::invoke_result_t<Action> {
        try {
            check();
            if constexpr (std::is_void_v<std::invoke_result_t<Action>>) {
                std::forward<Action>(action)();
                check();
            } else {
                auto result = std::forward<Action>(action)();
                check();
                return result;
            }
        } catch (const std::bad_alloc&) {
            release();
            throw;
        } catch (const CoinViewError&) {
            failed = true;
            release();
            throw;
        } catch (const Error& error) {
            failed = true;
            release();
            throw CoinViewError(error.what());
        } catch (...) {
            failed = true;
            release();
            throw;
        }
    }
    Bytes read(const Hash& id) const override {
        require_readable();
        if (!read_query) read_query.emplace(db(), "SELECT node FROM reorg_nodes WHERE hash=?1");
        read_query->bytes(1, id);
        if (!read_query->row()) {
            read_query->reset();
            // Only a completed missing-row result permits fallback. A malformed
            // row, read failure or bad hash must never be hidden by the primary.
            return primary->read(id);
        }
        auto bytes = read_query->bytes(0, MAX_BRANCH_NODE_BYTES);
        if (bytes.empty() || read_query->row()) corrupt("invalid reorganization node row");
        read_query->reset();
        return bytes;
    }
    void put(const Hash& id, std::span<const Byte> bytes) override {
        require_readable();
        if (phase != Phase::composing) corrupt("sealed reorganization workspace cannot change");
        if (bytes.empty() || bytes.size() > MAX_BRANCH_NODE_BYTES)
            corrupt("reorganization node exceeds its encoding bound");
        if (!write_query) write_query.emplace(db(),
            "INSERT INTO reorg_nodes(hash,node) VALUES(?1,?2) ON CONFLICT(hash) DO NOTHING");
        write_query->bytes(1, id);
        write_query->bytes(2, bytes);
        write_query->done();
        const auto changed = sqlite3_changes(db());
        write_query->reset();
        if (changed != 0 && changed != 1) corrupt("unexpected reorganization node insertion count");
        if (!std::ranges::equal(read(id), bytes))
            corrupt("stored reorganization node differs from computed content");
    }
    void transition(const LedgerDelta& delta, BranchDeltaDirection direction) {
        run([&] {
            require_readable();
            if (phase != Phase::composing) corrupt("sealed reorganization workspace cannot change");
            const auto updated = next_counts(current_counts, delta, direction == BranchDeltaDirection::reverse);
            const auto root = apply_branch_delta(*this, current_root, delta, direction);
            if (is_zero(root) != (updated.coins == 0 && updated.transaction_ids == 0))
                corrupt("reorganization root and cardinalities disagree");
            current_root = root;
            current_counts = updated;
        });
    }
};

ReorgWorkspace::ReorgWorkspace(bool& failed) {
    try { impl_ = std::make_unique<Impl>(failed); }
    catch (const std::bad_alloc&) { throw; }
    catch (const CoinViewError&) { failed = true; throw; }
    catch (const Error& error) { failed = true; throw CoinViewError(error.what()); }
    catch (...) { failed = true; throw; }
}
ReorgWorkspace::~ReorgWorkspace() = default;

void ReorgWorkspace::begin(const BranchNodeStore& primary, const Hash& old_root, SelectedStateCounts counts) {
    auto& state = *impl_;
    state.run([&] {
        if (state.phase == Impl::Phase::composing) corrupt("reorganization workspace already has a writer");
        primary.require_readable();
        state.release();
        state.primary = nullptr;
        state.phase = Impl::Phase::composing;
        execute(state.db(), "BEGIN IMMEDIATE");
        execute(state.db(), "DELETE FROM reorg_nodes");
        state.primary = &primary;
        state.current_root = old_root;
        state.current_counts = counts;
        if (is_zero(old_root) != (counts.coins == 0 && counts.transaction_ids == 0))
            corrupt("initial reorganization root and cardinalities disagree");
        (void)PersistentBranchView(state, old_root).empty();
    });
}
void ReorgWorkspace::bind(const BranchNodeStore& primary) {
    auto& state = *impl_;
    state.run([&] {
        if (state.phase != Impl::Phase::sealed || state.primary)
            corrupt("reorganization workspace cannot bind another primary view");
        primary.require_readable();
        state.primary = &primary;
    });
}
void ReorgWorkspace::unbind() noexcept {
    impl_->release();
    impl_->primary = nullptr;
}
void ReorgWorkspace::abort() noexcept {
    auto& state = *impl_;
    unbind();
    if (state.phase == Impl::Phase::composing) {
        if (sqlite3_get_autocommit(state.db()) == 0 &&
            sqlite3_exec(state.db(), "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK)
            state.failed = true;
        if (sqlite3_get_autocommit(state.db()) == 0 || sqlite3_txn_state(state.db(), "main") != SQLITE_TXN_NONE) {
            state.failed = true;
            return;
        }
        state.phase = Impl::Phase::idle;
        state.current_root = {};
        state.current_counts = {};
    }
    if (sqlite3_get_autocommit(state.db()) == 0 || sqlite3_txn_state(state.db(), "main") != SQLITE_TXN_NONE)
        state.failed = true;
}
void ReorgWorkspace::disconnect(const LedgerDelta& delta) {
    impl_->transition(delta, BranchDeltaDirection::reverse);
}
void ReorgWorkspace::connect(const LedgerDelta& delta) {
    impl_->transition(delta, BranchDeltaDirection::forward);
}
Hash ReorgWorkspace::root() const noexcept { return impl_->current_root; }
SelectedStateCounts ReorgWorkspace::counts() const noexcept { return impl_->current_counts; }
void ReorgWorkspace::seal() {
    auto& state = *impl_;
    state.run([&] {
        state.require_readable();
        if (state.phase != Impl::Phase::composing) corrupt("reorganization workspace is not composing");
        state.release();
        execute(state.db(), "COMMIT");
        state.phase = Impl::Phase::sealed;
    });
}
std::optional<Coin> ReorgWorkspace::coin(const OutPoint& point) const {
    auto& state = *impl_;
    return state.run([&] {
        state.require_readable();
        return PersistentBranchView(state, state.current_root).coin(point);
    });
}
bool ReorgWorkspace::contains_transaction(const Hash& id) const {
    auto& state = *impl_;
    return state.run([&] {
        state.require_readable();
        return PersistentBranchView(state, state.current_root).contains_transaction(id);
    });
}
bool ReorgWorkspace::empty() const {
    auto& state = *impl_;
    return state.run([&] {
        state.require_readable();
        return PersistentBranchView(state, state.current_root).empty();
    });
}
} // namespace cupid::detail
