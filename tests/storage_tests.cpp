// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/node.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string_view>
#include <sys/wait.h>
#include <unistd.h>

namespace {
using namespace cupid;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
template<class Function> void rejects(std::string_view label, Function function,
                                     std::string_view reason = {}) {
    try { function(); }
    catch (const Error& error) {
        if (!reason.empty() && std::string_view(error.what()).find(reason) == std::string_view::npos)
            throw Error("wrong rejection for " + std::string(label) + ": " + error.what());
        ++checks;
        return;
    }
    throw Error("accepted invalid case: " + std::string(label));
}
class TemporaryDirectory {
public:
    TemporaryDirectory() {
        char name[] = "/tmp/cupidcoin-storage-XXXXXX";
        const auto* result = ::mkdtemp(name);
        if (!result) throw Error("cannot create storage test directory");
        path = result;
    }
    ~TemporaryDirectory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};
class Database {
public:
    explicit Database(const std::filesystem::path& directory) {
        if (sqlite3_open_v2((directory / "chainstate.sqlite").c_str(), &handle,
                            SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK)
            throw Error("cannot open test database");
    }
    ~Database() { sqlite3_close(handle); }
    void execute(const char* sql) {
        if (sqlite3_exec(handle, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            throw Error("test SQL: " + std::string(sqlite3_errmsg(handle)));
    }
    sqlite3_int64 scalar(const char* sql) {
        sqlite3_stmt* statement = nullptr;
        if (sqlite3_prepare_v2(handle, sql, -1, &statement, nullptr) != SQLITE_OK)
            throw Error("cannot prepare test query");
        const auto status = sqlite3_step(statement);
        const auto value = sqlite3_column_int64(statement, 0);
        sqlite3_finalize(statement);
        if (status != SQLITE_ROW) throw Error("missing test query value");
        return value;
    }
    void replace_block(const Block& block) {
        const auto bytes = encode_block(block);
        const auto id = block_id(block.header);
        const auto checksum = tagged_hash("CupidCoin/chainstate-block/v1", bytes);
        sqlite3_stmt* statement = nullptr;
        const auto sql = "UPDATE blocks SET id=?1,body=?2,body_hash=?3 WHERE arrival=(SELECT max(arrival) FROM blocks)";
        if (sqlite3_prepare_v2(handle, sql, -1, &statement, nullptr) != SQLITE_OK)
            throw Error("cannot prepare corrupt block fixture");
        sqlite3_bind_blob(statement, 1, id.data(), static_cast<int>(id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement, 2, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(statement, 3, checksum.data(), static_cast<int>(checksum.size()), SQLITE_TRANSIENT);
        const auto result = sqlite3_step(statement);
        sqlite3_finalize(statement);
        if (result != SQLITE_DONE) throw Error("cannot store corrupt block fixture");
    }
    sqlite3* handle = nullptr;
};

Block candidate(const Chain& chain, const Hash& parent, const Hash& owner,
                std::uint64_t extra_nonce, std::size_t outputs = 1) {
    Block block;
    const auto headers = chain.validation_ancestry(parent);
    block.header.network = chain.params().network;
    block.header.previous = parent;
    block.header.height = headers.back().height + 1;
    block.header.timestamp = std::max(headers.back().timestamp, median_time(headers)) + 1 + extra_nonce;
    block.header.bits = required_bits(headers, chain.params());
    Transaction reward;
    reward.network = chain.params().network;
    reward.coinbase = true;
    reward.coinbase_height = block.header.height;
    reward.coinbase_nonce = extra_nonce;
    const auto total = subsidy(block.header.height, chain.params());
    const auto portion = total / outputs;
    for (std::size_t index = 0; index < outputs; ++index)
        reward.outputs.push_back({index + 1 == outputs ? total - portion * (outputs - 1) : portion,
                                  ML_DSA_65, owner});
    block.transactions.push_back(reward);
    block.header.merkle = merkle_root(block.transactions);
    mine_header(block.header, chain.params());
    return block;
}

void restart_and_reorg(const std::filesystem::path& directory, const KeyPair& alice,
                      const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto now = params.genesis_timestamp + 100'000;
    Hash expected_tip{};
    Hash side_tip{};
    Ledger expected;
    Work expected_work{};
    std::size_t stored = 0;
    Bytes legacy;
    {
        Node node(directory, params);
        legacy = read_file(directory / "blocks.log", 1024);
        require(!node.loaded_chainstate() && node.replayed_blocks() == 0,
                "new database imports empty legacy source");
        for (std::uint64_t height = 0; height < 8; ++height) node.mine(alice.owner(), now + height);
        const auto fork = node.chain().tip();
        node.submit(node.payment(alice, bob.owner(), COIN, 1000));
        node.mine(alice.owner(), now + 8);
        node.mine(alice.owner(), now + 9);
        auto side = candidate(node.chain(), fork, bob.owner(), 100);
        node.accept_block(side, now);
        side_tip = block_id(side.header);
        expected_tip = node.chain().tip();
        expected = node.chain().ledger();
        expected_work = node.chain().work();
        stored = node.chain().arrival_order().size();
        node.verify();
    }
    require(read_file(directory / "blocks.log", 1024) == legacy,
            "accepted blocks have one authoritative store and leave legacy bytes unchanged");
    {
        Node node(directory, params);
        require(node.loaded_chainstate() && node.replayed_blocks() == 0,
                "ordinary startup skips historical consensus replay");
        require(node.chain().tip() == expected_tip && node.chain().ledger() == expected &&
                node.chain().work() == expected_work && node.chain().contains(side_tip),
                "startup restores active state and a side branch");
        auto next = candidate(node.chain(), side_tip, bob.owner(), 101);
        node.accept_block(next, now);
        next = candidate(node.chain(), block_id(next.header), bob.owner(), 102);
        require(node.accept_block(next, now).tip_changed,
                "persisted side branch can reorganize after restart");
        require(node.pending().size() == 1, "reorg restores a disconnected signed payment");
        node.verify();
        expected_tip = node.chain().tip();
        expected = node.chain().ledger();
        expected_work = node.chain().work();
        stored = node.chain().arrival_order().size();
    }
    {
        Node node(directory, params, ChainstateMode::reindex);
        require(!node.loaded_chainstate() && node.replayed_blocks() == stored,
                "explicit reindex fully validates every stored branch");
        require(node.chain().tip() == expected_tip && node.chain().ledger() == expected &&
                node.chain().work() == expected_work && node.pending().size() == 1,
                "reindex reproduces tip, work, ledger and pending payment");
        node.verify();
    }
    {
        Node node(directory, params);
        require(node.loaded_chainstate() && node.replayed_blocks() == 0 &&
                node.chain().tip() == expected_tip && node.chain().ledger() == expected,
                "reindexed state survives another cached restart");
    }
    auto wrong = params;
    ++wrong.coinbase_maturity;
    rejects("complete consensus parameter binding", [&] { Node bad(directory, wrong); }, "parameter set");
    wrong = params;
    ++wrong.max_future_seconds;
    rejects("timestamp parameter binding", [&] { Node bad(directory, wrong); }, "parameter set");
    require(stored > 10, "fixture contains both active and inactive accepted blocks");
}

void corruption_and_reindex(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    Hash expected_tip{};
    Ledger expected;
    Block last;
    {
        Node node(directory, params);
        node.mine(alice.owner(), now);
        last = node.mine(alice.owner(), now + 1);
        expected_tip = node.chain().tip();
        expected = node.chain().ledger();
    }
    {
        Database database(directory);
        database.execute("PRAGMA ignore_check_constraints=ON; UPDATE coins SET value=X'00'");
    }
    rejects("derived CHECK constraint corruption is rejected", [&] { Node bad(directory, params); }, "integrity");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        require(repaired.chain().ledger() == expected, "reindex repairs derived rows before its final integrity check");
        repaired.verify();
    }
    {
        Database database(directory);
        database.execute("UPDATE blocks SET undo=zeroblob(length(undo)) WHERE arrival=1");
    }
    rejects("corrupt undo is rejected on startup", [&] { Node bad(directory, params); }, "undo checksum");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        require(repaired.chain().tip() == expected_tip && repaired.chain().ledger() == expected,
                "reindex repairs derived undo from independently checked block bodies");
        repaired.verify();
    }
    {
        Database database(directory);
        database.execute("DELETE FROM coins WHERE outpoint=(SELECT min(outpoint) FROM coins)");
    }
    rejects("missing UTXO is rejected", [&] { Node bad(directory, params); }, "UTXO");
    {
        Node repaired(directory, params, ChainstateMode::reindex);
        require(repaired.chain().ledger() == expected, "reindex restores missing UTXO");
    }
    {
        Database database(directory);
        database.execute("UPDATE coins SET checksum=zeroblob(48)");
    }
    rejects("coin checksum is checked", [&] { Node bad(directory, params); }, "coin checksum");
    { Node repaired(directory, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database database(directory);
        database.execute("DELETE FROM transaction_ids WHERE id=(SELECT min(id) FROM transaction_ids)");
    }
    rejects("missing transaction history is rejected", [&] { Node bad(directory, params); }, "transaction history");
    { Node repaired(directory, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database database(directory);
        database.execute("UPDATE metadata SET value=zeroblob(48) WHERE key='tip'");
    }
    rejects("corrupt selected tip is rejected", [&] { Node bad(directory, params); }, "selected tip");
    { Node repaired(directory, params, ChainstateMode::reindex); repaired.verify(); }
    {
        Database database(directory);
        database.execute("PRAGMA user_version=999");
    }
    rejects("unknown schema version is rejected", [&] { Node bad(directory, params); }, "version");
    { Database database(directory); database.execute("PRAGMA user_version=1"); }
    {
        Database database(directory);
        database.execute("UPDATE blocks SET body_hash=zeroblob(48) WHERE arrival=2");
    }
    rejects("body corruption is rejected", [&] { Node bad(directory, params); }, "block checksum");
    rejects("reindex cannot trust a corrupt canonical body", [&] {
        Node bad(directory, params, ChainstateMode::reindex);
    }, "block checksum");
    {
        Database database(directory);
        database.replace_block(last);
    }
    { Node restored(directory, params); restored.verify(); }
    ++last.transactions.front().outputs.front().amount;
    last.header.merkle = merkle_root(last.transactions);
    last.header.nonce = 0;
    mine_header(last.header, params);
    { Database database(directory); database.replace_block(last); }
    rejects("checksummed source cannot bypass reindex consensus", [&] {
        Node bad(directory, params, ChainstateMode::reindex);
    }, "exceeds subsidy");
}

void atomic_legacy_import(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    Chain fixture(params);
    const auto first = candidate(fixture, fixture.tip(), alice.owner(), 1);
    fixture.add(first, now);
    auto invalid = candidate(fixture, fixture.tip(), alice.owner(), 2);
    ++invalid.transactions.front().outputs.front().amount;
    invalid.header.merkle = merkle_root(invalid.transactions);
    mine_header(invalid.header, params);
    {
        BlockLog log(directory, block_id(genesis_block(params).header), params.network);
        log.append(first);
        log.append(invalid);
    }
    const auto source = read_file(directory / "blocks.log", MAX_BLOCK_BYTES);
    rejects("legacy import validates all records", [&] { Node bad(directory, params); }, "exceeds subsidy");
    {
        Database database(directory);
        require(database.scalar("SELECT count(*) FROM blocks") == 0 &&
                database.scalar("SELECT count(*) FROM coins") == 0 &&
                database.scalar("SELECT count(*) FROM transaction_ids") == 0,
                "failed migration rolls back every imported row");
    }
    require(read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == source,
            "failed import preserves complete source records");
    rejects("failed migration remains retryable and refuses same invalid record",
            [&] { Node bad(directory, params); }, "exceeds subsidy");
}

void rejects_unchanged_store(const std::filesystem::path& directory, const ConsensusParams& params,
                            std::string_view label, std::string_view reason) {
    const auto file = directory / "chainstate.sqlite";
    const auto original = read_file(file, MAX_BLOCK_BYTES);
    const auto legacy = read_file(directory / "blocks.log", MAX_BLOCK_BYTES);
    const auto marker = directory / "chainstate.required";
    const bool marked = std::filesystem::exists(marker);
    const auto marker_bytes = marked ? read_file(marker, 1024) : Bytes{};
    const auto wal = directory / "chainstate.sqlite-wal";
    const bool wal_present = std::filesystem::exists(wal);
    const auto wal_bytes = wal_present ? read_file(wal, MAX_BLOCK_BYTES) : Bytes{};
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::reindex}) {
        rejects(label, [&] { Node rejected(directory, params, mode); }, reason);
        require(read_file(file, MAX_BLOCK_BYTES) == original,
                "rejected format leaves database bytes unchanged");
        require(std::filesystem::exists(wal) == wal_present &&
                    (!wal_present || read_file(wal, MAX_BLOCK_BYTES) == wal_bytes),
                "rejected format preserves existing WAL bytes");
        require(read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == legacy,
                "rejected format leaves the legacy journal unchanged");
        require(std::filesystem::exists(marker) == marked &&
                    (!marked || read_file(marker, 1024) == marker_bytes),
                "rejected format preserves marker state");
    }
}

void missing_authoritative_store(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    Hash tip{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), params.genesis_timestamp + 1);
        tip = node.chain().tip();
    }
    const auto database = directory / "chainstate.sqlite";
    const auto backup = directory / "closed-database-backup";
    std::filesystem::rename(database, backup);
    rejects("missing database cannot silently replay a frozen legacy source", [&] {
        Node missing(directory, params);
    }, "missing or empty");
    require(!std::filesystem::exists(database), "missing required database is not recreated");
    write_file_new(database, {});
    rejects("empty database cannot reset a migrated node", [&] {
        Node empty(directory, params, ChainstateMode::reindex);
    }, "missing or empty");
    require(std::filesystem::file_size(database) == 0, "invalid authoritative file stays available for investigation");
    {
        Database empty(directory);
        empty.execute("VACUUM");
    }
    require(std::filesystem::file_size(database) != 0, "empty SQLite fixture contains a valid database header");
    rejects_unchanged_store(directory, params, "empty SQLite schema cannot reset authoritative history", "schema");
    {
        Database malformed(directory);
        malformed.execute("CREATE TABLE unrelated(value INTEGER)");
    }
    rejects_unchanged_store(directory, params, "unrecognized schema cannot replace authoritative history", "schema");
    std::filesystem::remove(database);
    std::filesystem::copy_file(backup, database);
    {
        Database malformed(directory);
        malformed.execute("PRAGMA journal_mode=DELETE; DROP TABLE blocks; CREATE TABLE blocks(unrelated INTEGER)");
    }
    rejects_unchanged_store(directory, params, "recognized version still requires the complete block schema", "arrival");
    std::filesystem::remove(database);
    for (const auto* sql : {
            "PRAGMA journal_mode=DELETE; UPDATE metadata SET value=X'00' WHERE key='legacy_size'",
            "PRAGMA journal_mode=DELETE; UPDATE metadata SET value=zeroblob(8) WHERE key='legacy_size'"}) {
        std::filesystem::copy_file(backup, database);
        { Database malformed(directory); malformed.execute(sql); }
        rejects_unchanged_store(directory, params, "frozen journal metadata is required before opening the store", "legacy journal length");
        std::filesystem::remove(database);
    }
    std::filesystem::copy_file(backup, database);
    {
        Database unfinished(directory);
        unfinished.execute("PRAGMA journal_mode=DELETE; DELETE FROM blocks; DELETE FROM coins;"
                           "DELETE FROM transaction_ids;"
                           "UPDATE metadata SET value=(SELECT value FROM metadata WHERE key='genesis') WHERE key='tip';"
                           "UPDATE metadata SET value=X'00' WHERE key='ready';"
                           "UPDATE metadata SET value=zeroblob(8) WHERE key='legacy_size'");
    }
    rejects_unchanged_store(directory, params, "authoritative marker cannot return to an unfinished import", "completed import");
    std::filesystem::remove(database);
    std::filesystem::rename(backup, database);
    Node restored(directory, params);
    require(restored.chain().tip() == tip, "restoring complete closed database recovers accepted history");
    restored.verify();
}

void rejected_wal_metadata(const std::filesystem::path& directory, const KeyPair& alice) {
    ConsensusParams params;
    Hash tip{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), params.genesis_timestamp + 1);
        tip = node.chain().tip();
    }
    const auto child = ::fork();
    if (child < 0) throw Error("cannot fork invalid WAL metadata test");
    if (child == 0) {
        try {
            Database database(directory);
            database.execute("PRAGMA synchronous=FULL; UPDATE metadata SET value=X'00' WHERE key='ready'");
            ::_exit(88);
        } catch (...) { ::_exit(90); }
    }
    int status = 0;
    if (::waitpid(child, &status, 0) != child) throw Error("cannot wait for invalid WAL metadata test");
    require(WIFEXITED(status) && WEXITSTATUS(status) == 88,
            "invalid import metadata commits to WAL before the process exits");
    require(std::filesystem::file_size(directory / "chainstate.sqlite-wal") != 0,
            "invalid metadata fixture retains an uncheckpointed WAL");
    rejects_unchanged_store(directory, params, "invalid import in WAL is rejected before checkpointing", "completed import");
    { Database repaired(directory); repaired.execute("UPDATE metadata SET value=X'01' WHERE key='ready'"); }
    Node restored(directory, params);
    require(restored.chain().tip() == tip, "repairing the fixture metadata preserves its accepted history");
    restored.verify();
}

