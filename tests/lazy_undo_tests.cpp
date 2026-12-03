// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <iostream>
#include <sys/wait.h>

namespace {
using namespace branch_test;
namespace fs = std::filesystem;
constexpr std::string_view undo_sql = "SELECT work,undo,state_hash FROM blocks WHERE id=?1";

void cold(const Chain& chain, const Forks& fixture) {
    for (const auto& block : chain.arrival_order()) {
        const auto& record = chain.entry(block);
        require(!record.has_resident_delta() && record.undo_hash().has_value(),
                "persistent historical entry retains its digest and no decoded undo");
        require(*chain.delta(block) == fixture.deltas.at(block),
                "lazy historical read reproduces the independently specified delta");
    }
}

void write_undo(Database& database, const Hash& block, const LedgerDelta& delta) {
    const auto undo = stored_delta(delta);
    const auto work = database.bytes("SELECT work FROM blocks WHERE id=" + blob(block));
    const auto hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {block, work, undo});
    database.execute("UPDATE blocks SET undo=" + blob(undo) + ",state_hash=" + blob(hash) +
                     " WHERE id=" + blob(block));
}

void lifecycle(const fs::path& directory, const Forks& fixture) {
    std::optional<Chain> snapshot;
    std::shared_ptr<const LedgerDelta> retained;
    {
        Node node(directory, params);
        require(node.chain().entry(node.chain().genesis_id()).has_resident_delta(),
                "genesis has no persistent undo row");
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4})
            node.accept_block(*block, now);
        const std::array<Block, 3> fork{fixture.b2, fixture.b3, fixture.b4};
        require(node.try_accept_losing_batch(fork, now) == fork.size(),
                "staged sync accepts a losing fork");
        cold(node.chain(), fixture);
        retained = node.chain().delta(id(fixture.a2));
        const auto again = node.chain().delta(id(fixture.a2));
        require(retained != again && *retained == *again, "store retains no decoded read cache");
        snapshot = node.chain();
        rejects("a copied persistent chain cannot publish unstored blocks", [&] {
            snapshot->add(fixture.b5, now);
        }, "store-owned");
    }
    require(retained && *retained == fixture.deltas.at(id(fixture.a2)),
            "an acquired delta outlives its store");
    operational_rejection("unacquired copied-chain undo fails after source closes", [&] {
        (void)snapshot->delta(id(fixture.a2));
    });
    require(snapshot->tip() == id(fixture.a4), "copied metadata remains readable after close");
    {
        Node node(directory, params);
        require(node.loaded_chainstate() && node.replayed_blocks() == 0,
                "cached startup reconstructs selected state without consensus replay");
        cold(node.chain(), fixture);
        require(node.accept_block(fixture.b5, now).tip_changed, "persisted fork wins after restart");
        cold(node.chain(), fixture);
        node.accept_block(fixture.a5, now);
        require(node.accept_block(fixture.a6, now).tip_changed, "reverse reorganization uses cold undo");
        cold(node.chain(), fixture);
        node.verify();
    }
    {
        Node node(directory, params, ChainstateMode::reindex);
        require(!node.loaded_chainstate() && node.replayed_blocks() == fixture.order().size(),
                "reindex independently validates every body");
        cold(node.chain(), fixture);
        node.verify();
    }
}

void corruption(const fs::path& directory, const Forks& fixture) {
    Node node(directory, params);
    fixture.before_win(node);
    const auto old = node.chain();
    const auto block = id(fixture.b3);
    Database database(directory);
    auto wrong = fixture.deltas.at(block);
    ++wrong.spent.begin()->second.output.amount;
    write_undo(database, block, wrong);
    operational_rejection("changed checksummed undo cannot be read as valid", [&] {
        (void)node.chain().delta(block);
    });
    operational_rejection("full verification observes changed persistent undo", [&] { node.verify(); });
    operational_rejection("reorganization fails on changed losing-branch undo", [&] {
        node.accept_block(fixture.b5, now);
    });
    require(node.chain().tip() == old.tip() && node.chain().ledger() == old.ledger() &&
                database.tip() == old.tip() &&
                database.scalar("SELECT count(*) FROM blocks") ==
                    static_cast<sqlite3_int64>(old.arrival_order().size()),
            "failed lazy lookup leaves no live or durable acceptance prefix");
    write_undo(database, block, fixture.deltas.at(block));
    const auto work = database.bytes("SELECT work FROM blocks WHERE id=" + blob(block));
    database.execute("UPDATE blocks SET work=zeroblob(64) WHERE id=" + blob(block));
    operational_rejection("persistent work is independently bound", [&] {
        (void)node.chain().delta(block);
    });
    database.execute("UPDATE blocks SET work=" + blob(work) + " WHERE id=" + blob(block));
    const auto renamed = Hash{};
    database.execute("UPDATE blocks SET id=" + blob(renamed) + " WHERE id=" + blob(block));
    operational_rejection("missing undo cannot masquerade as an empty delta", [&] {
        (void)node.chain().delta(block);
    });
    database.execute("UPDATE blocks SET id=" + blob(block) + " WHERE id=" + blob(renamed));
    require(node.accept_block(fixture.b5, now).tip_changed, "exact repair permits retry");
    node.verify();
}

