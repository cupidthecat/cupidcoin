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
    int owner_calls = 0;
    int owner_steps = 0;
    int owner_sorts = 0;
    static int profile(unsigned, void* context, void* statement, void*) noexcept {
        auto* sql = static_cast<sqlite3_stmt*>(statement);
        const char* text = sqlite3_sql(sql);
        if (text && std::string_view(text).starts_with("SELECT outpoint,value,checksum FROM coins")) {
            auto& cost = *static_cast<QueryCost*>(context);
            ++cost.calls;
            const auto steps = sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_VM_STEP, 0);
            cost.steps += steps;
            cost.scans += sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_FULLSCAN_STEP, 0);
            if (std::string_view(text).find("INDEXED BY coins_by_owner") != std::string_view::npos) {
                ++cost.owner_calls;
                cost.owner_steps += steps;
                cost.owner_sorts += sqlite3_stmt_status(sql, SQLITE_STMTSTATUS_SORT, 0);
            }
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

void indexed_cost_and_migration(const std::filesystem::path& directory, const KeyPair& key, const Hash& other) {
    const auto owner = key.owner();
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
        const auto payment_cost = [&] {
            QueryCost cost;
            sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &cost);
            const auto payment = node.payment(key, other, 1000, 10);
            sqlite3_trace_v2(db, 0, nullptr, nullptr);
            require(payment.inputs.size() == 1 && payment.outputs.size() == 2 && cost.calls == 4 &&
                    cost.owner_calls == 1 && cost.scans == 0,
                    "payment queries its owner, signed input and both prospective output identities");
            return cost;
        };
        const auto payment_before = payment_cost();
        for (std::size_t i = 0; i < 32; ++i) {
            auto block = candidate(node.chain().tip_header(), other, i, {}, 0,
                                   std::vector<Amount>(MAX_OUTPUTS, 1));
            node.accept_block(block, now + 10000);
        }
        QueryCost after;
        sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &after);
        balance_is(node, owner, 50 * COIN, 50 * COIN);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        const auto payment_after = payment_cost();
        require(payment_after.owner_steps <= payment_before.owner_steps + 1,
                "unrelated outputs add at most one range-end comparison during input selection");
        std::cout << "payment owner-query VM steps before/after: " << payment_before.owner_steps
                  << "/" << payment_after.owner_steps << '\n';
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

void maturity_boundary(const std::filesystem::path& directory, const KeyPair& key, const Hash& recipient) {
    const auto owner = key.owner();
    auto delayed = params;
    delayed.coinbase_maturity = 3;
    Node node(directory, delayed);
    node.mine(owner, now);
    node.mine(owner, now);
    balance_is(node, owner, 100 * COIN, 0);
    rejects("immature funds cannot supply a wallet payment", [&] {
        (void)node.payment(key, recipient, COIN, 1);
    }, "insufficient");
    node.mine(owner, now);
    balance_is(node, owner, 150 * COIN, 50 * COIN);
    require(node.payment(key, recipient, COIN, 1).inputs.size() == 1,
            "wallet can spend the first reward exactly at next-block maturity");
}

std::vector<OutPoint> fund_fragmented(Node& node, const Hash& owner) {
    std::vector<Amount> amounts(MAX_OUTPUTS, 1);
    amounts.back() = 600;
    std::vector<OutPoint> large;
    for (unsigned i = 0; i < 2; ++i) {
        const auto block = candidate(node.chain().tip_header(), owner, i, {}, 0, amounts);
        node.accept_block(block, now);
        large.push_back(point(block.transactions.front(), static_cast<std::uint32_t>(amounts.size() - 1)));
    }
    std::sort(large.begin(), large.end());
    return large;
}

void selection_profile(const std::filesystem::path& directory, const KeyPair& key, const Hash& recipient) {
    Node node(directory, params);
    fund_fragmented(node, key.owner());
    for (const Amount amount : {99, 1199}) {
        std::cout << amount << " + fee 1: ";
        try {
            const auto tx = node.payment(key, recipient, amount, 1);
            require(check_transaction(tx, node.chain().ledger(), 3, params) == 1, "profile payment fee");
            std::cout << tx.inputs.size() << " inputs, " << encode_transaction(tx).size() << " bytes\n";
        } catch (const Error& error) {
            if (std::string_view(error.what()) != "insufficient mature, unreserved funds") throw;
            std::cout << error.what() << '\n';
        }
    }
}