void migration_boundary_recovery(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    Chain fixture(params);
    const auto first = candidate(fixture, fixture.tip(), alice.owner(), 1);
    const auto tip = block_id(first.header);
    unsigned index = 0;
    for (const auto mode : {ChainstateMode::normal, ChainstateMode::reindex}) {
        const auto directory = base / ("migration-boundary-" + std::to_string(index++));
        {
            BlockLog legacy(directory, block_id(genesis_block(params).header), params.network);
            legacy.append(first);
        }
        const auto child = ::fork();
        if (child < 0) throw Error("cannot fork migration boundary test");
        if (child == 0) {
            try {
                BlockLog lock(directory, block_id(genesis_block(params).header), params.network);
                Chainstate initialized(directory, params);
                ::_exit(88); // Leave the schema commit in WAL without a closing checkpoint.
            } catch (...) { ::_exit(90); }
        }
        int status = 0;
        if (::waitpid(child, &status, 0) != child) throw Error("cannot wait for migration boundary test");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 88,
                "process exits after schema commit before beginning legacy import");
        require(std::filesystem::file_size(directory / "chainstate.sqlite-wal") != 0,
                "schema recovery fixture retains an uncheckpointed WAL");
        require(!std::filesystem::exists(directory / "chainstate.required"),
                "schema-only fixture has no completed migration marker");
        {
            Node resumed(directory, params, mode);
            require(resumed.chain().tip() == tip && resumed.replayed_blocks() == 1,
                    "schema-only interrupted import replays its intact source");
            resumed.verify();
        }
        const auto legacy = read_file(directory / "blocks.log", MAX_BLOCK_BYTES);
        std::filesystem::remove(directory / "chainstate.required");
        {
            Node committed(directory, params, mode);
            require(committed.chain().tip() == tip && committed.chain().arrival_order().size() == 1,
                    "committed import survives interruption before marker publication");
            require(committed.replayed_blocks() == (mode == ChainstateMode::reindex ? 1U : 0U),
                    "committed import follows the requested validation mode");
            committed.verify();
        }
        require(std::filesystem::exists(directory / "chainstate.required") &&
                    read_file(directory / "blocks.log", MAX_BLOCK_BYTES) == legacy,
                "completed import republishes its marker and preserves its source");
        std::filesystem::remove(directory / "chainstate.required");
        {
            Database inconsistent(directory);
            inconsistent.execute("PRAGMA journal_mode=DELETE; UPDATE metadata SET value=X'00' WHERE key='ready'");
        }
        rejects_unchanged_store(directory, params, "unfinished import cannot contain committed rows", "incomplete chainstate import");
    }
    const auto unknown = base / "unknown-unmarked-schema";
    {
        BlockLog legacy(unknown, block_id(genesis_block(params).header), params.network);
        write_file_new(unknown / "chainstate.sqlite", {});
        Database malformed(unknown);
        malformed.execute("CREATE TABLE unrelated(value INTEGER)");
    }
    rejects_unchanged_store(unknown, params, "unmarked foreign schema is not initialized", "schema");
}

