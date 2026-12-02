// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <cerrno>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace branch_test;

struct QueryCost {
    int calls = 0;
    int steps = 0;
    int scans = 0;
    static int profile(unsigned, void* context, void* statement, void*) noexcept {
        auto* sql = static_cast<sqlite3_stmt*>(statement);
        const char* text = sqlite3_sql(sql);
        if (text && std::string_view(text).starts_with("SELECT outpoint,value,checksum FROM coins")) {
            auto& cost = *static_cast<QueryCost*>(context);
            ++cost.calls;
            cost.steps += sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_VM_STEP, 0);
            cost.scans += sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
        }
        return 0;
    }
};

void balance_is(const Node& node, const Hash& owner, Amount confirmed, Amount mature) {
    const auto actual = node.balances(owner);
    require(actual.confirmed == confirmed && actual.mature_next_block == mature, "owner balances");
}

enum class CrashAt { before_commit, after_commit };

void interrupt_upgrade(const std::filesystem::path& directory, CrashAt boundary) {
    // The parent closes every database handle before forking. Install the
    // hook after opening the store so it observes the schema upgrade itself.
    const auto child = ::fork();
    if (child < 0) throw Error("cannot fork database upgrade test");
    if (child == 0) {
        try {
            ConnectionCapture capture;
            BlockLog log(directory, block_id(genesis_block(params).header), params.network);
            Chainstate store(directory, params);
            Chain chain(params);
            if (boundary == CrashAt::before_commit) {
                sqlite3_commit_hook(capture.get(), [](void*) -> int { ::_exit(88); }, nullptr);
            } else {
                sqlite3_wal_hook(capture.get(), [](void*, sqlite3*, const char*, int) -> int { ::_exit(88); }, nullptr);
            }
            store.load(chain, log, ChainstateMode::normal);
            ::_exit(89);
        } catch (...) { ::_exit(90); }
    }
    int status = 0;
    pid_t finished;
    do { finished = ::waitpid(child, &status, 0); } while (finished < 0 && errno == EINTR);
    require(finished == child && WIFEXITED(status) && WEXITSTATUS(status) == 88,
            "child exited inside the chosen SQLite commit hook");
}

void indexed_cost_and_migration(const std::filesystem::path& directory, const Hash& owner, const Hash& other) {
    Hash tip;
    {
        ConnectionCapture capture;
        Node node(directory, params);
        node.mine(owner, now);
        auto* db = capture.get();
        QueryCost before;
        require(sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &before) == SQLITE_OK, "start trace");
        balance_is(node, owner, 50 * COIN, 50 * COIN);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        for (std::size_t i = 0; i < 32; ++i) {
            auto block = candidate(node.chain().tip_header(), other, i, {}, 0,
                                   std::vector<Amount>(MAX_OUTPUTS, 1));
            node.accept_block(block, now + 10000);
        }
        QueryCost after;
        sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &after);
        balance_is(node, owner, 50 * COIN, 50 * COIN);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        std::cout << "owner queries, VM steps, full-scan steps before/after: "
                  << before.calls << "/" << after.calls << ", " << before.steps << "/" << after.steps
                  << ", " << before.scans << "/" << after.scans << '\n';
        require(before.calls == 1 && after.calls == 1 && before.scans == 0 && after.scans == 0 &&
                before.steps > 0 && after.steps >= before.steps && after.steps <= before.steps + 1,
                "one index seek with at most one extra comparison at the end of the owner's range");
        QueryCost control;
        sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &control);
        // Unary + preserves the BLOB value and disqualifies the indexed WHERE term.
        Database(db).execute("SELECT outpoint,value,checksum FROM coins WHERE +substr(value,11,48)=" +
                             blob(owner));
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        std::cout << "control full-scan steps: " << control.scans << '\n';
        require(control.calls == 1 && control.scans >= 4096, "full table control reaches unrelated outputs");
        tip = node.chain().tip();
    }
    {
        Database old(directory);
        const auto free_before = old.scalar("PRAGMA freelist_count");
        old.execute("BEGIN; DROP INDEX coins_by_owner; PRAGMA user_version=1; COMMIT");
        const auto released = old.scalar("PRAGMA freelist_count") - free_before;
        require(released > 0, "removing the owner index releases database pages");
        std::cout << "owner index pages released: " << released
                  << ", SQLite page size: " << old.scalar("PRAGMA page_size") << '\n';
    }
    // Deny the version publication after the index build. SQLite must leave
    // the original schema intact for the next opener.
    const auto deny_version = [](void*, int action, const char* name, const char* value,
                                 const char*, const char*) -> int {
        if (action == SQLITE_PRAGMA && name && std::string_view(name) == "user_version" && value)
            return SQLITE_DENY;
        return SQLITE_OK;
    };
    {
        ConnectionCapture capture;
        BlockLog log(directory, block_id(genesis_block(params).header), params.network);
        Chainstate store(directory, params);
        Chain chain(params);
        require(sqlite3_set_authorizer(capture.get(), deny_version, nullptr) == SQLITE_OK, "arm upgrade fault");
        rejects("schema version write denied", [&] { store.load(chain, log, ChainstateMode::normal); });
    }
    interrupt_upgrade(directory, CrashAt::before_commit);
    {
        Database old(directory);
        require(old.scalar("PRAGMA user_version") == 1 &&
                old.scalar("SELECT count(*) FROM sqlite_schema WHERE name='coins_by_owner'") == 0 &&
                old.tip() == tip, "interrupted upgrade preserves old format and selected tip");
    }
    {
        Node upgraded(directory, params);
        require(upgraded.loaded_chainstate() && upgraded.replayed_blocks() == 0 &&
                upgraded.chain().tip() == tip, "populated v1 upgrades without block replay");
        balance_is(upgraded, owner, 50 * COIN, 50 * COIN);
        balance_is(upgraded, other, 4096, 4096);
        balance_is(upgraded, Hash{}, 0, 0);
    }
    {
        Database damaged(directory);
        require(damaged.scalar("PRAGMA user_version") == 2, "new schema durable");
        damaged.execute("BEGIN; DROP INDEX coins_by_owner; PRAGMA user_version=1; COMMIT");
    }
    interrupt_upgrade(directory, CrashAt::after_commit);
    {
        Database recovered(directory);
        require(recovered.scalar("PRAGMA user_version") == 2 && recovered.tip() == tip &&
                recovered.scalar("SELECT count(*) FROM sqlite_schema WHERE name='coins_by_owner'") == 1,
                "committed index and schema version survive process exit before any node can retry");
    }
    {
        Node recovered(directory, params);
        require(recovered.chain().tip() == tip && recovered.replayed_blocks() == 0,
                "committed WAL recovers the selected tip and owner index without block replay");
        balance_is(recovered, other, 4096, 4096);
    }
    {
        Database damaged(directory);
        damaged.execute("DROP INDEX coins_by_owner; CREATE INDEX coins_by_owner ON coins(checksum)");
    }
    rejects("wrong owner index fails closed", [&] { Node failed(directory, params); }, "owner index definition");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        balance_is(repaired, other, 4096, 4096);
        require(repaired.chain().tip() == tip, "index repair preserves selected tip");
    }
    Node reopened(directory, params);
    balance_is(reopened, owner, 50 * COIN, 50 * COIN);
}

