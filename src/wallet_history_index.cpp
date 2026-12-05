// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/wallet_history_index.hpp"
#include "cupid/node.hpp"
#include "chainstate_codec.hpp"
#include "wallet_history_scan.hpp"
#include <openssl/evp.h>
#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <exception>
#include <limits>
#include <memory>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace cupid {
namespace {
constexpr int application_id = 0x43555048;
constexpr int schema_version = 1;
// Every event represents at least one input or output in a bounded block.
// Their canonical encodings each exceed 32 bytes.
constexpr std::size_t max_events = MAX_BLOCK_BYTES / 32;
constexpr char meta_schema[] =
    "CREATE TABLE history_meta(singleton INTEGER PRIMARY KEY CHECK(singleton=1),"
    "genesis BLOB NOT NULL CHECK(length(genesis)=48),"
    "parameters BLOB NOT NULL CHECK(length(parameters)=48),"
    "tip BLOB NOT NULL CHECK(length(tip)=48),"
    "height INTEGER NOT NULL CHECK(height>=0)) STRICT";
constexpr char block_schema[] =
    "CREATE TABLE history_blocks(height INTEGER PRIMARY KEY CHECK(height>0),"
    "id BLOB UNIQUE NOT NULL CHECK(length(id)=48),"
    "digest BLOB NOT NULL CHECK(length(digest)=48)) STRICT";
constexpr char event_schema[] =
    "CREATE TABLE events(height INTEGER NOT NULL REFERENCES history_blocks(height) ON DELETE CASCADE,"
    "position INTEGER NOT NULL CHECK(position>=0 AND position<4096),"
    "owner BLOB NOT NULL CHECK(length(owner)=48),"
    "txid BLOB NOT NULL CHECK(length(txid)=48),"
    "coinbase INTEGER NOT NULL CHECK(coinbase IN(0,1)),"
    "received INTEGER NOT NULL CHECK(received>=0),spent INTEGER NOT NULL CHECK(spent>=0),"
    "CHECK(received>0 OR spent>0),PRIMARY KEY(height,position,owner)) STRICT, WITHOUT ROWID";
constexpr char owner_schema[] = "CREATE INDEX events_by_owner ON events(owner,height,position)";
static_assert(MAX_BLOCK_TXS == 4096);

[[noreturn]] void sql_error(sqlite3* db, const char* action) {
    throw Error(std::string("wallet history ") + action + ": " + sqlite3_errmsg(db));
}
void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) sql_error(db, "SQL");
}
sqlite3_int64 sql_number(std::uint64_t value) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
        throw Error("wallet history integer exceeds SQLite range");
    return static_cast<sqlite3_int64>(value);
}

