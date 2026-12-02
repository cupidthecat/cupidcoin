// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include <iostream>

namespace {
using namespace branch_test;

enum class Boundary { after_restore, during_recovery, refuse_cleanup };

/** Install hooks before Node opens its private SQLite connection. All writes
 * use a second connection, already open in the temporary directory.
 */
class RecoveryProbe {
public:
    RecoveryProbe(Database& writer, std::string change, Boundary boundary)
        : writer_(writer.handle), change_(std::move(change)), boundary_(boundary) {
        if (active_ || sqlite3_auto_extension(reinterpret_cast<void (*)()>(attach)) != SQLITE_OK)
            throw Error("cannot install recovery probe");
        active_ = this;
    }
    ~RecoveryProbe() {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(attach));
        active_ = nullptr;
    }
    unsigned snapshots = 0;
    unsigned history_reads = 0;
    unsigned coin_reads = 0;
    bool fired = false;
    int writer_result = SQLITE_ERROR;
private:
    static int attach(sqlite3* db, char**, const sqlite3_api_routines*) noexcept {
        const auto result = sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, observe, active_);
        if (result != SQLITE_OK) return result;
        return sqlite3_set_authorizer(db, authorize, active_);
    }
    static int authorize(void* data, int action, const char* name, const char*, const char*, const char*) noexcept {
        auto& self = *static_cast<RecoveryProbe*>(data);
        if (self.boundary_ == Boundary::refuse_cleanup && self.coin_reads && action == SQLITE_TRANSACTION &&
            name && std::string_view(name) == "ROLLBACK") {
            self.fired = true;
            return SQLITE_DENY;
        }
        return SQLITE_OK;
    }
    static int observe(unsigned, void* data, void* statement, void*) noexcept {
        auto& self = *static_cast<RecoveryProbe*>(data);
        const char* text = sqlite3_sql(static_cast<sqlite3_stmt*>(statement));
        if (!text) return 0;
        const std::string_view sql(text);
        if (sql == "BEGIN") ++self.snapshots;
        if (sql == "SELECT id FROM transaction_ids WHERE id=?1") ++self.history_reads;
        if (sql == "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1") ++self.coin_reads;
        const bool after_restore = self.boundary_ == Boundary::after_restore && sql == "ROLLBACK";
        const bool during_recovery = self.boundary_ == Boundary::during_recovery && self.coin_reads > 0;
        if (!self.fired && (after_restore || during_recovery)) {
            self.fired = true;
            self.writer_result = sqlite3_exec(self.writer_, self.change_.c_str(), nullptr, nullptr, nullptr);
        }
        return 0;
    }
    static inline RecoveryProbe* active_ = nullptr;
    sqlite3* writer_;
    std::string change_;
    Boundary boundary_;
};

void recovery_snapshot(const std::filesystem::path& path) {
    const auto key = KeyPair::generate();
    std::array<Transaction, 2> payments;
    OutPoint last_input;
    Coin last_coin;
    {
        Node node(path, params);
        for (std::size_t i = 0; i < payments.size(); ++i) {
            const auto block = node.mine(key.owner(), now + i);
            const auto& reward = block.transactions.front();
            last_input = point(reward);
            last_coin = coin(reward, block.header.height);
            payments[i] = spend(last_input, last_coin, key, key.owner(), 100 + i);
        }
        for (const auto& tx : payments) node.submit(tx);
    }
    const auto file = path / "mempool.dat";
    const auto original = read_file(file, MAX_MEMPOOL_BYTES);
    const auto first = transaction_id(payments.front());
    const auto last = transaction_id(payments.back());
    const auto key_sql = blob(stored_point(last_input));
    const auto remove_input = "DELETE FROM coins WHERE outpoint=" + key_sql;
    Database writer(path);
    auto different = last_coin;
    --different.output.amount;
    const auto value = stored_coin(different);
    const std::array<std::string, 3> changes{
        remove_input,
        "UPDATE coins SET value=" + blob(value) + ",checksum=" + blob(coin_checksum(last_input, value)) +
            " WHERE outpoint=" + key_sql,
        "INSERT INTO transaction_ids(id) VALUES(" + blob(last) + ")"};
    for (const auto& change : changes) {
        RecoveryProbe probe(writer, change, Boundary::after_restore);
        rejects("durable state changed after cached chain verification",
                [&] { Node node(path, params, ChainstateMode::normal, {1, MAX_MEMPOOL_BYTES}); },
                "persistent coin view differs");
        require(probe.fired && probe.writer_result == SQLITE_OK && probe.history_reads >= 2,
                "second candidate is checked against the intervening commit");
        require(read_file(file, MAX_MEMPOOL_BYTES) == original, "a disagreement preserves both saved payments");
        writer.put_coin(last_input, last_coin);
        writer.execute("DELETE FROM transaction_ids WHERE id=" + blob(last));
    }
    {
        RecoveryProbe probe(writer, {}, Boundary::refuse_cleanup);
        rejects("failed snapshot cleanup", [&] { Node node(path, params, ChainstateMode::normal,
                                                           {1, MAX_MEMPOOL_BYTES}); }, "cleanup failed");
        require(probe.fired && read_file(file, MAX_MEMPOOL_BYTES) == original,
                "failed cleanup preserves the original file after filtering");
    }
    {
        RecoveryProbe probe(writer, remove_input, Boundary::during_recovery);
        Node node(path, params);
        pending_is(node.pending(), {first, last});
        require(probe.fired && probe.writer_result == SQLITE_OK && probe.snapshots == 2 &&
                probe.history_reads >= 2 && probe.coin_reads >= 2,
                "cache verification and pending recovery use one snapshot each");
        require(writer.scalar("SELECT count(*) FROM coins WHERE outpoint=" + key_sql) == 0,
                "writer's deletion committed while both payments remained visible to recovery");
    }
    writer.put_coin(last_input, last_coin);
    writer.checkpoint();
    Node repaired(path, params);
    pending_is(repaired.pending(), {first, last});
    require(read_file(file, MAX_MEMPOOL_BYTES) == original, "reopening after repair recovers the original file");
}
}

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        recovery_snapshot(temporary.path);
        std::cout << "pending recovery: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