void frozen_legacy_source(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    const auto directory = base / "frozen";
    Hash tip{};
    {
        Node node(directory, params);
        node.mine(alice.owner(), now);
        tip = node.chain().tip();
    }
    const auto legacy_file = directory / "blocks.log";
    auto bytes = cupid::read_file(legacy_file, MAX_BLOCK_BYTES);
    const auto original = bytes;
    bytes[0] ^= 1;
    write_file_atomic(legacy_file, bytes);
    {
        Node node(directory, params);
        require(node.chain().tip() == tip, "obsolete legacy prologue damage does not block authoritative state");
        node.verify();
    }
    { Node reindexed(directory, params, ChainstateMode::reindex); reindexed.verify(); }
    require(cupid::read_file(legacy_file, MAX_BLOCK_BYTES) == bytes,
            "authoritative open preserves obsolete source bytes");
    write_file_atomic(legacy_file, original);
    Chain old_chain(params);
    const auto old_block = candidate(old_chain, old_chain.tip(), alice.owner(), 2);
    {
        BlockLog old_writer(directory, block_id(genesis_block(params).header), params.network);
        old_writer.append(old_block);
    }
    const auto appended = cupid::read_file(legacy_file, MAX_BLOCK_BYTES);
    rejects("older writes cannot be silently ignored", [&] { Node stale(directory, params); }, "legacy journal changed");
    rejects("reindex cannot silently discard older writes", [&] {
        Node stale(directory, params, ChainstateMode::reindex);
    }, "legacy journal changed");
    // Simulate a crash after the SQL import committed but before marker publication.
    std::filesystem::remove(directory / "chainstate.required");
    rejects("SQL metadata binds the source before marker publication", [&] {
        Node stale(directory, params);
    }, "legacy journal changed");
    require(cupid::read_file(legacy_file, MAX_BLOCK_BYTES) == appended,
            "downgrade refusal preserves the newly appended legacy blocks");
    {
        Database database(directory);
        require(database.scalar("SELECT count(*) FROM blocks") == 1,
                "downgrade refusal leaves authoritative SQL history unchanged");
    }
}