class Statement {
public:
    Statement(sqlite3* db, const char* sql) : db_(db) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt_, nullptr) != SQLITE_OK) sql_error(db, "prepare");
    }
    ~Statement() { sqlite3_finalize(stmt_); }
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    void number(int slot, std::uint64_t value) {
        if (sqlite3_bind_int64(stmt_, slot, sql_number(value)) != SQLITE_OK) sql_error(db_, "bind number");
    }
    void hash(int slot, const Hash& value) {
        if (sqlite3_bind_blob(stmt_, slot, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            sql_error(db_, "bind hash");
    }
    bool row() {
        const auto result = sqlite3_step(stmt_);
        if (result == SQLITE_ROW) return true;
        if (result == SQLITE_DONE) return false;
        sql_error(db_, "step");
    }
    void done() {
        if (row()) throw Error("wallet history mutation returned unexpected rows");
    }
    void reset() {
        if (sqlite3_reset(stmt_) != SQLITE_OK || sqlite3_clear_bindings(stmt_) != SQLITE_OK)
            sql_error(db_, "reset");
    }
    std::uint64_t number(int column) const {
        if (sqlite3_column_type(stmt_, column) != SQLITE_INTEGER)
            throw Error("wallet history value is not an integer");
        const auto value = sqlite3_column_int64(stmt_, column);
        if (value < 0) throw Error("wallet history value is negative");
        return static_cast<std::uint64_t>(value);
    }
    Hash hash(int column) const {
        Hash value{};
        if (sqlite3_column_type(stmt_, column) != SQLITE_BLOB ||
            sqlite3_column_bytes(stmt_, column) != static_cast<int>(value.size()))
            throw Error("wallet history value is not a hash");
        const auto* data = static_cast<const Byte*>(sqlite3_column_blob(stmt_, column));
        if (!data) throw Error("wallet history hash is unavailable");
        std::copy_n(data, value.size(), value.begin());
        return value;
    }
    std::string text(int column) const {
        if (sqlite3_column_type(stmt_, column) != SQLITE_TEXT ||
            sqlite3_column_bytes(stmt_, column) > 4096)
            throw Error("wallet history value is not bounded text");
        const auto* value = sqlite3_column_text(stmt_, column);
        if (!value) throw Error("wallet history text is unavailable");
        return std::string(reinterpret_cast<const char*>(value),
                           static_cast<std::size_t>(sqlite3_column_bytes(stmt_, column)));
    }
private:
    sqlite3* db_;
    sqlite3_stmt* stmt_ = nullptr;
};

std::uint64_t scalar(sqlite3* db, const char* sql) {
    Statement statement(db, sql);
    if (!statement.row()) throw Error("missing wallet history scalar");
    const auto result = statement.number(0);
    if (statement.row()) throw Error("duplicate wallet history scalar");
    return result;
}

bool check_file(const std::filesystem::path& path) {
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) {
        if (errno == ENOENT) return false;
        throw Error("cannot inspect wallet history file");
    }
    if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_uid != ::geteuid() ||
        (info.st_mode & 0077) != 0)
        throw Error("wallet history file must be private, regular and owned by this user");
    return true;
}

struct Database {
    const std::filesystem::path file;
    sqlite3* value = nullptr;
    explicit Database(const std::filesystem::path& directory) : file(directory / "wallet-history.sqlite") {
        const auto present = check_file(file);
        const auto journal = check_file(file.string() + "-journal");
        if (check_file(file.string() + "-wal") || check_file(file.string() + "-shm") ||
            (!present && journal))
            throw Error("unexpected wallet history journal files; inspect the cache before rebuilding");
        if (!present) write_file_new(file, {});
        if (sqlite3_open_v2(file.c_str(), &value, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOFOLLOW |
                           SQLITE_OPEN_FULLMUTEX, nullptr) != SQLITE_OK) {
            const auto message = std::string(value ? sqlite3_errmsg(value) : "allocation failed");
            sqlite3_close(value);
            throw Error("open wallet history: " + message);
        }
    }
    ~Database() { sqlite3_close(value); }
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;
    void require_identity() const {
        int moved = 0;
        if (!check_file(file) ||
            sqlite3_file_control(value, "main", SQLITE_FCNTL_HAS_MOVED, &moved) != SQLITE_OK || moved != 0)
            throw Error("wallet history database name or identity changed; reopen the index");
    }
};

struct Event {
    std::uint32_t position;
    Hash owner;
    Hash txid;
    bool coinbase;
    Amount received;
    Amount spent;
};
struct Anchor {
    Hash id;
    Hash digest;
    bool operator==(const Anchor&) const = default;
};
struct Meta {
    Hash tip;
    std::uint64_t height;
};

// A process-local commitment to the ordered sequence of fixed-size anchors.
// The seed binds the transcript to its purpose, genesis and consensus parameters.
class HistoryCommitment {
public:
    explicit HistoryCommitment(const Hash& seed) {
        if (!context_ || EVP_DigestInit_ex(context_.get(), EVP_sha3_384(), nullptr) != 1)
            throw Error("cannot initialize wallet history commitment");
        add(seed);
    }
    void append(const Anchor& anchor) {
        add(anchor.id);
        add(anchor.digest);
    }
    Hash finish() {
        Hash result{};
        unsigned size = 0;
        if (EVP_DigestFinal_ex(context_.get(), result.data(), &size) != 1 || size != result.size())
            throw Error("cannot finalize wallet history commitment");
        return result;
    }
private:
    void add(const Hash& value) {
        if (EVP_DigestUpdate(context_.get(), value.data(), value.size()) != 1)
            throw Error("cannot hash wallet history commitment");
    }
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context_{EVP_MD_CTX_new(), EVP_MD_CTX_free};
};