struct SnapshotTrace {
    sqlite3* writer;
    std::string change;
    unsigned reads = 0;
    int write_result = SQLITE_ERROR;
    bool pinned = true;
    static int trace(unsigned, void* context, void* statement, void*) noexcept {
        auto& self = *static_cast<SnapshotTrace*>(context);
        auto* query = static_cast<sqlite3_stmt*>(statement);
        const auto* sql = sqlite3_sql(query);
        if (!sql || std::string_view(sql) != undo_sql) return 0;
        auto* db = sqlite3_db_handle(query);
        self.pinned &= sqlite3_get_autocommit(db) == 0 &&
                       sqlite3_txn_state(db, "main") == SQLITE_TXN_READ;
        if (self.reads++ == 0)
            self.write_result = sqlite3_exec(self.writer, self.change.c_str(), nullptr, nullptr, nullptr);
        return 0;
    }
};

void pinned_startup(const fs::path& directory, const Forks& fixture) {
    {
        Node node(directory, params);
        fixture.before_win(node);
    }
    Database writer(directory);
    const auto selected = id(fixture.a2);
    auto wrong = fixture.deltas.at(selected);
    ++wrong.spent.begin()->second.output.amount;
    const auto undo = stored_delta(wrong);
    const auto work = writer.bytes("SELECT work FROM blocks WHERE id=" + blob(selected));
    const auto hash = tagged_hash_parts("CupidCoin/chainstate-record/v1", {selected, work, undo});
    SnapshotTrace trace{writer.handle,
        "UPDATE blocks SET undo=" + blob(undo) + ",state_hash=" + blob(hash) +
        " WHERE id=" + blob(selected)};
    ConnectionCapture capture;
    Chain chain(params);
    BlockLog log(directory, chain.tip(), params.network);
    Chainstate store(directory, params);
    require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, SnapshotTrace::trace, &trace) == SQLITE_OK,
            "observe second-pass startup reads");
    store.load(chain, log, ChainstateMode::normal);
    sqlite3_trace_v2(capture.get(), 0, nullptr, nullptr);
    require(trace.pinned && trace.write_result == SQLITE_OK &&
                trace.reads == chain.tip_header().height &&
                chain.ledger() == fixture.states.at(id(fixture.a4)),
            "startup second pass uses original pinned snapshot despite concurrent committed mutation");
    require_closed(capture.get());
    operational_rejection("subsequent read detects row changed after initial scan", [&] {
        (void)chain.delta(selected);
    });
    write_undo(writer, selected, fixture.deltas.at(selected));
    cold(chain, fixture);
}

void read_fault(const fs::path& directory, const Forks& fixture) {
    ConnectionCapture capture;
    StoredChain stored(directory);
    for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4,
                              &fixture.b2, &fixture.b3, &fixture.b4}) stored.add(*block);
    const auto old = stored.chain;
    const auto deny = [](void*, int operation, const char* table, const char* column,
                         const char*, const char*) -> int {
        return operation == SQLITE_READ && table && column &&
                       std::string_view(table) == "blocks" && std::string_view(column) == "undo"
            ? SQLITE_DENY : SQLITE_OK;
    };
    require(sqlite3_set_authorizer(capture.get(), deny, nullptr) == SQLITE_OK,
            "deny actual persistent undo read during reorganization");
    operational_rejection("SQL read failure is not a consensus rejection", [&] { stored.add(fixture.b5); });
    sqlite3_set_authorizer(capture.get(), nullptr, nullptr);
    require_closed(capture.get());
    chain_is(stored.chain, old, id(fixture.b5));
    require(stored.add(fixture.b5).tip_changed, "clean rollback permits exact retry");
    cold(stored.chain, fixture);
}

void crash_after_commit(const fs::path& directory, const Forks& fixture) {
    {
        Node node(directory, params);
        fixture.before_win(node);
    }
    const auto child = ::fork();
    if (child < 0) throw Error("cannot fork lazy undo crash fixture");
    if (child == 0) {
        try {
            ConnectionCapture capture;
            StoredChain stored(directory);
            sqlite3_wal_hook(capture.get(), [](void*, sqlite3*, const char*, int) -> int {
                ::_exit(79); // Commit is durable, but no live metadata has been published.
            }, nullptr);
            stored.add(fixture.b5);
        } catch (...) { ::_exit(80); }
        ::_exit(81);
    }
    int status = 0;
    require(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 79,
            "child reached committed WAL boundary before live publication");
    Node reopened(directory, params);
    require(reopened.chain().tip() == id(fixture.b5) &&
                reopened.chain().ledger() == fixture.states.at(id(fixture.b5)),
            "restart restores complete committed selection and cold digest index");
    cold(reopened.chain(), fixture);
    reopened.verify();
}
} // namespace

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate(), bob = KeyPair::generate();
        const Forks fixture(alice, bob);
        lifecycle(temporary.path / "lifecycle", fixture);
        corruption(temporary.path / "corruption", fixture);
        pinned_startup(temporary.path / "snapshot", fixture);
        read_fault(temporary.path / "read-fault", fixture);
        crash_after_commit(temporary.path / "crash", fixture);
        std::cout << "lazy undo: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