// A test VFS forwards every SQLite operation except a selected WAL write/sync.
// This exercises actual pager rollback and crash recovery, not a mocked commit.
enum class Fault { none, disk_full, sync_error, crash_write, crash_sync };
struct FaultState {
    Fault fault = Fault::none;
    std::size_t target = 0;
    std::size_t calls = 0;
    bool active = false;
    bool fired = false;
} injection;
sqlite3_vfs* base_vfs = nullptr;
struct WrappedFile {
    sqlite3_file file;
    sqlite3_file* real = nullptr;
    bool wal = false;
};
WrappedFile* wrap(sqlite3_file* file) { return reinterpret_cast<WrappedFile*>(file); }
int close_file(sqlite3_file* file) { return wrap(file)->real->pMethods->xClose(wrap(file)->real); }
int read_file(sqlite3_file* file, void* bytes, int size, sqlite3_int64 offset) {
    return wrap(file)->real->pMethods->xRead(wrap(file)->real, bytes, size, offset);
}
bool fault(sqlite3_file* file, bool sync) {
    if (!injection.active || !wrap(file)->wal) return false;
    const bool wants_sync = injection.fault == Fault::sync_error || injection.fault == Fault::crash_sync;
    if (sync != wants_sync) return false;
    if (++injection.calls != injection.target) return false;
    injection.fired = true;
    if (injection.fault == Fault::crash_write || injection.fault == Fault::crash_sync) ::_exit(88);
    return true;
}
int write_file(sqlite3_file* file, const void* bytes, int size, sqlite3_int64 offset) {
    if (fault(file, false)) return SQLITE_FULL;
    return wrap(file)->real->pMethods->xWrite(wrap(file)->real, bytes, size, offset);
}
int truncate_file(sqlite3_file* file, sqlite3_int64 size) {
    return wrap(file)->real->pMethods->xTruncate(wrap(file)->real, size);
}
int sync_file(sqlite3_file* file, int flags) {
    if (fault(file, true)) return SQLITE_IOERR_FSYNC;
    return wrap(file)->real->pMethods->xSync(wrap(file)->real, flags);
}
int size_file(sqlite3_file* file, sqlite3_int64* size) {
    return wrap(file)->real->pMethods->xFileSize(wrap(file)->real, size);
}
int lock_file(sqlite3_file* file, int level) { return wrap(file)->real->pMethods->xLock(wrap(file)->real, level); }
int unlock_file(sqlite3_file* file, int level) { return wrap(file)->real->pMethods->xUnlock(wrap(file)->real, level); }
int reserved_file(sqlite3_file* file, int* result) {
    return wrap(file)->real->pMethods->xCheckReservedLock(wrap(file)->real, result);
}
int control_file(sqlite3_file* file, int operation, void* value) {
    return wrap(file)->real->pMethods->xFileControl(wrap(file)->real, operation, value);
}
int sector_file(sqlite3_file* file) { return wrap(file)->real->pMethods->xSectorSize(wrap(file)->real); }
int characteristics_file(sqlite3_file* file) { return wrap(file)->real->pMethods->xDeviceCharacteristics(wrap(file)->real); }
int map_file(sqlite3_file* file, int page, int size, int extend, void volatile** value) {
    return wrap(file)->real->pMethods->xShmMap(wrap(file)->real, page, size, extend, value);
}
int shm_lock_file(sqlite3_file* file, int offset, int count, int flags) {
    return wrap(file)->real->pMethods->xShmLock(wrap(file)->real, offset, count, flags);
}
void barrier_file(sqlite3_file* file) { wrap(file)->real->pMethods->xShmBarrier(wrap(file)->real); }
int unmap_file(sqlite3_file* file, int remove) { return wrap(file)->real->pMethods->xShmUnmap(wrap(file)->real, remove); }
int fetch_file(sqlite3_file* file, sqlite3_int64 offset, int size, void** value) {
    return wrap(file)->real->pMethods->xFetch(wrap(file)->real, offset, size, value);
}
int unfetch_file(sqlite3_file* file, sqlite3_int64 offset, void* value) {
    return wrap(file)->real->pMethods->xUnfetch(wrap(file)->real, offset, value);
}
const sqlite3_io_methods methods{3, close_file, read_file, write_file, truncate_file, sync_file,
    size_file, lock_file, unlock_file, reserved_file, control_file, sector_file, characteristics_file,
    map_file, shm_lock_file, barrier_file, unmap_file, fetch_file, unfetch_file};