void validate_event(const Event& event) {
    if (event.position >= MAX_BLOCK_TXS || is_zero(event.owner) || is_zero(event.txid) ||
        event.received > MAX_MONEY || event.spent > MAX_MONEY ||
        (event.received == 0 && event.spent == 0) || (event.coinbase && event.spent != 0))
        throw Error("invalid wallet history event");
}
void append_number(Bytes& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
Hash event_digest(std::uint64_t height, const Hash& id, const std::vector<Event>& events) {
    if (events.size() > max_events) throw Error("wallet history block exceeds event limit");
    Bytes transcript;
    transcript.reserve(56 + events.size() * 117);
    append_number(transcript, height, 8);
    transcript.insert(transcript.end(), id.begin(), id.end());
    std::optional<std::pair<std::uint32_t, Hash>> previous;
    for (const auto& event : events) {
        validate_event(event);
        const auto key = std::pair(event.position, event.owner);
        if (previous && key <= *previous) throw Error("wallet history events are not in canonical order");
        previous = key;
        append_number(transcript, event.position, 4);
        transcript.insert(transcript.end(), event.owner.begin(), event.owner.end());
        transcript.insert(transcript.end(), event.txid.begin(), event.txid.end());
        transcript.push_back(event.coinbase ? 1 : 0);
        append_number(transcript, event.received, 8);
        append_number(transcript, event.spent, 8);
    }
    return tagged_hash("CupidCoin/wallet-history-block/v1", transcript);
}

std::vector<Event> source_events(const Node& node, std::uint64_t height, const Hash& id) {
    const auto block = node.block(id);
    if (block.header.height != height) throw Error("wallet history source height mismatch");
    std::vector<Event> events;
    history_detail::scan_transactions(block, *node.chain().delta(id),
        [&](std::uint32_t position, const Hash& txid, const Transaction& tx,
            const std::vector<const TxOutput*>& previous) {
            std::map<Hash, std::pair<Amount, Amount>> sums;
            for (const auto& output : tx.outputs)
                history_detail::accumulate(sums[output.owner].first, output.amount);
            for (const auto* output : previous)
                history_detail::accumulate(sums[output->owner].second, output->amount);
            for (const auto& [owner, amounts] : sums) {
                if (events.size() == max_events) throw Error("wallet history source exceeds event limit");
                events.push_back({position, owner, txid, tx.coinbase, amounts.first, amounts.second});
            }
        });
    return events;
}

void check_integrity(sqlite3* db) {
    Statement integrity(db, "PRAGMA integrity_check(1)");
    if (!integrity.row() || integrity.text(0) != "ok" || integrity.row())
        throw Error("wallet history database integrity check failed");
    Statement foreign(db, "PRAGMA foreign_key_check");
    if (foreign.row()) throw Error("wallet history database contains orphan events");
}

void check_schema(sqlite3* db) {
    if (scalar(db, "PRAGMA application_id") != application_id ||
        scalar(db, "PRAGMA user_version") != schema_version)
        throw Error("unrecognized wallet history database version");
    constexpr std::array<std::pair<std::string_view, std::string_view>, 4> definitions{{
        {"events", event_schema}, {"events_by_owner", owner_schema},
        {"history_blocks", block_schema}, {"history_meta", meta_schema}}};
    Statement schema(db, "SELECT name,sql FROM sqlite_schema WHERE sql IS NOT NULL ORDER BY name");
    for (const auto& [name, sql] : definitions)
        if (!schema.row() || schema.text(0) != name || schema.text(1) != sql)
            throw Error("wallet history database schema is inconsistent");
    if (schema.row()) throw Error("wallet history database has unexpected schema objects");
}

Meta read_meta(sqlite3* db, const Hash& genesis, const Hash& parameters) {
    if (scalar(db, "SELECT count(*) FROM history_meta") != 1)
        throw Error("wallet history metadata is incomplete");
    Statement meta(db, "SELECT genesis,parameters,tip,height FROM history_meta WHERE singleton=1");
    if (!meta.row() || meta.hash(0) != genesis || meta.hash(1) != parameters)
        throw Error("wallet history belongs to another chain or parameter set");
    Meta result{meta.hash(2), meta.number(3)};
    if (meta.row()) throw Error("duplicate wallet history metadata");
    return result;
}

Anchor read_anchor(sqlite3* db, std::uint64_t height) {
    Statement query(db, "SELECT id,digest FROM history_blocks WHERE height=?1");
    query.number(1, height);
    if (!query.row()) throw Error("wallet history block is missing");
    Anchor result{query.hash(0), query.hash(1)};
    if (query.row()) throw Error("wallet history block is duplicated");
    return result;
}

void check_coverage(sqlite3* db, const Meta& meta, const Hash& genesis) {
    Statement coverage(db, "SELECT count(*),coalesce(min(height),0),coalesce(max(height),0) FROM history_blocks");
    if (!coverage.row() || coverage.number(0) != meta.height ||
        coverage.number(1) != (meta.height == 0 ? 0U : 1U) || coverage.number(2) != meta.height || coverage.row())
        throw Error("wallet history block coverage is incomplete");
    if ((meta.height == 0 ? genesis : read_anchor(db, meta.height).id) != meta.tip)
        throw Error("wallet history metadata tip is inconsistent");
}

constexpr char events_at_height[] = "SELECT position,owner,txid,coinbase,received,spent FROM events "
                                   "WHERE height=?1 ORDER BY position,owner";
constexpr char ordered_anchors[] = "SELECT height,id,digest FROM history_blocks ORDER BY height";

Anchor read_ordered_anchor(Statement& blocks, std::uint64_t height) {
    if (!blocks.row() || blocks.number(0) != height)
        throw Error("wallet history block coverage is incomplete");
    return {blocks.hash(1), blocks.hash(2)};
}

std::vector<Event> read_events(Statement& query, std::uint64_t height) {
    query.number(1, height);
    std::vector<Event> events;
    while (query.row()) {
        const auto position = query.number(0);
        const auto coinbase = query.number(3);
        if (position >= MAX_BLOCK_TXS || coinbase > 1 || events.size() == max_events)
            throw Error("wallet history row exceeds its bounds");
        events.push_back({static_cast<std::uint32_t>(position), query.hash(1), query.hash(2),
                          coinbase == 1, query.number(4), query.number(5)});
    }
    query.reset();
    return events;
}
void verify_events(Statement& query, std::uint64_t height, const Anchor& anchor) {
    if (event_digest(height, anchor.id, read_events(query, height)) != anchor.digest)
        throw Error("wallet history rows disagree with verified source; rebuild required");
}

Hash cache_commitment(sqlite3* db, const Hash& seed, std::uint64_t last_height, bool check_events) {
    HistoryCommitment commitment(seed);
    Statement blocks(db, ordered_anchors);
    std::optional<Statement> events;
    if (check_events) events.emplace(db, events_at_height);
    for (std::uint64_t height = 1; height <= last_height; ++height) {
        const auto anchor = read_ordered_anchor(blocks, height);
        if (events) verify_events(*events, height, anchor);
        commitment.append(anchor);
    }
    if (blocks.row()) throw Error("wallet history block coverage is incomplete");
    return commitment.finish();
}

void insert_block(sqlite3* db, std::uint64_t height, const Anchor& anchor,
                  const std::vector<Event>& events) {
    Statement block(db, "INSERT INTO history_blocks(height,id,digest) VALUES(?1,?2,?3)");
    block.number(1, height);
    block.hash(2, anchor.id);
    block.hash(3, anchor.digest);
    block.done();
    Statement event(db, "INSERT INTO events(height,position,owner,txid,coinbase,received,spent)"
                        " VALUES(?1,?2,?3,?4,?5,?6,?7)");
    for (const auto& value : events) {
        event.number(1, height);
        event.number(2, value.position);
        event.hash(3, value.owner);
        event.hash(4, value.txid);
        event.number(5, value.coinbase ? 1U : 0U);
        event.number(6, value.received);
        event.number(7, value.spent);
        event.done();
        event.reset();
    }
}
} // namespace