void forks_and_reads(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    Forks fixture(alice, bob);
    Node node(directory, params);
    for (const auto* candidate : fixture.order()) {
        node.accept_block(*candidate, now);
        const auto& expected = fixture.states.at(node.chain().tip());
        for (const auto& owner : {alice.owner(), bob.owner()}) {
            Amount total = 0;
            for (const auto& [_, coin] : expected.coins)
                if (coin.output.owner == owner) total += coin.output.amount;
            balance_is(node, owner, total, total);
        }
    }
    Database writer(directory);
    auto entry = node.chain().ledger().coins.begin();
    const auto owner = entry->second.output.owner;
    const auto key = blob(stored_point(entry->first));
    writer.execute("UPDATE coins SET checksum=zeroblob(48) WHERE outpoint=" + key);
    operational_rejection("damaged returned row", [&] { (void)node.balances(owner); });
    auto different = entry->second;
    ++different.output.amount;
    writer.put_coin(entry->first, different);
    operational_rejection("checksummed coin disagrees with selected ledger", [&] { (void)node.balances(owner); });
    rejects("mirror disagreement requires reopen", [&] { (void)node.chain(); }, "reopen");
}

void snapshot_lifetime(const std::filesystem::path& directory, const Hash& owner) {
    ConnectionCapture capture;
    StoredChain store(directory);
    const auto reward = candidate(store.chain.tip_header(), owner, 0, {}, 0, std::vector<Amount>{1000, 2000});
    store.add(reward);
    auto* reader = capture.get();
    Database writer(directory);
    Amount total = 0;
    store.storage.for_owner_coins(store.chain, owner, [&](const OutPoint&, const Coin& coin) {
        if (total == 0) {
            writer.execute("UPDATE coins SET checksum=zeroblob(48)");
            operational_rejection("nested owner query", [&] {
                store.storage.for_owner_coins(store.chain, owner, [](const auto&, const auto&) {});
            });
        }
        total += coin.output.amount;
    });
    require(total == 3000, "both rows came from the snapshot pinned before the concurrent commit");
    require_closed(reader);
    operational_rejection("a fresh owner read sees the committed checksum change", [&] {
        store.storage.for_owner_coins(store.chain, owner, [](const auto&, const auto&) {});
    });
    require_closed(reader);
    for (const auto& [point, value] : store.chain.ledger().coins) writer.put_coin(point, value);
    struct Cancel {};
    try {
        store.storage.for_owner_coins(store.chain, owner, [](const auto&, const auto&) { throw Cancel{}; });
        throw Error("owner query swallowed its consumer's exception");
    } catch (const Cancel&) {
        require_closed(reader);
    }
    Chain stale(params);
    operational_rejection("wallet snapshot for the wrong tip", [&] {
        store.storage.for_owner_coins(stale, owner, [](const auto&, const auto&) {});
    });
    require_closed(reader);
    writer.checkpoint();
}

void maturity_boundary(const std::filesystem::path& directory, const Hash& owner) {
    auto delayed = params;
    delayed.coinbase_maturity = 3;
    Node node(directory, delayed);
    node.mine(owner, now);
    node.mine(owner, now);
    balance_is(node, owner, 100 * COIN, 0);
    node.mine(owner, now);
    balance_is(node, owner, 150 * COIN, 50 * COIN);
}
}

int main() {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        indexed_cost_and_migration(temporary.path / "index", alice.owner(), bob.owner());
        forks_and_reads(temporary.path / "forks", alice, bob);
        snapshot_lifetime(temporary.path / "snapshots", alice.owner());
        maturity_boundary(temporary.path / "maturity", alice.owner());
        std::cout << checks << " owner balance checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