int open_file(sqlite3_vfs*, const char* name, sqlite3_file* file, int flags, int* output) {
    auto* wrapper = wrap(file);
    wrapper->file.pMethods = nullptr;
    wrapper->real = reinterpret_cast<sqlite3_file*>(reinterpret_cast<Byte*>(file) + sizeof(WrappedFile));
    wrapper->wal = (flags & SQLITE_OPEN_WAL) != 0;
    const auto status = base_vfs->xOpen(base_vfs, name, wrapper->real, flags, output);
    if (status == SQLITE_OK) wrapper->file.pMethods = &methods;
    return status;
}
class FaultVfs {
public:
    FaultVfs() {
        base_vfs = sqlite3_vfs_find(nullptr);
        if (!base_vfs) throw Error("missing default SQLite VFS");
        vfs_ = *base_vfs;
        vfs_.zName = "cupid-storage-faults";
        vfs_.szOsFile += static_cast<int>(sizeof(WrappedFile));
        vfs_.xOpen = open_file;
        if (sqlite3_vfs_register(&vfs_, 1) != SQLITE_OK) throw Error("cannot install fault VFS");
    }
    ~FaultVfs() {
        injection.active = false;
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(base_vfs, 1);
    }
private:
    sqlite3_vfs vfs_{};
};