struct WalletHistoryIndex::Impl {
    const Node& node;
    const Hash genesis;
    const Hash parameters;
    const Hash commitment_seed;
    Database database;
    std::optional<Hash> verified_commitment;
    HistoryIndexRefresh report{};
    bool snapshot = false;
    bool failed = false;

    explicit Impl(const Node& source)
        : node(source), genesis(source.chain().genesis_id()),
          parameters(tagged_hash("CupidCoin/wallet-history-parameters/v1",
                                 chainstate_codec::parameters(source.chain().params()))),
          commitment_seed(tagged_hash_parts("CupidCoin/wallet-history/snapshot/v1", {genesis, parameters})),
          database(source.directory()) {
        auto* db = database.value;
        database.require_identity();
        sqlite3_busy_timeout(db, 0);
        sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 16 * 1024);
        sqlite3_limit(db, SQLITE_LIMIT_SQL_LENGTH, 16 * 1024);
        if (sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
            sql_error(db, "enable defensive mode");
        execute(db, "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA synchronous=EXTRA");
        {
            Statement journal(db, "PRAGMA journal_mode");
            if (!journal.row() || journal.text(0) != "delete" || journal.row())
                throw Error("wallet history requires rollback-journal DELETE mode");
        }
        if (scalar(db, "PRAGMA synchronous") != 3 || scalar(db, "PRAGMA foreign_keys") != 1)
            throw Error("wallet history database durability settings unavailable");
        // An interrupted first initialization leaves an empty database.
        execute(db, "BEGIN IMMEDIATE");
        if (scalar(db, "PRAGMA user_version") == 0) {
            if (scalar(db, "PRAGMA application_id") != 0 ||
                scalar(db, "SELECT count(*) FROM sqlite_schema") != 0)
                throw Error("refusing to initialize an unrelated wallet history file");
            execute(db, meta_schema);
            execute(db, block_schema);
            execute(db, event_schema);
            execute(db, owner_schema);
            execute(db, "PRAGMA application_id=1129664584; PRAGMA user_version=1");
            Statement meta(db, "INSERT INTO history_meta VALUES(1,?1,?2,?1,0)");
            meta.hash(1, genesis);
            meta.hash(2, parameters);
            meta.done();
        }
        check_schema(db);
        (void)read_meta(db, genesis, parameters);
        execute(db, "COMMIT");
    }