void fragmented_payments(const std::filesystem::path& directory, const KeyPair& key, const Hash& recipient) {
    ConnectionCapture capture;
    Node node(directory, params);
    const auto large = fund_fragmented(node, key.owner());
    const auto exact = node.payment(key, recipient, 599, 1);
    require(exact.inputs.size() == 1 && exact.inputs.front().previous == large[0] && exact.outputs.size() == 1,
            "a single exact coin avoids change and breaks equal-value ties by outpoint");
    const auto pair = node.payment(key, recipient, 1199, 1);
    require(pair.inputs.size() == 2 && pair.inputs[0].previous == large[0] &&
            pair.inputs[1].previous == large[1] && pair.outputs.size() == 1,
            "a later large coin funds a payment beyond the value of the first 128 outpoints");
    const auto small = node.payment(key, recipient, 99, 1);
    require(small.inputs.size() == 1 && small.outputs.size() == 2 && small.outputs.back().amount == 500,
            "one sufficient input avoids signing a hundred one-unit inputs");
    std::cout << "fragmented payment bytes, 99 and 1199 units plus fee: "
              << encode_transaction(small).size() << "/" << encode_transaction(pair).size() << '\n';
    require(node.pending().empty(), "selection and signing leave the mempool untouched");
    const auto larger = candidate(node.chain().tip_header(), key.owner(), 2, {}, 0, std::vector<Amount>{900});
    node.accept_block(larger, now);
    require(node.payment(key, recipient, 99, 1).inputs.front().previous == large[0],
            "smallest sufficient single input limits change");
    node.submit(exact);
    require(node.payment(key, recipient, 599, 1).inputs.front().previous == large[1],
            "a pending input reservation excludes the preferred coin");
    rejects("128 eligible inputs cannot cover this target", [&] {
        (void)node.payment(key, recipient, 1700, 1);
    }, "insufficient");
    Database writer(directory);
    writer.execute("UPDATE coins SET checksum=zeroblob(48)");
    operational_rejection("wallet rejects damaged owner rows", [&] {
        (void)node.payment(key, recipient, 99, 1);
    });
    require_closed(capture.get());
}

void minimum_input_count(const std::filesystem::path& directory, const KeyPair& key, const Hash& recipient) {
    const std::vector<Amount> values{2, 3, 5, 5, 9, 12, 18, 27};
    Node node(directory, params);
    node.accept_block(candidate(node.chain().tip_header(), key.owner(), 0, {}, 0, values), now);
    for (Amount target = 2; target <= 81; ++target) {
        std::size_t minimum = values.size() + 1;
        for (unsigned mask = 1; mask < (1U << values.size()); ++mask) {
            Amount sum = 0;
            std::size_t count = 0;
            for (std::size_t i = 0; i < values.size(); ++i) {
                if ((mask & (1U << i)) == 0) continue;
                sum += values[i];
                ++count;
            }
            if (sum >= target) minimum = std::min(minimum, count);
        }
        const auto payment = node.payment(key, recipient, target - 1, 1);
        require(payment.inputs.size() == minimum, "wallet matches exhaustive subset counts at each target");
    }
}

void exact_match_cost(const std::filesystem::path& directory, const KeyPair& key, const Hash& recipient) {
    ConnectionCapture capture;
    Node node(directory, params);
    const auto owner = key.owner();
    const auto funding = candidate(node.chain().tip_header(), owner, 0, {}, 0,
                                   std::vector<Amount>(MAX_OUTPUTS, 256));
    node.accept_block(funding, now);
    auto* db = capture.get();
    QueryCost complete;
    sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &complete);
    balance_is(node, owner, MAX_OUTPUTS * 256, MAX_OUTPUTS * 256);
    sqlite3_trace_v2(db, 0, nullptr, nullptr);
    for (std::uint32_t i = 0; i < 2; ++i) {
        QueryCost partial;
        sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, QueryCost::profile, &partial);
        const auto tx = node.payment(key, recipient, 255, 1);
        sqlite3_trace_v2(db, 0, nullptr, nullptr);
        require_closed(db);
        require(tx.inputs.size() == 1 && tx.inputs.front().previous == point(funding.transactions.front(), i)
                && tx.outputs.size() == 1, "first unreserved exact match wins the outpoint tie");
        require(partial.owner_calls == 1 && partial.owner_steps > 0 && partial.owner_sorts == 0
                && partial.owner_steps * 8 < complete.owner_steps, "exact match releases the range cursor early");
        std::cout << "exact match with " << i << " reserved, owner VM steps: "
                  << partial.owner_steps << " versus " << complete.owner_steps << " for all outputs\n";
        node.submit(tx);
    }
}
}

int main(int argc, char** argv) {
    try {
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        if (argc == 2 && std::string_view(argv[1]) == "--selection-profile") {
            selection_profile(temporary.path, alice, bob.owner());
            return 0;
        }
        if (argc != 1) throw Error("usage: owner_balance_tests [--selection-profile]");
        indexed_cost_and_migration(temporary.path / "index", alice, bob.owner());
        fragmented_payments(temporary.path / "fragmented", alice, bob.owner());
        forks_and_reads(temporary.path / "forks", alice, bob);
        snapshot_lifetime(temporary.path / "snapshots", alice.owner());
        maturity_boundary(temporary.path / "maturity", alice, bob.owner());
        minimum_input_count(temporary.path / "minimum", alice, bob.owner());
        exact_match_cost(temporary.path / "exact", alice, bob.owner());
        std::cout << checks << " owner balance checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