void storage_faults(const std::filesystem::path& base, const KeyPair& alice) {
    ConsensusParams params;
    const auto now = params.genesis_timestamp + 100'000;
    for (const auto kind : {Fault::disk_full, Fault::sync_error, Fault::crash_write, Fault::crash_sync}) {
        const auto directory = base / ("fault-" + std::to_string(static_cast<int>(kind)));
        Hash old_tip{};
        Ledger old_ledger;
        Block next;
        Ledger new_ledger;
        {
            Node node(directory, params);
            node.mine(alice.owner(), now);
            old_tip = node.chain().tip();
            old_ledger = node.chain().ledger();
            next = candidate(node.chain(), old_tip, alice.owner(), 10, 128);
            new_ledger = validate_block(next, node.chain().ancestry(old_tip), old_ledger, params, now);
        }
        const bool crash = kind == Fault::crash_write || kind == Fault::crash_sync;
        if (crash) {
            const auto child = ::fork();
            if (child < 0) throw Error("cannot fork crash test");
            if (child == 0) {
                try {
                    FaultVfs vfs;
                    Node node(directory, params);
                    injection = {kind, kind == Fault::crash_write ? 3U : 1U, 0, true, false};
                    node.accept_block(next, now);
                } catch (...) { ::_exit(90); }
                ::_exit(89);
            }
            int status = 0;
            if (::waitpid(child, &status, 0) != child) throw Error("cannot wait for crash test");
            require(WIFEXITED(status) && WEXITSTATUS(status) == 88,
                    "process exits inside an actual uncommitted WAL operation");
        } else {
            FaultVfs vfs;
            {
                Node node(directory, params);
                const Chain& before = node.chain();
                injection = {kind, kind == Fault::disk_full ? 3U : 1U, 0, true, false};
                rejects("injected pager failure surfaces to caller", [&] { node.accept_block(next, now); });
                injection.active = false;
                require(injection.fired && before.tip() == old_tip && before.ledger() == old_ledger,
                        "failed durable commit leaves the in-memory chain unchanged");
                rejects("node requires reopening after storage failure", [&] { (void)node.chain(); }, "reopen");
            }
        }
        {
            Node recovered(directory, params);
            const bool old_state = recovered.chain().tip() == old_tip && recovered.chain().ledger() == old_ledger;
            const bool new_state = recovered.chain().tip() == block_id(next.header) && recovered.chain().ledger() == new_ledger;
            require(old_state || new_state, "recovery exposes one complete committed state");
            if (kind == Fault::disk_full) require(old_state, "disk-full rollback preserves the previous committed state");
            require(recovered.loaded_chainstate() && recovered.replayed_blocks() == 0,
                    "SQLite recovers without a history replay");
            recovered.verify();
            if (old_state) recovered.accept_block(next, now);
            require(recovered.chain().tip() == block_id(next.header), "storage remains usable after reopening");
        }
    }
}
}

int main() {
    try {
        require_crypto();
        TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        restart_and_reorg(temporary.path / "restart", alice, bob);
        corruption_and_reindex(temporary.path / "corruption", alice);
        atomic_legacy_import(temporary.path / "legacy", alice);
        missing_authoritative_store(temporary.path / "missing", alice);
        rejected_wal_metadata(temporary.path / "invalid-wal", alice);
        migration_boundary_recovery(temporary.path, alice);
        frozen_legacy_source(temporary.path, alice);
        storage_faults(temporary.path, alice);
        std::cout << "storage: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