    void check_current(std::optional<Hash> expected = std::nullopt) const {
        if (failed || !snapshot || sqlite3_get_autocommit(database.value) != 0 ||
            sqlite3_txn_state(database.value, "main") != SQLITE_TXN_READ)
            throw Error("wallet history snapshot is unavailable; reopen the index");
        database.require_identity();
        if (node.chain().tip() != report.tip || (expected && *expected != report.tip))
            throw Error("wallet history tip changed; refresh or restart the scan");
    }

    void invalidate() noexcept {
        snapshot = false;
        failed = true;
        if (sqlite3_get_autocommit(database.value) == 0)
            (void)sqlite3_exec(database.value, "ROLLBACK", nullptr, nullptr, nullptr);
    }

    /** Do not return or reuse a snapshot following a failed SQL query. The
     * guard outlives all its statements so rollback runs after finalization. */
    struct ReadGuard {
        Impl& owner;
        int exceptions = std::uncaught_exceptions();
        ~ReadGuard() {
            if (std::uncaught_exceptions() > exceptions) owner.invalidate();
        }
    };

    void pin(const HistoryIndexRefresh& next, const Hash& expected) {
        auto* db = database.value;
        execute(db, "BEGIN");
        const auto meta = read_meta(db, genesis, parameters); // Establish read snapshot.
        if (meta.tip != next.tip || meta.height != next.tip_height)
            throw Error("wallet history tip changed before snapshot verification");
        check_schema(db);
        check_integrity(db);
        check_coverage(db, meta, genesis);
        if (cache_commitment(db, commitment_seed, meta.height, true) != expected)
            throw Error("wallet history rows disagree with verified source; rebuild required");
        if (node.chain().tip() != next.tip)
            throw Error("wallet history source tip changed before publication");
        if (sqlite3_txn_state(db, "main") != SQLITE_TXN_READ)
            throw Error("wallet history could not pin verified read snapshot");
        database.require_identity();
        snapshot = true;
    }

    HistoryIndexRefresh refresh(HistoryIndexMode mode, const Progress& progress) {
        if (failed) throw Error("wallet history refresh failed; reopen the index");
        auto* db = database.value;
        try {
            database.require_identity();
            if (snapshot) execute(db, "ROLLBACK");
            snapshot = false;
            if (sqlite3_get_autocommit(db) == 0) throw Error("wallet history previous transaction remains open");
            const auto& chain = node.chain();
            HistoryIndexRefresh next{chain.tip(), chain.tip_header().height, 0, 0, 0};
            (void)sql_number(next.tip_height);
            HistoryCommitment checked(commitment_seed);
            execute(db, "BEGIN IMMEDIATE");
            check_schema(db);
            const auto old = read_meta(db, genesis, parameters);
            auto old_blocks = old.height;
            if (mode == HistoryIndexMode::rebuild) {
                // Only this recognized, chain-bound derived database is changed.
                old_blocks = scalar(db, "SELECT count(*) FROM history_blocks");
                execute(db, "DELETE FROM events; DELETE FROM history_blocks");
            } else {
                check_integrity(db);
                check_coverage(db, old, genesis);
                // Reuse anchors only when this writer sees the full sequence
                // authenticated by the previous verified snapshot.
                const bool reuse_anchors = verified_commitment && old.tip == report.tip &&
                    old.height == report.tip_height &&
                    cache_commitment(db, commitment_seed, old.height, false) == *verified_commitment;
                {
                    Statement blocks(db, ordered_anchors);
                    Statement events(db, events_at_height);
                    const auto common_limit = std::min(old.height, next.tip_height);
                    for (std::uint64_t height = 1; height <= common_limit; ++height) {
                        const auto id = chain.active_id(height);
                        const auto cached = read_ordered_anchor(blocks, height);
                        if (cached.id != id) break;
                        if (!reuse_anchors) {
                            const Anchor source{id, event_digest(height, id, source_events(node, height, id))};
                            ++next.source_blocks_read;
                            if (cached != source)
                                throw Error("wallet history rows disagree with verified source; rebuild required");
                        }
                        verify_events(events, height, cached);
                        checked.append(cached);
                        ++next.retained_blocks;
                        if (progress) progress({next.tip, next.tip_height, height});
                        if (node.chain().tip() != next.tip)
                            throw Error("wallet history source tip changed during refresh");
                    }
                }
                Statement remove(db, "DELETE FROM history_blocks WHERE height>?1");
                remove.number(1, next.retained_blocks);
                remove.done();
            }
            next.removed_blocks = old_blocks - next.retained_blocks;
            for (std::uint64_t height = next.retained_blocks + 1; height <= next.tip_height; ++height) {
                const auto id = chain.active_id(height);
                const auto events = source_events(node, height, id);
                const Anchor anchor{id, event_digest(height, id, events)};
                insert_block(db, height, anchor, events);
                checked.append(anchor);
                ++next.source_blocks_read;
                if (progress) progress({next.tip, next.tip_height, height});
                if (node.chain().tip() != next.tip) throw Error("wallet history source tip changed during refresh");
            }
            {
                Statement meta(db, "UPDATE history_meta SET tip=?1,height=?2 WHERE singleton=1");
                meta.hash(1, next.tip);
                meta.number(2, next.tip_height);
                meta.done();
                if (sqlite3_changes(db) != 1) throw Error("wallet history lost its metadata row");
            }
            const auto expected = checked.finish();
            check_integrity(db);
            check_coverage(db, {next.tip, next.tip_height}, genesis);
            if (node.chain().tip() != next.tip) throw Error("wallet history source tip changed before commit");
            database.require_identity();
            execute(db, "COMMIT");
            // Reacquire and verify the complete read snapshot, including any
            // changes made by another connection between commit and BEGIN.
            pin(next, expected);
            verified_commitment = expected;
            report = next;
            return report;
        } catch (...) {
            invalidate();
            throw;
        }
    }
};

WalletHistoryIndex::WalletHistoryIndex(const Node& node, HistoryIndexMode mode, const Progress& progress)
    : impl_(std::make_unique<Impl>(node)) {
    (void)impl_->refresh(mode, progress);
}
WalletHistoryIndex::~WalletHistoryIndex() = default;
HistoryIndexRefresh WalletHistoryIndex::refresh(const Progress& progress) {
    return impl_->refresh(HistoryIndexMode::normal, progress);
}
const Node& WalletHistoryIndex::node() const { return impl_->node; }
HistoryIndexRefresh WalletHistoryIndex::last_refresh() const {
    impl_->check_current();
    return impl_->report;
}

WatchHistoryPage WalletHistoryIndex::history(const WatchOwners& owners, std::uint64_t first_height,
    std::uint64_t count, std::optional<Hash> expected_tip) const {
    impl_->check_current(expected_tip);
    if (first_height == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
        throw Error("history requires a positive first height and a count in 1..16");
    const auto& state = impl_->report;
    HistoryPage page{state.tip, state.tip_height, first_height, std::nullopt, {}};
    if (first_height > state.tip_height) {
        if (first_height - state.tip_height != 1) throw Error("history starts beyond the selected tip");
        return {owners, std::move(page)};
    }
    const auto scanned = std::min(count, state.tip_height - first_height + 1);
    const auto last = first_height + scanned - 1;
    Impl::ReadGuard guard{*impl_};
    std::map<std::pair<std::uint64_t, std::uint64_t>, HistoryEntry> entries;
    Statement query(impl_->database.value,
        "SELECT e.height,e.position,e.txid,e.coinbase,e.received,e.spent,b.id "
        "FROM events AS e INDEXED BY events_by_owner JOIN history_blocks AS b ON b.height=e.height "
        "WHERE e.owner=?1 AND e.height>=?2 AND e.height<=?3 ORDER BY e.height,e.position");
    for (const auto& owner : owners.values()) {
        query.hash(1, owner);
        query.number(2, first_height);
        query.number(3, last);
        while (query.row()) {
            const auto height = query.number(0);
            const auto position = query.number(1);
            const auto coinbase = query.number(3);
            if (height < first_height || height > last || position >= MAX_BLOCK_TXS || coinbase > 1)
                throw Error("wallet history query returned an invalid event position");
            const Event event{static_cast<std::uint32_t>(position), owner, query.hash(2), coinbase == 1,
                              query.number(4), query.number(5)};
            validate_event(event);
            auto [entry, inserted] = entries.try_emplace({height, position},
                HistoryEntry{event.txid, query.hash(6),
                             height, state.tip_height - height + 1, event.coinbase, 0, 0});
            if (!inserted && (entry->second.txid != event.txid || entry->second.coinbase != event.coinbase))
                throw Error("wallet history transaction identity is inconsistent");
            history_detail::accumulate(entry->second.received, event.received);
            history_detail::accumulate(entry->second.spent, event.spent);
        }
        query.reset();
    }
    page.entries.reserve(entries.size());
    for (const auto& [key, entry] : entries) page.entries.push_back(entry);
    if (last < state.tip_height) page.next_height = last + 1;
    impl_->check_current(expected_tip);
    return {owners, std::move(page)};
}

WatchHistoryPage WalletHistoryIndex::history(const WatchHistoryCursor& cursor, std::uint64_t count) const {
    return history(cursor.owners, cursor.next_height, count, cursor.tip);
}

OwnerFirstReceipts WalletHistoryIndex::first_receipts(const WatchOwners& owners,
    std::optional<Hash> expected_tip) const {
    impl_->check_current(expected_tip);
    Impl::ReadGuard guard{*impl_};
    const auto& state = impl_->report;
    OwnerFirstReceipts result{state.tip, state.tip_height, {}};
    result.entries.reserve(owners.values().size());
    Statement query(impl_->database.value, "SELECT height FROM events INDEXED BY events_by_owner "
                    "WHERE owner=?1 AND received>0 ORDER BY height,position LIMIT 1");
    for (const auto& owner : owners.values()) {
        query.hash(1, owner);
        std::optional<std::uint64_t> height;
        if (query.row()) {
            height = query.number(0);
            if (*height == 0 || *height > state.tip_height || query.row())
                throw Error("wallet history query returned an invalid receipt height");
        }
        result.entries.push_back({owner, height});
        query.reset();
    }
    impl_->check_current(expected_tip);
    return result;
}
} // namespace cupid
