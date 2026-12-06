// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/chainstate.hpp"
#include "cupid/crypto.hpp"
#include "branch_state.hpp"
#include "chainstate_branch_nodes.hpp"
#include "chainstate_codec.hpp"
#include "chainstate_block_metadata.hpp"
#include "chainstate_bodies.hpp"
#include "chainstate_sqlite.hpp"
#include "chainstate_snapshot.hpp"
#include "chainstate_reorg.hpp"
#include "chainstate_undo_omission.hpp"
#include "persistent_branch_tree.hpp"
#include "persistent_undo.hpp"
#include "root_authority.hpp"
#include "chain_metadata_index.hpp"
#include "restart_metadata_shadow.hpp"
#include "restart_cache_descriptor.hpp"
#include "owner_coin_index.hpp"
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
#include "startup_timing.hpp"
#endif
#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>
#include <sys/stat.h>
#include <unistd.h>

namespace cupid {
namespace {
namespace codec = chainstate_codec;
namespace block_metadata = chainstate_block_metadata;
namespace block_bodies = chainstate_bodies;
namespace undo_omission = chainstate_undo_omission;
using block_metadata::checked_block;
using chainstate_sqlite::database_error;
using chainstate_sqlite::execute;
using chainstate_sqlite::MAX_SQL_BLOB;
using chainstate_sqlite::ReadBlob;
using chainstate_sqlite::Statement;
using chainstate_sqlite::TransactionScope;
using chainstate_snapshot::coin_view_read;
using chainstate_snapshot::CoinViewScope;
using chainstate_snapshot::encode_size;
using chainstate_snapshot::ReadTransactionScope;
using chainstate_snapshot::RestartCommitment;
using detail::SqliteBranchNodes;
constexpr int SCHEMA_VERSION = 2;
constexpr int BRANCH_SCHEMA_VERSION = 3;
constexpr int BRANCH_OMISSION_VERSION = 7;
using detail::MAX_BRANCH_REPLAY_BLOCKS;
bool undo_omission_version(sqlite3_int64 version) {
    return version == undo_omission::VERSION || version == BRANCH_OMISSION_VERSION;
}
bool detached_body_version(sqlite3_int64 version) {
    return version == block_bodies::VERSION || undo_omission_version(version);
}
bool metadata_version(sqlite3_int64 version) { return version == block_metadata::VERSION || detached_body_version(version); }
bool branch_version(sqlite3_int64 version) { return version == BRANCH_SCHEMA_VERSION || metadata_version(version); }
// A stored coin starts with its eight-byte amount and two-byte scheme.
// SQLite numbers BLOB positions from one. Keep the query expression identical.
constexpr char OWNER_INDEX[] = "CREATE INDEX coins_by_owner ON coins(substr(value,11,48))";
constexpr char BRANCH_NODES_TABLE[] =
    "CREATE TABLE branch_nodes(hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
    "node BLOB NOT NULL CHECK(length(node) IN (54,121,152))) WITHOUT ROWID";
constexpr char BRANCH_ROOTS_TABLE[] =
    "CREATE TABLE branch_roots(block_id BLOB PRIMARY KEY NOT NULL CHECK(length(block_id)=48),"
    "root BLOB NOT NULL CHECK(length(root)=48),"
    "FOREIGN KEY(block_id) REFERENCES blocks(id)) WITHOUT ROWID";
constexpr char BRANCH_OMISSIONS_TABLE[] =
    "CREATE TABLE branch_omissions(block_id BLOB PRIMARY KEY CHECK(length(block_id)=48) REFERENCES branch_roots(block_id),"
    "marker BLOB NOT NULL CHECK(length(marker)=48)) STRICT, WITHOUT ROWID";
constexpr int APPLICATION_ID = 0x43555043;
constexpr std::size_t MARKER_PREFIX_BYTES = 8 + 2 * Hash{}.size();

std::uint64_t decode_size(std::span<const Byte> bytes) {
    if (bytes.size() != 8) throw Error("invalid frozen legacy journal length");
    std::uint64_t value = 0;
    for (unsigned index = 0; index < 8; ++index)
        value |= static_cast<std::uint64_t>(bytes[index]) << (index * 8);
    return value;
}

std::size_t anchored_undo_items(const ReadBlob& blob) {
    if (blob.size() < 16 || static_cast<std::size_t>(blob.size()) > codec::MAX_DELTA_BYTES || blob.integer(0) != 1)
        throw Error("invalid anchored undo framing");
    const auto spent = blob.integer(4);
    if (spent > MAX_BLOCK_BYTES / 58) throw Error("anchored spent count exceeds bound");
    const auto created_offset = 8 + static_cast<int>(spent) * 119;
    const auto created = blob.integer(created_offset);
    if (created > MAX_BLOCK_BYTES / 58) throw Error("anchored created count exceeds bound");
    const auto history_offset = created_offset + 4 + static_cast<int>(created) * 119;
    const auto history = blob.integer(history_offset);
    if (history > MAX_BLOCK_TXS || history_offset + 4 + static_cast<int>(history) * 48 != blob.size())
        throw Error("anchored undo length or history count differs");
    return static_cast<std::size_t>(spent) + created + history;
}
enum class WritePhase { parent, applying, selected, committing, closed };

/** Own a direct extension from parent reads through commit acknowledgement.
 * A failed COMMIT can describe either durable outcome. Cleanup may end the SQL
 * transaction, but cannot make the corresponding in-memory state usable again.
 */
class WriteTransactionScope {
public:
    WriteTransactionScope(sqlite3* database, bool& active, bool& failed)
        : database_(database), active_(active), failed_(failed) {
        if (active_) throw CoinViewError("a chainstate operation is already active");
        if (!idle()) {
            failed_ = true;
            throw CoinViewError("chainstate has an unexpected transaction; reopen the node");
        }
        active_ = true;
        try {
            coin_view_read([&] { execute(database_, "BEGIN IMMEDIATE"); });
            require_phase(WritePhase::parent);
        } catch (...) {
            close();
            throw;
        }
    }
    ~WriteTransactionScope() { close(); }
    WriteTransactionScope(const WriteTransactionScope&) = delete;
    WriteTransactionScope& operator=(const WriteTransactionScope&) = delete;

    void require_phase(WritePhase expected) const {
        if (closed_ || phase_ != expected)
            throw CoinViewError("chainstate write view is no longer active in its phase");
        if (failed_) throw CoinViewError("chainstate write operation is unavailable; reopen the node");
        if (sqlite3_get_autocommit(database_) != 0 ||
            sqlite3_txn_state(database_, "main") != SQLITE_TXN_WRITE) {
            // A callback cannot swallow lost ownership and continue under a new
            // implicit transaction. Errors propagated straight to cleanup may retry.
            failed_ = true;
            throw CoinViewError("chainstate lost its owned write transaction; reopen the node");
        }
    }
    void begin_apply() {
        require_phase(WritePhase::parent);
        phase_ = WritePhase::applying;
    }
    void begin_selected() {
        require_phase(WritePhase::applying);
        phase_ = WritePhase::selected;
    }
    void commit() {
        require_phase(WritePhase::selected);
        phase_ = WritePhase::committing;
        commit_attempted_ = true;
        if (sqlite3_exec(database_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
            failed_ = true;
            database_error(database_, "commit chainstate");
        }
        if (!idle()) {
            failed_ = true;
            throw CoinViewError("chainstate commit did not close its transaction; reopen the node");
        }
        // The successful acknowledgement path must not allocate or run more SQL.
        committed_ = true;
        cleanup_ok_ = true;
        closed_ = true;
        phase_ = WritePhase::closed;
        active_ = false;
    }
    bool committed() const noexcept { return committed_; }
    bool close() noexcept {
        if (closed_) return cleanup_ok_;
        if (commit_attempted_) failed_ = true;
        int result = SQLITE_OK;
        if (sqlite3_get_autocommit(database_) == 0)
            result = sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
        cleanup_ok_ = result == SQLITE_OK && idle();
        if (!cleanup_ok_) failed_ = true;
        active_ = false;
        phase_ = WritePhase::closed;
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
    WritePhase phase_ = WritePhase::parent;
    bool commit_attempted_ = false;
    bool committed_ = false;
    bool closed_ = false;
    bool cleanup_ok_ = false;
};

/** Each phase has its own guard even though it shares the outer SQL transaction. */
class WriteViewScope final : public CoinViewScope {
public:
    WriteViewScope(const WriteTransactionScope& transaction, WritePhase phase) noexcept
        : transaction_(transaction), phase_(phase) {}
    void require_pinned() const override { transaction_.require_phase(phase_); }
private:
    const WriteTransactionScope& transaction_;
    WritePhase phase_;
};

template<std::size_t Size> std::array<Byte, Size> fixed(const Bytes& value) {
    if (value.size() != Size) throw Error("chainstate fixed-width field has wrong length");
    std::array<Byte, Size> result{};
    std::copy(value.begin(), value.end(), result.begin());
    return result;
}
sqlite3_int64 scalar(sqlite3* database, const char* sql) {
    Statement query(database, sql);
    if (!query.row()) throw Error("missing chainstate query result");
    const auto value = query.number(0);
    if (query.row()) throw Error("duplicate chainstate query result");
    return value;
}

std::pair<OutPoint, Coin> checked_coin_row(const Statement& row) {
    const auto key = row.bytes(0, 52);
    const auto bytes = row.bytes(1, 67);
    if (codec::coin_hash(key, bytes) != fixed<48>(row.bytes(2, 48)))
        throw Error("chainstate coin checksum failed");
    return {codec::outpoint(key), codec::coin(bytes)};
}

/** Indexed, owning lookups within an already pinned snapshot. Reuse only the
 * two point-query programs, never their results. Each lookup steps to completion
 * and resets its bindings and cursor. No statement crosses a view's lifetime.
 */
class SqliteCoinView final : public CoinView {
    template<class Read>
    auto lookup(std::optional<Statement>& slot, const char* sql, Read&& read) const {
        return coin_view_read([&] {
            try {
                if (!slot) slot.emplace(database_, sql);
                auto result = read(*slot);
                slot->reset();
                return result;
            } catch (...) {
                // Finalize on every failure, including allocation failure while
                // copying a row. A caller that retries must run a fresh query.
                slot.reset();
                throw;
            }
        });
    }
public:
    SqliteCoinView(sqlite3* database, const CoinViewScope& transaction)
        : database_(database), transaction_(transaction) {}
    std::optional<Coin> coin(const OutPoint& point) const override {
        transaction_.require_pinned();
        return lookup(coin_query_, "SELECT outpoint,value,checksum FROM coins WHERE outpoint=?1",
                      [&](Statement& query) -> std::optional<Coin> {
            query.bytes(1, codec::outpoint(point));
            if (!query.row()) return std::nullopt;
            const auto key = query.bytes(0, 52);
            const auto bytes = query.bytes(1, 67);
            const auto checksum = fixed<48>(query.bytes(2, 48));
            if (query.row()) throw Error("chainstate coin is duplicated");
            if (codec::outpoint(key) != point || codec::coin_hash(key, bytes) != checksum)
                throw Error("chainstate coin identity or checksum failed");
            return codec::coin(bytes);
        });
    }
    bool contains_transaction(const Hash& id) const override {
        transaction_.require_pinned();
        return lookup(history_query_, "SELECT id FROM transaction_ids WHERE id=?1", [&](Statement& query) {
            query.bytes(1, id);
            if (!query.row()) return false;
            const auto stored = fixed<48>(query.bytes(0, 48));
            if (query.row() || stored != id)
                throw Error("chainstate transaction identifier is inconsistent");
            return true;
        });
    }
    bool empty() const override {
        transaction_.require_pinned();
        return coin_view_read([&] {
            const auto present = scalar(database_,
                "SELECT EXISTS(SELECT 1 FROM coins) OR EXISTS(SELECT 1 FROM transaction_ids)");
            if (present != 0 && present != 1) throw Error("invalid chainstate emptiness result");
            return present == 0;
        });
    }
    void release_statements() const noexcept {
        coin_query_.reset();
        history_query_.reset();
    }
private:
    sqlite3* database_;
    const CoinViewScope& transaction_;
    mutable std::optional<Statement> coin_query_;
    mutable std::optional<Statement> history_query_;
};

[[noreturn]] void mirror_disagreement(bool& failed) {
    failed = true;
    throw CoinViewError("persistent coin view differs from the resident ledger; reopen the node");
}

/** Return SQL results and compare every requested value with the retained mirror.
 * Absence must agree too; the mirror never repairs or substitutes a stored value.
 */
class MirroredCoinView final : public CoinView {
public:
    MirroredCoinView(const CoinView& stored, const CoinView& mirror, bool& failed) noexcept
        : stored_(stored), mirror_(mirror), failed_(failed) {}
    std::optional<Coin> coin(const OutPoint& point) const override {
        auto value = stored_.coin(point);
        if (value != mirror_.coin(point)) mirror_disagreement(failed_);
        return value;
    }
    bool contains_transaction(const Hash& id) const override {
        const auto value = stored_.contains_transaction(id);
        if (value != mirror_.contains_transaction(id)) mirror_disagreement(failed_);
        return value;
    }
    bool empty() const override {
        const auto value = stored_.empty();
        if (value != mirror_.empty()) mirror_disagreement(failed_);
        return value;
    }
private:
    const CoinView& stored_;
    const CoinView& mirror_;
    bool& failed_;
};

/** Establish the exact preconditions for Chain's later erase and node transfer. */
void check_mirror_delta(const Ledger& ledger, const LedgerDelta& delta, bool& failed) {
    for (const auto& [point, expected] : delta.spent) {
        const auto current = ledger.coins.find(point);
        if (current == ledger.coins.end() || current->second != expected)
            mirror_disagreement(failed);
    }
    for (const auto& [point, coin] : delta.created) {
        (void)coin;
        if (ledger.coins.contains(point) && !delta.spent.contains(point))
            mirror_disagreement(failed);
    }
    for (const auto& id : delta.transaction_ids)
        if (ledger.transaction_ids.contains(id)) mirror_disagreement(failed);
}

void check_regular(const std::filesystem::path& path, bool optional) {
    struct stat info{};
    if (::lstat(path.c_str(), &info) != 0) {
        if (optional && errno == ENOENT) return;
        throw Error("cannot inspect chainstate file: " + std::string(std::strerror(errno)));
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != ::geteuid() ||
        (info.st_mode & 0022) != 0 || info.st_nlink != 1)
        throw Error("chainstate file must be a regular, owner-controlled file");
}

void check_history_directory(const std::filesystem::path& directory) {
    for (const auto* name : {"blocks.log", "chainstate.required", "chainstate.sqlite"})
        check_regular(directory / name, false);
}

struct BranchSweep {
    std::uint64_t retained, removed, remaining;
};

/** Sweep the complement of the authenticated temporary mark set, optionally
 * stopping after a bounded batch. Never reuse marks across transactions. */
BranchSweep sweep_branch_nodes(sqlite3* database,
                              std::optional<std::uint64_t> max_removals = std::nullopt) {
    const auto retained = scalar(database, "SELECT count(*) FROM temp.gc_marks");
    const auto total = scalar(database, "SELECT count(*) FROM branch_nodes");
    if (retained < 0 || total < retained) throw CoinViewError("branch collection mark count is inconsistent");
    const auto unreachable = total - retained;
    const auto removed = max_removals
        ? std::min(unreachable, static_cast<sqlite3_int64>(*max_removals)) : unreachable;
    if (max_removals) {
        Statement remove(database, "DELETE FROM branch_nodes WHERE hash IN ("
            "SELECT n.hash FROM branch_nodes n WHERE NOT EXISTS "
            "(SELECT 1 FROM temp.gc_marks WHERE gc_marks.hash=n.hash) ORDER BY n.hash LIMIT ?1)");
        remove.number(1, removed);
        remove.done();
    } else {
        execute(database, "DELETE FROM branch_nodes WHERE NOT EXISTS "
            "(SELECT 1 FROM temp.gc_marks WHERE gc_marks.hash=branch_nodes.hash)");
    }
    if (sqlite3_changes64(database) != removed ||
        scalar(database, "SELECT count(*) FROM branch_nodes") != total - removed ||
        scalar(database, "SELECT count(*) FROM temp.gc_marks WHERE NOT EXISTS "
            "(SELECT 1 FROM branch_nodes WHERE branch_nodes.hash=gc_marks.hash)") != 0)
        throw CoinViewError("branch collection sweep differs from authenticated marks");
    return {static_cast<std::uint64_t>(retained), static_cast<std::uint64_t>(removed),
            static_cast<std::uint64_t>(unreachable - removed)};
}
}

struct Chainstate::BodyRepair {
    const Hash& id;
    const Hash& checksum;
    const Bytes& canonical;
    Bytes header;
};

RestartAnchor parse_restart_anchor(std::string_view text) {
    const auto colon = text.find(':');
    if (colon == std::string_view::npos || colon == 0 || text.size() - colon - 1 != 96)
        throw Error("invalid local restart anchor; expected BLOCKS:DIGEST");
    std::uint64_t blocks = 0;
    const auto end = text.data() + colon;
    const auto [stop, error] = std::from_chars(text.data(), end, blocks);
    if (error != std::errc{} || stop != end)
        throw Error("invalid local restart anchor count");
    if (blocks > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
        throw Error("restart anchor count exceeds arrival range");
    return {blocks, hash_from_hex(std::string(text.substr(colon + 1)))};
}

struct Chainstate::Impl {
    sqlite3* database = nullptr;
    ConsensusParams params;
    Hash genesis{};
    std::filesystem::path marker;
    Bytes marker_bytes;
    bool marker_present = false;
    bool loaded = false;
    bool cached = false;
    bool failed = false;
    bool operation_active = false;
    bool metadata_shadow_eligible = false;
    bool allow_anchored_omissions = false;
    std::size_t replayed = 0;
    std::optional<StartupStorageReport> startup_report;
    // Each root is derived from validated history. A database row is never
    // itself an authority for choosing a parent root.
    using PreparedRoots = std::map<Hash, Hash>;
    std::unique_ptr<detail::RootAuthority> roots;
    std::shared_ptr<detail::ChainMetadataIndex> metadata_index;
    std::unique_ptr<detail::OwnerCoinIndex> owner_index;
    std::unique_ptr<detail::ReorgWorkspace> reorg_workspace;
    bool persistent = false;
    bool durable_metadata = false;
    bool separate_bodies = false;
    std::shared_ptr<const detail::UndoSource> undo_source;
    bool supports_undo_omissions = false;
    bool supports_branch_omissions = false;
    std::optional<std::uint64_t> undo_omission_prefix;

    Impl(const std::filesystem::path& directory, const ConsensusParams& parameters)
        : params(parameters), genesis(block_id(genesis_block(params).header)),
          marker(directory / "chainstate.required") {
        if (sqlite3_libversion_number() < 3051003)
            throw Error("SQLite 3.51.3 or newer is required for durable chainstate");
        struct stat info{};
        if (::stat(directory.c_str(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0022) != 0)
            throw Error("chainstate directory must be owned by the user and not writable by others");
        const auto file = directory / "chainstate.sqlite";
        marker_bytes = Bytes{'C','U','P','I','D','C','S','1'};
        marker_bytes.insert(marker_bytes.end(), genesis.begin(), genesis.end());
        const auto parameter_hash = tagged_hash("CupidCoin/chainstate-parameters/v1", codec::parameters(params));
        marker_bytes.insert(marker_bytes.end(), parameter_hash.begin(), parameter_hash.end());
        marker_present = std::filesystem::exists(std::filesystem::symlink_status(marker));
        if (marker_present) {
            check_regular(marker, false);
            const auto recorded = read_file(marker, marker_bytes.size() + 8);
            if (recorded.size() != marker_bytes.size() + 8 ||
                !std::equal(marker_bytes.begin(), marker_bytes.end(), recorded.begin()))
                throw Error("chainstate marker is corrupt or belongs to another network or consensus parameter set");
            marker_bytes = recorded;
            struct stat database_info{};
            if (::lstat(file.c_str(), &database_info) != 0 || database_info.st_size == 0)
                throw Error("required chainstate database is missing or empty; restore a complete backup or resynchronize");
        }
        if (!std::filesystem::exists(std::filesystem::symlink_status(file)))
            write_file_new(file, {});
        check_regular(file, false);
        for (const auto* suffix : {"-wal", "-shm", "-journal"})
            check_regular(std::filesystem::path(file.string() + suffix), true);
        const auto flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW;
        if (sqlite3_open_v2(file.c_str(), &database, flags, nullptr) != SQLITE_OK) {
            const auto message = database ? sqlite3_errmsg(database) : "allocation failed";
            const auto error = Error("open chainstate: " + std::string(message));
            sqlite3_close(database);
            database = nullptr;
            throw error;
        }
        try {
            // A failed preflight must not checkpoint the WAL while closing SQLite.
            if (sqlite3_db_config(database, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 1, nullptr) != SQLITE_OK)
                database_error(database, "defer chainstate close checkpoints");
            sqlite3_extended_result_codes(database, 1);
            sqlite3_busy_timeout(database, 0);
            sqlite3_limit(database, SQLITE_LIMIT_LENGTH, static_cast<int>(MAX_SQL_BLOB));
            sqlite3_limit(database, SQLITE_LIMIT_SQL_LENGTH, 16 * 1024);
            if (sqlite3_db_config(database, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
                database_error(database, "enable defensive chainstate mode");
            execute(database, "PRAGMA trusted_schema=OFF");
            // Validate an existing store before persistent pragmas can change it.
            // Once the marker exists, only a completed database is authoritative.
            const bool initialize_database = needs_initialization();
            if (sqlite3_db_config(database, SQLITE_DBCONFIG_NO_CKPT_ON_CLOSE, 0, nullptr) != SQLITE_OK)
                database_error(database, "restore chainstate close checkpoints");
            execute(database, "PRAGMA foreign_keys=ON");
            execute(database, "PRAGMA cache_size=-8192");
            execute(database, "PRAGMA temp_store=MEMORY");
            execute(database, "PRAGMA synchronous=FULL");
            {
                Statement wal(database, "PRAGMA journal_mode=WAL");
                if (!wal.row() || wal.text(0) != "wal" || wal.row())
                    throw Error("chainstate requires SQLite WAL mode");
            }
            if (scalar(database, "PRAGMA synchronous") != 2)
                throw Error("chainstate requires full commit synchronization");
            if (sqlite3_wal_autocheckpoint(database, 1000) != SQLITE_OK)
                database_error(database, "configure chainstate checkpointing");
            if (initialize_database) initialize();
            undo_source = detail::make_undo_source(database, loaded, operation_active, failed, undo_omission_prefix,
                [this](const Chain& chain, const Hash& id, std::size_t items) {
                    return replay_omitted_undo(chain, id, items);
                });
        } catch (...) {
            sqlite3_close(database);
            database = nullptr;
            throw;
        }
    }
    ~Impl() {
        undo_source.reset();
        if (database) sqlite3_close(database);
    }

    void check_integrity() const {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::primary_checks);
#endif
        Statement integrity(database, "PRAGMA quick_check(1)");
        if (!integrity.row() || integrity.text(0) != "ok" || integrity.row())
            throw Error("chainstate database integrity check failed");
        if (durable_metadata) block_metadata::check_integrity(database);
    }

    void check_owner_index() const {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::primary_checks);
#endif
        Statement definition(database, "SELECT sql FROM sqlite_schema WHERE type='index' AND name='coins_by_owner'");
        if (!definition.row() || definition.text(0) != OWNER_INDEX || definition.row())
            throw Error("chainstate owner index definition is inconsistent; reindex required");
        // quick_check omits agreement between index entries and their table.
        Statement integrity(database, "PRAGMA integrity_check(coins)");
        if (!integrity.row() || integrity.text(0) != "ok" || integrity.row())
            throw Error("chainstate owner index integrity check failed; reindex required");
    }

    void install_owner_index() {
        execute(database, OWNER_INDEX);
        execute(database, "PRAGMA user_version=2");
    }

    Bytes metadata(const char* key, std::size_t limit = 512) const {
        Statement query(database, "SELECT value FROM metadata WHERE key=?1");
        query.text(1, key);
        if (!query.row()) throw Error("chainstate metadata is missing");
        const auto value = query.bytes(0, limit);
        if (query.row()) throw Error("chainstate metadata is duplicated");
        return value;
    }
    void metadata(const char* key, std::span<const Byte> value) {
        Statement query(database, "INSERT INTO metadata(key,value) VALUES(?1,?2) ON CONFLICT(key) DO UPDATE SET value=excluded.value");
        query.text(1, key);
        query.bytes(2, value);
        query.done();
    }
    void require_tip(const Hash& expected) {
        coin_view_read([&] {
            if (fixed<48>(metadata("tip", 48)) != expected) {
                failed = true;
                throw CoinViewError("persistent tip differs from the selected chain; reopen the node");
            }
        });
    }
    void require_empty_import() const {
        if (scalar(database, "SELECT count(*) FROM blocks") != 0 ||
            scalar(database, "SELECT count(*) FROM coins") != 0 ||
            scalar(database, "SELECT count(*) FROM transaction_ids") != 0 ||
            fixed<48>(metadata("tip", 48)) != genesis ||
            decode_size(metadata("legacy_size", 8)) != 0)
            throw Error("incomplete chainstate import is inconsistent");
    }
    /** Permit schema creation only before migration becomes authoritative.
     * Read format metadata first so rejection does not change journal mode.
     */
    bool needs_initialization() const {
        const auto version = scalar(database, "PRAGMA user_version");
        if (version == 0) {
            if (marker_present)
                throw Error("required chainstate database has no committed schema; restore a complete backup or resynchronize");
            if (scalar(database, "SELECT count(*) FROM sqlite_schema") != 0 ||
                scalar(database, "PRAGMA application_id") != 0)
                throw Error("unrecognized chainstate database schema");
            return true;
        }
        if ((version != 1 && version != SCHEMA_VERSION && !branch_version(version)) ||
            scalar(database, "PRAGMA application_id") != APPLICATION_ID)
            throw Error("unsupported chainstate database version");
        block_metadata::check_definition(database, metadata_version(version));
        block_bodies::check_definition(database, detached_body_version(version));
        if (version != BRANCH_OMISSION_VERSION &&
            scalar(database, "SELECT count(*) FROM sqlite_schema WHERE name='branch_omissions'") != 0)
            throw Error("branch omissions require schema v7");
        if (!branch_version(version) &&
            scalar(database, "SELECT count(*) FROM sqlite_schema WHERE name IN ('branch_nodes','branch_roots')") != 0)
            throw Error("authenticated branch tables require their schema version");
        // Resolve required tables and columns without reading derived cache rows;
        // reindex must still be able to repair corrupt values in those rows.
        execute(database, detached_body_version(version)
            ? "SELECT arrival,id,body_hash,work,undo,state_hash FROM blocks LIMIT 0"
            : "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks LIMIT 0");
        execute(database,
            "SELECT outpoint,value,checksum FROM coins LIMIT 0;"
            "SELECT id FROM transaction_ids LIMIT 0;");
        if (metadata("parameters") != codec::parameters(params) ||
            fixed<48>(metadata("genesis", 48)) != genesis)
            throw Error("chainstate belongs to another network or consensus parameter set");
        if (scalar(database, "SELECT count(*) FROM metadata") != 5)
            throw Error("chainstate metadata schema is inconsistent");
        const auto ready = metadata("ready", 1);
        if (branch_version(version) && ready != Bytes{1})
            throw Error("authenticated branch index requires completed history import");
        if (metadata_version(version) && !marker_present)
            throw Error("block metadata requires a completed chainstate marker");
        if (marker_present && ready != Bytes{1})
            throw Error("required chainstate database has no completed import; restore a complete backup or resynchronize");
        const auto legacy_size = decode_size(metadata("legacy_size", 8));
        if (marker_present && legacy_size !=
                decode_size(std::span(marker_bytes).subspan(MARKER_PREFIX_BYTES)))
            throw Error("required chainstate legacy journal length disagrees with its marker");
        if (ready == Bytes{0}) require_empty_import();
        else if (ready != Bytes{1}) throw Error("chainstate import marker is invalid");
        return false;
    }
    void initialize() {
        TransactionScope transaction(database);
        execute(database,
            "CREATE TABLE metadata(key TEXT PRIMARY KEY NOT NULL,value BLOB NOT NULL) WITHOUT ROWID;"
            "CREATE TABLE blocks(arrival INTEGER PRIMARY KEY NOT NULL CHECK(arrival>0),"
            "id BLOB UNIQUE NOT NULL CHECK(length(id)=48),"
            "body BLOB NOT NULL CHECK(length(body)>=136 AND length(body)<=4194304),"
            "body_hash BLOB NOT NULL CHECK(length(body_hash)=48),"
            "work BLOB NOT NULL CHECK(length(work)=64),"
            "undo BLOB NOT NULL CHECK(length(undo)<=16777216),"
            "state_hash BLOB NOT NULL CHECK(length(state_hash)=48));"
            "CREATE TABLE coins(outpoint BLOB PRIMARY KEY NOT NULL CHECK(length(outpoint)=52),"
            "value BLOB NOT NULL CHECK(length(value)=67),"
            "checksum BLOB NOT NULL CHECK(length(checksum)=48)) WITHOUT ROWID;"
            "CREATE TABLE transaction_ids(id BLOB PRIMARY KEY NOT NULL CHECK(length(id)=48)) WITHOUT ROWID;"
            "PRAGMA application_id=1129664579;");
        install_owner_index();
        metadata("parameters", codec::parameters(params));
        metadata("genesis", genesis);
        metadata("tip", genesis);
        metadata("ready", Bytes{0});
        metadata("legacy_size", encode_size(0));
        transaction.commit();
    }

    void insert_entry(const Hash& id, const ChainEntry& entry, std::span<const Byte> body,
                      std::size_t arrival) {
        if (arrival == 0 || arrival > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
            throw Error("chainstate arrival index exhausted");
        if (body.size() < BLOCK_HEADER_BYTES + 4 || body.size() > MAX_BLOCK_BYTES)
            throw Error("prepared block body exceeds byte bounds");
        if (block_body_checksum(body) != entry.body_hash)
            throw Error("prepared block body checksum differs from its index entry");
        const auto undo = codec::delta(entry.resident_delta());
        const auto state_hash = codec::state_hash(id, entry.work, undo);
        if (entry.undo_hash() && *entry.undo_hash() != state_hash)
            throw Error("prepared undo commitment differs from its index entry");
        Statement query(database, separate_bodies
            ? "INSERT INTO blocks(arrival,id,body_hash,work,undo,state_hash) VALUES(?1,?2,?3,?4,?5,?6)"
            : "INSERT INTO blocks(arrival,id,body_hash,work,undo,state_hash,body) VALUES(?1,?2,?3,?4,?5,?6,?7)");
        query.number(1, static_cast<sqlite3_int64>(arrival));
        query.bytes(2, id);
        query.bytes(3, entry.body_hash);
        query.bytes(4, entry.work);
        query.bytes(5, undo);
        query.bytes(6, state_hash);
        if (!separate_bodies) query.bytes(7, body);
        query.done();
        if (separate_bodies) {
            Statement store(database, "INSERT INTO block_bodies(arrival,body) VALUES(?1,?2)");
            store.number(1, static_cast<sqlite3_int64>(arrival));
            store.bytes(2, body);
            store.done();
        }
        if (durable_metadata) {
            block_metadata::insert(database, static_cast<sqlite3_int64>(arrival), id, entry);
            (void)read_block(id, entry.body_hash);
        }
    }
    void insert_coin(const OutPoint& point, const Coin& value) {
        const auto key = codec::outpoint(point);
        const auto bytes = codec::coin(value);
        Statement query(database, "INSERT INTO coins(outpoint,value,checksum) VALUES(?1,?2,?3)");
        query.bytes(1, key);
        query.bytes(2, bytes);
        query.bytes(3, codec::coin_hash(key, bytes));
        query.done();
    }
    void erase_coin(const OutPoint& point, const Coin& value) {
        const auto key = codec::outpoint(point);
        const auto bytes = codec::coin(value);
        Statement query(database, "DELETE FROM coins WHERE outpoint=?1 AND value=?2 AND checksum=?3");
        query.bytes(1, key);
        query.bytes(2, bytes);
        query.bytes(3, codec::coin_hash(key, bytes));
        query.done();
        if (sqlite3_changes(database) != 1) throw Error("persistent coin differs from validated ledger");
    }
    void transaction_id(const Hash& id, bool insert) {
        Statement query(database, insert ? "INSERT INTO transaction_ids(id) VALUES(?1)" :
                                          "DELETE FROM transaction_ids WHERE id=?1");
        query.bytes(1, id);
        query.done();
        if (sqlite3_changes(database) != 1) throw Error("persistent transaction history is inconsistent");
    }
    void apply_delta(const LedgerDelta& delta, bool forward) {
        const auto& remove = forward ? delta.spent : delta.created;
        const auto& add = forward ? delta.created : delta.spent;
        for (const auto& [point, coin] : remove) erase_coin(point, coin);
        for (const auto& [point, coin] : add) insert_coin(point, coin);
        for (const auto& id : delta.transaction_ids) transaction_id(id, forward);
    }
    void update(const Chain& chain, const ChainUpdate& change) {
        if (fixed<48>(metadata("tip", 48)) != change.previous_tip)
            throw Error("persistent tip differs from the validated chain");
        insert_entry(change.id, change.entry, change.body, chain.arrival_count() + 1);
        if (change.tip_changed) {
            for (std::uint64_t i = 0; i < change.disconnect.size(); ++i)
                apply_delta(*chain.delta(change.disconnect.at(i)), false);
            for (std::uint64_t i = 0; i < change.connect.size(); ++i)
                apply_delta(*chain.delta(change.connect.at(i)), true);
            apply_delta(change.entry.resident_delta(), true);
            metadata("tip", change.id);
        }
    }

    void create_branch_tables() {
        execute(database, BRANCH_NODES_TABLE);
        execute(database, BRANCH_ROOTS_TABLE);
    }

    void check_branch_tables() const {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::primary_checks);
#endif
        const auto expected_version = supports_branch_omissions ? BRANCH_OMISSION_VERSION :
            supports_undo_omissions ? undo_omission::VERSION :
            (separate_bodies ? block_bodies::VERSION : (durable_metadata ? block_metadata::VERSION : BRANCH_SCHEMA_VERSION));
        if (scalar(database, "PRAGMA user_version") != expected_version)
            throw Error("authenticated branch schema version differs; reindex required");
        block_metadata::check_definition(database, durable_metadata);
        block_bodies::check_definition(database, separate_bodies);
        const auto check = [&](const char* name, const char* expected) {
            Statement definition(database, "SELECT sql FROM sqlite_schema WHERE type='table' AND name=?1");
            definition.text(1, name);
            if (!definition.row() || definition.text(0) != expected || definition.row())
                throw Error("authenticated branch table definition is inconsistent; reindex required");
        };
        check("branch_nodes", BRANCH_NODES_TABLE);
        check("branch_roots", BRANCH_ROOTS_TABLE);
        if (supports_branch_omissions) check("branch_omissions", BRANCH_OMISSIONS_TABLE);
    }

    static Hash branch_omission_marker(const Hash& id, const Hash& root) {
        return tagged_hash_parts("CupidCoin/chainstate-branch-omission/v1", {id, root});
    }

    bool branch_omitted(const Hash& id, const Hash& root) const {
        if (!supports_branch_omissions || id == genesis) return false;
        return coin_view_read([&] {
            Statement query(database, "SELECT marker FROM branch_omissions WHERE block_id=?1");
            query.bytes(1, id);
            if (!query.row()) return false;
            if (fixed<48>(query.bytes(0, 48)) != branch_omission_marker(id, root) || query.row())
                throw CoinViewError("branch omission marker differs from accepted history");
            return true;
        });
    }

    void check_branch_omissions(const std::optional<RestartAnchor>& anchor, const Hash& tip) const {
        if (!supports_branch_omissions) return;
        Statement records(database, "SELECT o.block_id,o.marker,b.arrival,r.root FROM branch_omissions o "
                                    "LEFT JOIN blocks b ON b.id=o.block_id "
                                    "LEFT JOIN branch_roots r ON r.block_id=o.block_id");
        while (records.row()) {
            const auto id = fixed<48>(records.bytes(0, 48));
            const auto arrival = records.number(2);
            if (arrival <= 0 || id == genesis || id == tip ||
                fixed<48>(records.bytes(1, 48)) != branch_omission_marker(id, fixed<48>(records.bytes(3, 48))))
                throw CoinViewError("branch omission marker differs from accepted history or selected state");
            if (!anchor || static_cast<std::uint64_t>(arrival) > anchor->blocks)
                throw Error("omitted branch state requires a local restart anchor covering the omission");
        }
    }

    Hash stored_root(const Hash& id) const {
        return coin_view_read([&] {
            Statement query(database, "SELECT root FROM branch_roots WHERE block_id=?1");
            query.bytes(1, id);
            if (!query.row()) throw Error("authenticated branch root is missing");
            const auto root = fixed<48>(query.bytes(0, 48));
            if (query.row()) throw Error("duplicate authenticated branch root");
            return root;
        });
    }

    Hash compare_root(const Hash& id, const Hash& expected) const {
        if (stored_root(id) != expected)
            throw CoinViewError("stored branch root differs from verified history");
        return expected;
    }
    Hash require_root(const detail::RootAuthority& verified, const Hash& id) const {
        if (id == genesis) return {};
        return compare_root(id, verified.require(id));
    }
    Hash require_root(const PreparedRoots& verified, const Hash& id) const {
        if (id == genesis) return {};
        const auto found = verified.find(id);
        if (found == verified.end()) throw CoinViewError("authenticated parent root was not verified");
        return compare_root(id, found->second);
    }
    Hash require_root(const Hash& id) const {
        if (!roots) throw CoinViewError("verified root authority is unavailable");
        return require_root(*roots, id);
    }
    Hash materialized_root(const Hash& id) const {
        const auto root = require_root(id);
        if (branch_omitted(id, root)) throw BranchStateUnavailable(id);
        return root;
    }
    void publish_roots(const PreparedRoots& prepared) {
        if (!persistent) return;
        try {
            if (!roots || prepared.empty() || prepared.size() > MAX_STAGED_FORK_BLOCKS)
                throw CoinViewError("invalid prepared root publication");
            // Finish the scratch publication immediately before the main
            // COMMIT. No authority write can fail after its acknowledgement.
            // An uncertain scratch or main commit requires reopening; the
            // scratch database is never recovered as durable state.
            roots->begin();
            for (const auto& [id, root] : prepared) roots->insert(id, root);
            roots->commit();
        } catch (...) {
            failed = true;
            throw;
        }
    }

    void insert_root(const Hash& id, const Hash& root) {
        Statement query(database, "INSERT INTO branch_roots(block_id,root) VALUES(?1,?2)");
        query.bytes(1, id);
        query.bytes(2, root);
        query.done();
        if (sqlite3_changes(database) != 1 || stored_root(id) != root)
            throw CoinViewError("failed to publish exact authenticated branch root");
    }

    void derive_root(detail::RootAuthority& verified, SqliteBranchNodes& nodes, const Hash& id,
                     const Hash& parent, const LedgerDelta& delta, bool writing) {
        const auto root = detail::apply_branch_delta(nodes, parent, delta);
        if (writing) insert_root(id, root);
        else if (stored_root(id) != root)
            throw CoinViewError("stored branch root differs from canonical replay");
        verified.insert(id, root);
    }

    void replay_root(detail::RootAuthority& verified, SqliteBranchNodes& nodes, const Hash& id,
                     const Block& block, const std::vector<BlockHeader>& headers,
                     const LedgerDelta& delta, bool writing) {
        const auto parent = require_root(verified, block.header.previous);
        if (branch_omitted(block.header.previous, parent))
            throw BranchStateUnavailable(block.header.previous);
        const detail::PersistentBranchView view(nodes, parent);
        if (validate_block_delta(block, headers, view, params,
                std::max(unix_time(), block.header.timestamp)) != delta)
            throw CoinViewError("authenticated replay disagrees with cached ledger delta");
        derive_root(verified, nodes, id, parent, delta, writing);
    }

    void check_root_count(const detail::RootAuthority& verified) const {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::primary_checks);
#endif
        if (scalar(database, "SELECT count(*) FROM branch_roots") !=
            static_cast<sqlite3_int64>(verified.size()))
            throw CoinViewError("authenticated branch root set is incomplete or contains extra entries");
    }

    /** Derive roots from the empty genesis state in arrival order. When
     * validating a cached startup or migration, execute consensus over each
     * canonical body and its already-derived parent, then compare the cached
     * delta. Explicit reindex/verify has independently replayed those bodies.
     */
    std::unique_ptr<detail::RootAuthority> derive_roots(const Chain& chain, bool writing, bool replay) {
        auto verified = std::make_unique<detail::RootAuthority>();
        verified->begin();
        const auto before = sqlite3_total_changes64(database);
        SqliteBranchNodes nodes(database, writing);
        chain.visit_arrivals([&](const Hash& id) {
            const auto& entry = chain.entry(id);
            const auto delta = chain.delta(id);
            if (replay) {
                const auto block = read_block(id, entry.body_hash);
                const auto headers = chain.validation_ancestry(entry.header.previous);
                replay_root(*verified, nodes, id, block, headers, *delta, writing);
            } else derive_root(*verified, nodes, id, require_root(*verified, entry.header.previous),
                               *delta, writing);
        });
        check_root_count(*verified);
        if (writing) {
            if (nodes.inserted() > std::numeric_limits<std::size_t>::max() - verified->size())
                throw Error("branch rebuild row count overflow");
            require_changes(before, nodes.inserted() + verified->size());
        }
        verified->commit();
        return verified;
    }

    void check_history(const Chain& chain, bool include_state, bool verify_omitted_undo = false) const {
        std::size_t seen = 0;
        entries(include_state, [&](CachedBlock record) {
            if (seen >= chain.arrival_count())
                throw Error("stored history differs from validated arrival order");
            const auto id = chain.arrival_id(seen++);
            const auto& expected = chain.entry(id);
            if (block_id(record.block.header) != id ||
                block_body_checksum(encode_block(record.block)) != expected.body_hash ||
                (include_state && (record.work != expected.work || record.delta != *chain.delta(id))))
                throw Error("stored history differs from validated block or delta");
        }, nullptr, 0, verify_omitted_undo ? &chain : nullptr);
        if (seen != chain.arrival_count())
            throw Error("stored history differs from validated arrival order");
    }

    void activate_branches(const Chain& chain) {
        TransactionScope transaction(database);
        require_tip(chain.tip());
        check_ledger(chain.ledger());
        check_history(chain, true);
        create_branch_tables();
        auto verified = derive_roots(chain, true, true);
        execute(database, "PRAGMA user_version=3");
        check_branch_tables();
        transaction.commit();
        roots = std::move(verified);
        persistent = true;
    }

    void activate_block_metadata(const Chain& chain) {
        WriteTransactionScope transaction(database, operation_active, failed);
        require_tip(chain.tip());
        check_branch_tables();
        check_ledger(chain.ledger());
        check_history(chain, true);
        check_root_count(*roots);
        transaction.begin_apply();
        execute(database, block_metadata::TABLE);
        const auto before = sqlite3_total_changes64(database);
        sqlite3_int64 arrival = 0;
        chain.visit_arrivals([&](const Hash& id) {
            (void)require_root(id);
            block_metadata::insert(database, ++arrival, id, chain.entry(id));
        });
        require_changes(before, chain.arrival_count());
        // Neither history nor its existing authority is rewritten by this upgrade.
        durable_metadata = true;
        execute(database, "PRAGMA user_version=4");
        transaction.begin_selected();
        check_branch_tables();
        check_history(chain, true);
        check_integrity();
        check_owner_index();
        transaction.commit();
    }

    void activate_separate_bodies(const Chain& chain) {
        WriteTransactionScope transaction(database, operation_active, failed);
        require_tip(chain.tip());
        check_branch_tables();
        check_ledger(chain.ledger());
        check_history(chain, true);
        check_root_count(*roots);
        transaction.begin_apply();
        const auto before = sqlite3_total_changes64(database);
        execute(database, block_bodies::TABLE);
        execute(database, "INSERT INTO block_bodies(arrival,body) SELECT arrival,body FROM blocks ORDER BY arrival");
        require_changes(before, chain.arrival_count());
        block_bodies::check_coverage(database);
        execute(database, "ALTER TABLE blocks DROP COLUMN body; PRAGMA user_version=5");
        separate_bodies = true;
        transaction.begin_selected();
        check_branch_tables();
        check_history(chain, true);
        check_integrity();
        check_owner_index();
        transaction.commit();
    }

    void activate_undo_omissions(const Chain& chain) {
        WriteTransactionScope transaction(database, operation_active, failed);
        require_tip(chain.tip());
        check_branch_tables();
        check_history(chain, true);
        transaction.begin_apply();
        execute(database, "PRAGMA user_version=6");
        supports_undo_omissions = true;
        transaction.begin_selected();
        check_branch_tables();
        transaction.commit();
    }

    void require_changes(sqlite3_int64 before, std::size_t expected) {
        if (before < 0 ||
            expected > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max() - before) ||
            sqlite3_total_changes64(database) != before + static_cast<sqlite3_int64>(expected)) {
            failed = true;
            throw CoinViewError("unexpected chainstate mutation; reopen the node");
        }
    }

    std::size_t entry_writes() const { return 1U + durable_metadata + separate_bodies; }

    std::size_t update_writes(const Chain& chain, const ChainUpdate& change) const {
        std::size_t count = entry_writes();
        const auto charge = [&](std::size_t amount) {
            if (amount > std::numeric_limits<std::size_t>::max() - count)
                throw Error("chainstate update row count overflow");
            count += amount;
        };
        const auto delta = [&](const LedgerDelta& value) {
            charge(value.spent.size());
            charge(value.created.size());
            charge(value.transaction_ids.size());
        };
        if (change.tip_changed) {
            for (std::uint64_t i = 0; i < change.disconnect.size(); ++i)
                charge(chain.entry(change.disconnect.at(i)).undo_items());
            for (std::uint64_t i = 0; i < change.connect.size(); ++i)
                charge(chain.entry(change.connect.at(i)).undo_items());
            delta(change.entry.resident_delta());
            charge(1); // selected tip
        }
        return count;
    }

    bool body_available(const Statement& query, bool has_body, int omitted, sqlite3_int64 arrival,
                        const Hash& id, const Hash& checksum) const {
        if (block_bodies::check_presence(query, has_body, omitted, arrival, id, checksum)) return true;
        (void)block_metadata::omitted_header(database, arrival, id, checksum);
        return false;
    }

    void require_body(const Statement& query, bool has_body, int omitted, sqlite3_int64 arrival,
                      const Hash& id, const Hash& checksum) const {
        if (!body_available(query, has_body, omitted, arrival, id, checksum)) throw BlockBodyUnavailable(id);
    }

    Block read_block(const Hash& id, const Hash& expected_body_hash) const {
        if (!separate_bodies) return block_metadata::read_block(database, durable_metadata, id, expected_body_hash);
        Statement query(database, "SELECT b.arrival,b.body_hash,p.body,p.omitted FROM blocks b "
                                  "LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.id=?1");
        query.bytes(1, id);
        if (!query.row()) throw Error("stored block record is missing");
        const auto arrival = query.number(0);
        const auto stored_hash = fixed<48>(query.bytes(1, 48));
        if (stored_hash != expected_body_hash) throw Error("stored block body differs from the loaded chain index");
        require_body(query, !query.null(2), 3, arrival, id, stored_hash);
        auto block = checked_block(id, query.bytes(2, MAX_BLOCK_BYTES), stored_hash);
        if (query.row()) throw Error("stored block body is duplicated");
        block_metadata::check_record(database, arrival, id, encode_header(block.header), stored_hash);
        return block;
    }

    std::vector<Hash> fork_body_omissions(const Chain& chain, const BlockPath& disconnect,
                                         const BlockPath& connect, bool recover_disconnected) const {
        if (!allow_anchored_omissions) return {};
        constexpr std::size_t max_requests = 32;
        std::vector<Hash> missing;
        Statement row(database, "SELECT b.arrival,b.body_hash,p.body IS NOT NULL,p.omitted,"
                                "CASE WHEN length(b.undo)=?2 THEN b.undo END,b.state_hash FROM blocks b "
                                "LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.id=?1");
        const auto check = [&](const BlockPath& path, bool needs_all_bodies) {
            if (!needs_all_bodies && !undo_omission_prefix) return;
            for (std::uint64_t i = 0; i < path.size() && missing.size() < max_requests; ++i) {
                const auto id = path.at(i);
                row.bytes(1, id);
                row.number(2, undo_omission::SIZE);
                if (!row.row()) throw CoinViewError("fork body record is missing");
                if (row.number(2) == 0 && (needs_all_bodies || !row.null(4))) {
                    const auto arrival = row.number(0);
                    const auto entry = chain.entry(id);
                    if (fixed<48>(row.bytes(1, 48)) != entry.body_hash)
                        throw CoinViewError("fork body record differs from the loaded chain index");
                    if (!needs_all_bodies) {
                        const auto ordinal = static_cast<std::uint64_t>(arrival);
                        const auto undo_hash = fixed<48>(row.bytes(5, 48));
                        if (arrival <= 0 || ordinal > *undo_omission_prefix ||
                            entry.undo_hash() != undo_hash ||
                            undo_omission::check(row.bytes(4, undo_omission::SIZE), ordinal, id, undo_hash) !=
                                entry.undo_items())
                            throw CoinViewError("fork undo omission differs from the loaded chain index");
                    }
                    (void)block_bodies::check_presence(row, false, 3, arrival, id, entry.body_hash);
                    (void)block_metadata::omitted_header(database, arrival, id, entry.body_hash);
                    missing.push_back(id);
                }
                row.reset();
            }
        };
        check(disconnect, recover_disconnected);
        check(connect, false);
        return missing;
    }

    LedgerDelta replay_undo(const Chain& chain, const Block& block, const CoinViewScope* scope) {
        return coin_view_read([&] {
            const auto parent = materialized_root(block.header.previous);
            const SqliteBranchNodes nodes(database, false, scope);
            const detail::PersistentBranchView view(nodes, parent);
            const auto headers = chain.validation_ancestry(block.header.previous);
            return validate_block_delta(block, headers, view, params, std::max(unix_time(), block.header.timestamp));
        });
    }

    LedgerDelta replay_omitted_undo(const Chain& chain, const Hash& id, std::size_t items) {
        const auto entry = chain.entry(id);
        if (items != entry.undo_items())
            throw CoinViewError("undo omission count differs from the loaded chain index");
        const auto replay = [&](const CoinViewScope* scope) {
            // Preserve the typed absence so the peer runtime can fetch this
            // body before trying the reorganization again.
            const auto block = read_block(id, entry.body_hash);
            return replay_undo(chain, block, scope);
        };
        if (operation_active) return replay(nullptr);
        LedgerDelta result;
        read_snapshot(std::nullopt, [&](const ReadTransactionScope& snapshot) { result = replay(&snapshot); });
        return result;
    }

    bool retain_replayed_undo(const Chain& chain, const Hash& id, const ChainEntry& entry,
                              std::span<const Byte> canonical, const CoinViewScope& scope,
                              Statement& lookup, Statement& update, std::size_t remaining) {
        scope.require_pinned();
        lookup.bytes(1, id);
        if (!lookup.row()) throw CoinViewError("persistent undo record is missing");
        const auto arrival = lookup.number(0);
        if (arrival <= 0 || static_cast<std::uint64_t>(arrival) > chain.arrival_count() ||
            chain.arrival_id(static_cast<std::size_t>(arrival - 1)) != id)
            throw CoinViewError("undo arrival differs from the loaded chain index");
        const auto state_hash = fixed<48>(lookup.bytes(2, 48));
        if (fixed<64>(lookup.bytes(1, 64)) != entry.work || entry.undo_hash() != state_hash)
            throw CoinViewError("persistent undo commitment differs from the loaded chain index");
        const auto retained = lookup.bytes(3, codec::MAX_DELTA_BYTES);
        if (lookup.row()) throw CoinViewError("persistent undo record is duplicated");
        lookup.reset();
        scope.require_pinned();

        if (retained.size() != undo_omission::SIZE) {
            if (!std::ranges::equal(retained, canonical))
                throw CoinViewError("stored undo differs from replayed bytes");
            return false;
        }
        if (!supports_undo_omissions || !undo_omission_prefix ||
            static_cast<std::uint64_t>(arrival) > *undo_omission_prefix)
            throw CoinViewError("undo omission is outside the restart anchor");
        if (undo_omission::check(retained, static_cast<std::uint64_t>(arrival), id, state_hash) !=
            entry.undo_items())
            throw CoinViewError("undo omission count differs from the loaded chain index");
        // Retention is opportunistic. A large delta keeps its checked marker;
        // ordinary reads can still reconstruct it through the existing path.
        if (canonical.size() > remaining) return false;

        const auto before = sqlite3_total_changes64(database);
        update.bytes(1, canonical);
        update.bytes(2, id);
        update.number(3, arrival);
        update.bytes(4, entry.work);
        update.bytes(5, state_hash);
        update.bytes(6, retained);
        scope.require_pinned();
        update.done();
        if (sqlite3_changes64(database) != 1)
            throw CoinViewError("failed to retain replayed undo");
        update.reset();
        scope.require_pinned();
        require_changes(before, 1);
        return true;
    }

    bool omit_undo_record(const Chain& chain, const Hash& id, Statement& lookup, Statement& update,
                          const Block* archived = nullptr) {
        lookup.bytes(1, id);
        if (!lookup.row()) throw Error("undo omission requires an accepted non-genesis block");
        const auto arrival = lookup.number(0);
        if (arrival <= 0 || !undo_omission_prefix || static_cast<std::uint64_t>(arrival) > *undo_omission_prefix)
            throw Error("undo omission is outside the restart anchor");
        if (chain.arrival_id(static_cast<std::size_t>(arrival - 1)) != id)
            throw CoinViewError("undo arrival differs from the loaded chain index");
        const auto entry = chain.entry(id);
        const auto state_hash = fixed<48>(lookup.bytes(2, 48));
        if (fixed<64>(lookup.bytes(1, 64)) != entry.work || entry.undo_hash() != state_hash)
            throw CoinViewError("persistent undo commitment differs from the loaded chain index");
        const auto retained = lookup.bytes(3, codec::MAX_DELTA_BYTES);
        if (lookup.row()) throw CoinViewError("persistent undo record is duplicated");
        lookup.reset();

        // An archive caller has already matched the complete block against
        // its authenticated header and body commitment.
        // A previous prune may also have omitted its parent tree. An exact
        // marker covered by the loaded anchor needs no new undo omission.
        // Keep replaying when the parent is retained, and never use this path
        // to discard a previously retained undo record.
        if (archived && supports_branch_omissions && retained == undo_omission::encode(
                static_cast<std::uint64_t>(arrival), id, state_hash, entry.undo_items()) &&
            branch_omitted(entry.header.previous, require_root(entry.header.previous)))
            return false;
        const auto delta = archived ? replay_undo(chain, *archived, nullptr)
                                    : replay_omitted_undo(chain, id, entry.undo_items());
        const auto canonical = codec::delta(delta);
        const auto items = delta.spent.size() + delta.created.size() + delta.transaction_ids.size();
        if (items != entry.undo_items() || codec::state_hash(id, entry.work, canonical) != state_hash)
            throw CoinViewError("replayed undo differs from the loaded chain index");
        const auto marker = undo_omission::encode(static_cast<std::uint64_t>(arrival), id, state_hash, items);
        if (retained == marker) return false;
        if (retained != canonical) throw CoinViewError("stored undo differs from replayed bytes");

        update.bytes(1, marker);
        update.bytes(2, id);
        update.done();
        update.reset();
        return true;
    }

    bool replace_body(const BodyRepair& repair, bool omissions_only = false) {
        Statement query(database, separate_bodies
            ? "SELECT b.arrival,b.body_hash,p.body IS ?2,p.body IS NOT NULL,p.omitted FROM blocks b "
              "LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.id=?1"
            : "SELECT arrival,body_hash,body IS ?2 FROM blocks WHERE id=?1");
        query.bytes(1, repair.id);
        query.bytes(2, repair.canonical);
        if (!query.row()) throw Error("body repair requires an existing block record");
        const auto arrival = query.number(0);
        if (fixed<48>(query.bytes(1, 48)) != repair.checksum)
            throw Error("body repair checksum differs from the stored block commitment");
        const bool identical = query.number(2) == 1;
        if (separate_bodies) {
            const bool retained = block_bodies::check_presence(query, query.number(3) == 1, 4, arrival,
                                                                repair.id, repair.checksum);
            if (omissions_only && retained && !identical)
                throw Error("omission recovery cannot replace a retained block body");
        }
        if (query.row()) throw Error("body repair found duplicate block records");
        block_metadata::check_record(database, arrival, repair.id, repair.header, repair.checksum);
        if (identical) return false;

        const auto before = sqlite3_total_changes64(database);
        Statement update(database, separate_bodies
            ? "UPDATE block_bodies SET body=?1,omitted=NULL WHERE arrival=?2"
            : "UPDATE blocks SET body=?1 WHERE arrival=?2 AND id=?3");
        update.bytes(1, repair.canonical);
        update.number(2, arrival);
        if (!separate_bodies) update.bytes(3, repair.id);
        update.done();
        require_changes(before, 1);
        return true;
    }

    std::uint64_t restore_omissions(const BodySource& read) {
        if (!separate_bodies) throw Error("restoring omitted bodies requires schema v5 or later");
        Statement lookup(database, "SELECT b.arrival,b.body_hash,p.omitted FROM blocks b "
                                   "JOIN block_bodies p ON p.arrival=b.arrival "
                                   "WHERE b.id=?1 AND p.body IS NULL");
        Statement update(database, "UPDATE block_bodies SET body=?1,omitted=NULL WHERE arrival=?2");
        std::uint64_t restored = 0;
        read([&](const Block& block, const Hash& checksum) {
            if (failed || sqlite3_txn_state(database, "main") != SQLITE_TXN_WRITE)
                throw CoinViewError("body recovery lost its write transaction");
            const auto id = block_id(block.header);
            lookup.bytes(1, id);
            if (!lookup.row()) {
                lookup.reset();
                return;
            }
            const auto arrival = lookup.number(0);
            if (fixed<48>(lookup.bytes(1, 48)) != checksum)
                throw Error("candidate body differs from the stored block commitment");
            (void)block_bodies::check_presence(lookup, false, 2, arrival, id, checksum);
            if (lookup.row()) throw Error("omitted block body is duplicated");
            lookup.reset();
            block_metadata::check_record(database, arrival, id, encode_header(block.header), checksum);
            const auto canonical = encode_block(block);
            if (canonical.size() > MAX_BLOCK_BYTES || block_body_checksum(canonical) != checksum)
                throw Error("candidate bytes differ from the stored block commitment");
            const auto before = sqlite3_total_changes64(database);
            update.bytes(1, canonical);
            update.number(2, arrival);
            update.done();
            update.reset();
            require_changes(before, 1);
            ++restored;
        });
        return restored;
    }

    /** Consume one owned record at a time. The query is finalized on return,
     * before a reindex can begin writing repaired derived state.
     */
    void entries(bool include_state, const CachedBlockConsumer& consume,
                 StartupStorageReport* report = nullptr, std::uint64_t skip = 0,
                 const Chain* independently_replayed = nullptr) const {
        if (skip > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
            throw Error("anchored prefix count exceeds arrival range");
        if (durable_metadata) block_metadata::check_count(database);
        if (separate_bodies) block_bodies::check_coverage(database);
        const char* records = skip == 0
            ? "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks ORDER BY arrival"
            : "SELECT arrival,id,body,body_hash,work,undo,state_hash FROM blocks WHERE arrival>?1 ORDER BY arrival";
        if (separate_bodies)
            records = skip == 0
                ? "SELECT b.arrival,b.id,p.body,b.body_hash,b.work,b.undo,b.state_hash,p.omitted FROM blocks b "
                  "LEFT JOIN block_bodies p ON p.arrival=b.arrival ORDER BY b.arrival"
                : "SELECT b.arrival,b.id,p.body,b.body_hash,b.work,b.undo,b.state_hash,p.omitted FROM blocks b "
                  "LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.arrival>?1 ORDER BY b.arrival";
        Statement query(database, records);
        sqlite3_int64 arrival = static_cast<sqlite3_int64>(skip);
        if (skip != 0) query.number(1, arrival);
        while (query.row()) {
            if (arrival == std::numeric_limits<sqlite3_int64>::max() || query.number(0) != ++arrival)
                throw Error("chainstate arrival order is incomplete");
            const auto id = fixed<48>(query.bytes(1, 48));
            const auto checksum = fixed<48>(query.bytes(3, 48));
            if (separate_bodies) require_body(query, !query.null(2), 7, arrival, id, checksum);
            const auto body = query.bytes(2, MAX_BLOCK_BYTES);
            auto block = checked_block(id, body, checksum);
            if (durable_metadata) block_metadata::check_record(database, arrival, id,
                                                              encode_header(block.header), checksum);
            CachedBlock value{std::move(block), {}, {}};
            if (include_state) {
                value.work = fixed<64>(query.bytes(4, 64));
                const auto undo = query.bytes(5, codec::MAX_DELTA_BYTES);
                value.state_hash = fixed<48>(query.bytes(6, 48));
                if (supports_undo_omissions && undo.size() == undo_omission::SIZE) {
                    const auto position = static_cast<std::uint64_t>(arrival);
                    const auto items = undo_omission::check(undo, position, id, value.state_hash);
                    if (!independently_replayed || !undo_omission_prefix || position > *undo_omission_prefix)
                        throw Error("block undo is explicitly omitted: " + hex(id) + ". Use an anchored open or reindex.");
                    const auto entry = independently_replayed->entry(id);
                    const auto delta = independently_replayed->delta(id);
                    if (items != entry.undo_items() || detail::undo_commitment(id, value.work, *delta) != value.state_hash)
                        throw CoinViewError("undo omission differs from independent replay");
                    value.delta = *delta;
                } else {
                    if (codec::state_hash(id, value.work, undo) != value.state_hash)
                        throw Error("chainstate undo checksum failed");
                    value.delta = codec::delta(undo);
                }
                if (report) {
                    // SQLite's maximum database size is less than 2^64 bytes;
                    // each stored payload is counted once in this ordered scan.
                    ++report->block_records;
                    report->body_bytes += body.size();
                    report->undo_bytes += undo.size();
                    report->largest_record_payload_bytes = std::max(
                        report->largest_record_payload_bytes,
                        static_cast<std::uint64_t>(body.size()) + undo.size());
                }
            }
            consume(std::move(value));
        }
    }
    /** Read the bounded metadata fields of the prefix. Its roots cannot be used
     * until the complete commitment matches the independently retained anchor. */
    void anchored_entries(const RestartAnchor& anchor, OmittedBodyPolicy body_policy,
                          const std::function<void(const AnchoredIndexRecord&, const Hash&)>& consume) const {
        if (anchor.blocks > static_cast<std::uint64_t>(std::numeric_limits<sqlite3_int64>::max()))
            throw Error("anchored prefix count exceeds arrival range");
        RestartCommitment commitment(params);
        Statement query(database, separate_bodies
            ? "SELECT b.arrival,b.id,b.body_hash,b.work,b.state_hash,typeof(p.body),typeof(b.undo),p.omitted "
              "FROM blocks b LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.arrival<=?1 ORDER BY b.arrival"
            : "SELECT arrival,id,body_hash,work,state_hash,typeof(body),typeof(undo) "
              "FROM blocks WHERE arrival<=?1 ORDER BY arrival");
        query.number(1, static_cast<sqlite3_int64>(anchor.blocks));
        sqlite3_int64 arrival = 0;
        while (query.row()) {
            if (arrival == std::numeric_limits<sqlite3_int64>::max() || query.number(0) != ++arrival)
                throw Error("anchored block order or storage type is inconsistent");
            const auto id = fixed<48>(query.bytes(1, 48));
            const auto checksum = fixed<48>(query.bytes(2, 48));
            const auto type = query.text(5);
            const bool retained = !separate_bodies ||
                block_bodies::check_presence(query, type != "null", 7, arrival, id, checksum);
            if ((retained && type != "blob") || query.text(6) != "blob")
                throw Error("anchored block order or storage type is inconsistent");
            const auto header = [&] {
                if (!retained) {
                    const auto omitted = block_metadata::omitted_header(database, arrival, id, checksum);
                    if (body_policy != OmittedBodyPolicy::allow_anchored) throw BlockBodyUnavailable(id);
                    return omitted;
                }
                ReadBlob body(database, "body", arrival, separate_bodies ? "block_bodies" : "blocks");
                if (body.size() < static_cast<int>(BLOCK_HEADER_BYTES + 4) ||
                    body.size() > static_cast<int>(MAX_BLOCK_BYTES))
                    throw Error("anchored block body length is invalid");
                std::array<Byte, BLOCK_HEADER_BYTES> encoded{};
                body.read(encoded, 0);
                body.close();
                if (durable_metadata) block_metadata::check_record(database, arrival, id, encoded, checksum);
                return decode_header(encoded);
            }();
            const auto state_hash = fixed<48>(query.bytes(4, 48));
            ReadBlob undo(database, "undo", arrival);
            const auto items = [&] {
                if (!supports_undo_omissions || undo.size() != static_cast<int>(undo_omission::SIZE))
                    return anchored_undo_items(undo);
                std::array<Byte, undo_omission::SIZE> marker{};
                undo.read(marker, 0);
                return undo_omission::check(marker, static_cast<std::uint64_t>(arrival), id, state_hash);
            }();
            undo.close();
            const AnchoredIndexRecord record{id, header, checksum,
                fixed<64>(query.bytes(3, 64)), state_hash, items};
            const auto root = stored_root(id);
            commitment.add(record, root);
            consume(record, root);
        }
        if (commitment.finish() != anchor)
            throw CoinViewError("local restart anchor does not match the stored history prefix");
    }
    void check_ledger(const Ledger& expected) const {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::selected_state);
#endif
        // Outpoint keys end in a four-byte little-endian index. For valid
        // indexes below 256, byte order agrees with the map's numeric order.
        static_assert(MAX_OUTPUTS <= 256, "revisit the chainstate outpoint scan order for wider indexes");
        auto coin = expected.coins.begin();
        Statement coins(database, "SELECT outpoint,value,checksum FROM coins ORDER BY outpoint");
        while (coins.row()) {
            const auto [point, value] = checked_coin_row(coins);
            if (coin == expected.coins.end() || coin->first != point || coin->second != value)
                throw Error("cached UTXO is inconsistent");
            ++coin;
        }
        if (coin != expected.coins.end()) throw Error("cached UTXO set is incomplete");
        auto next = expected.transaction_ids.begin();
        Statement ids(database, "SELECT id FROM transaction_ids ORDER BY id");
        while (ids.row()) {
            if (next == expected.transaction_ids.end() || *next != fixed<48>(ids.bytes(0, 48)))
                throw Error("cached transaction history is inconsistent");
            ++next;
        }
        if (next != expected.transaction_ids.end()) throw Error("cached transaction history is incomplete");
    }
    SelectedStateCounts check_streamed_ledger(const detail::BranchNodeStore& nodes, const Hash& root,
        const std::function<void(const OutPoint&, const Coin&)>& visit_coin = {},
        const std::function<void(const Hash&)>& visit_id = {}) const {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
        startup_timing::PhaseScope timing(startup_timing::Phase::selected_state);
#endif
        static_assert(MAX_OUTPUTS <= 256);
        Statement coins(database, "SELECT outpoint,value,checksum FROM coins ORDER BY outpoint");
        Statement ids(database, "SELECT id FROM transaction_ids ORDER BY id");
        SelectedStateCounts counts;
        detail::visit_branch_ledger(nodes, root, [&](const OutPoint& point, const Coin& coin) {
            if (!coins.row() || checked_coin_row(coins) != std::pair{point, coin})
                throw CoinViewError("selected UTXO table differs from authenticated tree");
            if (counts.coins == std::numeric_limits<std::size_t>::max()) throw Error("selected coin count overflow");
            ++counts.coins;
            if (visit_coin) visit_coin(point, coin);
            return true;
        }, [&](const Hash& id) {
            if (!ids.row() || fixed<48>(ids.bytes(0, 48)) != id)
                throw CoinViewError("selected history table differs from authenticated tree");
            if (counts.transaction_ids == std::numeric_limits<std::size_t>::max())
                throw Error("selected transaction count overflow");
            ++counts.transaction_ids;
            if (visit_id) visit_id(id);
            return true;
        });
        if (coins.row() || ids.row()) throw CoinViewError("selected tables contain extra unauthenticated entries");
        return counts;
    }
    /** Rebuild derived tables inside the transaction that supplied the replay bodies. */
    std::unique_ptr<detail::RootAuthority> rebuild(const Chain& chain, bool rebuild_branches) {
        check_history(chain, false);
        const auto before = sqlite3_total_changes64(database);
        std::size_t expected_writes = 1; // selected tip metadata
        const auto charge = [&](std::uint64_t count) {
            if (count > std::numeric_limits<std::size_t>::max() - expected_writes)
                throw Error("reindex row count overflow");
            expected_writes += static_cast<std::size_t>(count);
        };
        charge(static_cast<std::uint64_t>(scalar(database, "SELECT count(*) FROM coins")));
        charge(static_cast<std::uint64_t>(scalar(database, "SELECT count(*) FROM transaction_ids")));
        charge(chain.arrival_count());
        charge(chain.ledger().coins.size());
        charge(chain.ledger().transaction_ids.size());
        execute(database, "DROP INDEX IF EXISTS coins_by_owner");
        execute(database, "DELETE FROM coins; DELETE FROM transaction_ids");
        chain.visit_arrivals([&](const Hash& id) {
            const auto& entry = chain.entry(id);
            const auto undo = codec::delta(*chain.delta(id));
            Statement query(database, "UPDATE blocks SET work=?1,undo=?2,state_hash=?3 WHERE id=?4");
            query.bytes(1, entry.work);
            query.bytes(2, undo);
            query.bytes(3, codec::state_hash(id, entry.work, undo));
            query.bytes(4, id);
            query.done();
            if (sqlite3_changes(database) != 1) throw Error("reindex lost a stored block");
        });
        for (const auto& [point, coin] : chain.ledger().coins) insert_coin(point, coin);
        for (const auto& id : chain.ledger().transaction_ids) transaction_id(id, true);
        install_owner_index();
        metadata("tip", chain.tip());
        require_changes(before, expected_writes);
        // Reindex may repair values that violate derived-table CHECK constraints.
        // Check the repaired database before making any of those repairs durable.
        std::unique_ptr<detail::RootAuthority> verified;
        if (rebuild_branches) {
            // Only derived tree data is replaced. Canonical block records and
            // their arrival order remain intact. Rollback preserves old roots.
            execute(database, "DROP TABLE IF EXISTS branch_omissions; DROP TABLE IF EXISTS branch_roots;"
                              " DROP TABLE IF EXISTS branch_nodes");
            create_branch_tables();
            if (supports_branch_omissions) execute(database, BRANCH_OMISSIONS_TABLE);
            verified = derive_roots(chain, true, false);
            execute(database, supports_branch_omissions ? "PRAGMA user_version=7" :
                supports_undo_omissions ? "PRAGMA user_version=6" :
                (separate_bodies ? "PRAGMA user_version=5" :
                (durable_metadata ? "PRAGMA user_version=4" : "PRAGMA user_version=3")));
            check_branch_tables();
        }
        // Verify every repaired row against the independently replayed history
        // within the write transaction. SQLite's integrity check cannot detect
        // a well-formed but incorrect undo, coin, historical ID or selected tip.
        check_history(chain, true);
        check_ledger(chain.ledger());
        require_tip(chain.tip());
        check_integrity();
        check_owner_index();
        return verified;
    }
    /** Append only locally validated records while the caller owns a read snapshot. */
    template<class Records>
    void commit_restart_snapshot(RestartCommitment& commitment, Records&& records,
                                 detail::RestartRootMapCommitment* root_map = nullptr) {
        check_branch_tables();
        check_root_count(*roots);
        sqlite3_int64 arrival = 0;
        if (durable_metadata) block_metadata::check_count(database);
        if (separate_bodies) block_bodies::check_coverage(database);
        records([&](const AnchoredIndexRecord& record) {
            if (durable_metadata) block_metadata::check_record(database, ++arrival, record.id,
                encode_header(record.header), record.body_hash);
            const auto root = require_root(record.id);
            commitment.add(record, root);
            if (root_map) root_map->add(record.id, root);
        });
    }
    template<class Consumer> void read_snapshot(const std::optional<Hash>& expected_tip, Consumer&& consume);
    template<class Read> BranchRestoreReport replay_branch(const Chain& chain, const Hash& ancestor,
        std::span<const Hash> lineage, Read&& read);
};

Chainstate::Chainstate(const std::filesystem::path& directory, const ConsensusParams& params)
    : impl_(std::make_unique<Impl>(directory, params)) {}
Chainstate::~Chainstate() = default;

void Chainstate::load(Chain& chain, BlockLog& legacy, ChainstateMode mode,
                      std::optional<RestartAnchor> anchor, bool disk_selected, OmittedBodyPolicy body_policy,
                      const std::optional<VerifiedMetadataRestart>& verified_restart) {
    load_impl(chain, legacy, mode, anchor, disk_selected, body_policy, {}, verified_restart);
}

void Chainstate::repair_block_body(const std::filesystem::path& directory, const ConsensusParams& params,
                                  const Hash& id, const Hash& expected_body_hash, const Bytes& canonical) {
    if (canonical.size() < BLOCK_HEADER_BYTES + 4 || canonical.size() > MAX_BLOCK_BYTES)
        throw Error("body repair requires a body within the canonical size limits");
    if (id == block_id(genesis_block(params).header)) throw Error("genesis has no stored body to repair");
    const BodyRepair repair{id, expected_body_hash, canonical,
        encode_header(checked_block(id, canonical, expected_body_hash).header)};
    repair_history(directory, params, [&](Impl& state) { state.replace_body(repair); });
}

std::uint64_t Chainstate::restore_omitted_bodies(const std::filesystem::path& directory,
                                              const ConsensusParams& params, const BodySource& read,
                                              HistoryRecoveryMode mode) {
    std::uint64_t restored = 0;
    const auto startup = mode == HistoryRecoveryMode::reindex ? ChainstateMode::reindex : ChainstateMode::normal;
    repair_history(directory, params, [&](Impl& state) { restored = state.restore_omissions(read); }, startup);
    return restored;
}

void Chainstate::repair_history(const std::filesystem::path& directory, const ConsensusParams& params,
                               const RepairStage& repair, ChainstateMode mode) {
    check_history_directory(directory);
    Chain chain(params);
    BlockLog legacy(directory, chain.genesis_id(), params.network);
    Chainstate store(directory, params);
    store.load_impl(chain, legacy, mode, std::nullopt, false, OmittedBodyPolicy::require_all, repair);
}

void Chainstate::load_impl(Chain& chain, BlockLog& legacy, ChainstateMode mode,
                          std::optional<RestartAnchor> anchor, bool disk_selected, OmittedBodyPolicy body_policy,
                          const RepairStage& repair,
                          const std::optional<VerifiedMetadataRestart>& verified_restart) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    startup_timing::LoadScope timing;
#endif
    auto& state = *impl_;
    if (state.operation_active) throw CoinViewError("cannot load chainstate while an operation is active");
    if (state.failed) throw CoinViewError("chainstate is unavailable; reopen the node");
    if (state.loaded || chain.arrival_count() != 0 || chain.tip() != state.genesis)
        throw Error("chainstate load requires a new chain");
    if (codec::parameters(chain.params()) != codec::parameters(state.params))
        throw Error("chain consensus parameters differ from the persistent store");
    if (state.marker_present) {
        const auto frozen_size = decode_size(std::span(state.marker_bytes).subspan(MARKER_PREFIX_BYTES));
        if (legacy.size() != frozen_size)
            throw Error("legacy journal changed after migration; an older binary cannot share this data directory");
    }
    std::optional<Chain> restored;
    bool restored_cache = false;
    StartupStorageReport report;
    const auto version = scalar(state.database, "PRAGMA user_version");
    const auto ready = state.metadata("ready", 1);
    state.durable_metadata = metadata_version(version);
    state.separate_bodies = detached_body_version(version);
    state.supports_undo_omissions = undo_omission_version(version);
    state.supports_branch_omissions = version == BRANCH_OMISSION_VERSION;
    const bool allow_anchored_omissions = body_policy == OmittedBodyPolicy::allow_anchored;
    if (allow_anchored_omissions && (!anchor || !state.separate_bodies))
        throw Error("allowing omitted bodies requires schema v5 or later and a local restart anchor");
    if (repair && (!state.durable_metadata || ready != Bytes{1} || !state.marker_present))
        throw Error("body repair requires an existing schema v4 or later chainstate");
    if (mode == ChainstateMode::block_metadata && (!branch_version(version) || ready != Bytes{1} || !state.marker_present))
        throw Error("block metadata requires an existing activated branch-state database");
    if (mode == ChainstateMode::separate_bodies && (!state.durable_metadata || ready != Bytes{1} || !state.marker_present))
        throw Error("separate block bodies require an existing v4 or later chainstate");
    if (mode == ChainstateMode::undo_omissions && (!state.separate_bodies || ready != Bytes{1} || !state.marker_present))
        throw Error("undo omission support requires an existing v5 or later chainstate");
    const bool indexed_metadata = mode == ChainstateMode::indexed_metadata;
    std::optional<detail::RestartCacheDescriptor> descriptor;
    if (verified_restart) {
        if (!indexed_metadata || !disk_selected || anchor || repair || allow_anchored_omissions ||
            version != 3 || ready != Bytes{1} || !state.marker_present)
            throw Error("verified metadata restart requires an unanchored disk-selected indexed v3 store");
        descriptor = detail::verify_restart_cache_descriptor(verified_restart->descriptor,
                                                              verified_restart->retained_digest);
        const auto& binding = descriptor->metadata;
        if (binding.network != state.params.network || binding.genesis != state.genesis ||
            binding.parameters != tagged_hash("CupidCoin/chainstate-parameters/v1", codec::parameters(state.params)))
            throw Error("verified metadata restart descriptor belongs to another network or parameter set");
    }
    if (indexed_metadata && (!branch_version(version) || ready != Bytes{1} || !state.marker_present))
        throw Error("indexed metadata requires an existing activated branch-state database");
    if (anchor && ((mode != ChainstateMode::normal && !indexed_metadata) || !branch_version(version) ||
                   ready != Bytes{1} || !state.marker_present))
        throw Error("a local restart anchor requires an existing activated branch-state database");
    if (disk_selected && ((mode != ChainstateMode::normal && !indexed_metadata) || !branch_version(version) ||
                          ready != Bytes{1} || !state.marker_present))
        throw Error("disk-selected state requires an existing activated branch-state database");
    if (ready == Bytes{1} && legacy.size() != decode_size(state.metadata("legacy_size", 8)))
        throw Error("legacy journal changed after migration; an older binary cannot share this data directory");
    if (ready == Bytes{0}) {
        state.check_integrity();
        state.require_empty_import();
        restored.emplace(chain.params());
        TransactionScope transaction(state.database);
        legacy.replay([&](const Block& block) {
            restored->add_persistent(block, std::max(unix_time(), block.header.timestamp),
                [&](const ChainUpdate& change) { state.update(*restored, change); });
            ++state.replayed;
        });
        state.metadata("legacy_size", encode_size(legacy.size()));
        state.metadata("ready", Bytes{1});
        if (scalar(state.database, "PRAGMA user_version") == 1) state.install_owner_index();
        state.check_owner_index();
        restored->adopt_persistent_undo(state.undo_source);
        transaction.commit();
    } else if (ready != Bytes{1}) {
        throw Error("chainstate import marker is invalid");
    } else if (mode == ChainstateMode::reindex) {
        WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
        transaction.begin_apply();
        if (repair) repair(state);
        transaction.require_phase(WritePhase::applying);
        Chain rebuilt(chain.params());
        state.entries(false, [&](CachedBlock entry) {
            rebuilt.add(entry.block, std::max(unix_time(), entry.block.header.timestamp));
            ++state.replayed;
        });
        auto verified = state.rebuild(rebuilt, branch_version(version));
        if (!repair) rebuilt.adopt_persistent_undo(state.undo_source);
        transaction.begin_selected();
        transaction.commit();
        if (repair) return;
        if (verified) {
            state.roots = std::move(verified);
            state.persistent = true;
        }
        restored.emplace(std::move(rebuilt));
    } else {
        const auto restore = [&](const Hash& tip) {
            state.check_integrity();
            std::unique_ptr<detail::RootAuthority> verified;
            SqliteBranchNodes nodes(state.database, false);
            Chain::CachedRecordVerifier verify;
            Chain::AnchoredIndexSource prefix;
            std::function<Ledger(const Hash&)> selected;
            std::optional<detail::MetadataRestartSource> imported;
            std::optional<RestartCommitment> imported_commitment;
            std::optional<detail::RestartRootMapCommitment> imported_roots;
            if (branch_version(version)) {
                state.check_branch_tables();
                state.check_branch_omissions(anchor, tip);
                {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
                    startup_timing::PhaseScope build(startup_timing::Phase::root_authority_build);
#endif
                    verified = std::make_unique<detail::RootAuthority>();
                }
                verified->begin();
                verify = [&](const Hash& id, const CachedBlock& record,
                             const std::vector<BlockHeader>& headers) {
                    state.replay_root(*verified, nodes, id, record.block, headers, record.delta, false);
                };
                if (anchor) {
                    prefix = [&](const auto& consume) {
                        state.anchored_entries(*anchor, body_policy, [&](const AnchoredIndexRecord& record, const Hash& root) {
                            consume(record);
                            verified->insert(record.id, root);
                        });
                    };
                    report.anchored_blocks = anchor->blocks;
                }
                selected = [&](const Hash& selected_tip) {
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
                    startup_timing::PhaseScope selected_timing(startup_timing::Phase::selected_state);
#endif
                    const auto root = state.require_root(*verified, selected_tip);
                    if (!disk_selected) return detail::read_branch_ledger(nodes, root);
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
                    startup_timing::PhaseScope owner_timing(startup_timing::Phase::owner_build);
#endif
                    state.owner_index = std::make_unique<detail::OwnerCoinIndex>();
                    SelectedStateCounts counts;
                    state.owner_index->build(selected_tip, root, [&](const auto& consume) {
                        counts = state.check_streamed_ledger(nodes, root, consume);
                        return counts.coins;
                    });
                    report.selected_coins = counts.coins;
                    report.selected_transaction_ids = counts.transaction_ids;
                    return Ledger{};
                };
                if (descriptor) {
                    const auto& binding = descriptor->metadata;
                    if (scalar(state.database, "PRAGMA user_version") != 3 ||
                        state.metadata("ready", 1) != Bytes{1} || tip != binding.tip ||
                        scalar(state.database, "SELECT count(*) FROM blocks") !=
                            static_cast<sqlite3_int64>(binding.arrivals))
                        throw Error("verified metadata restart requires the exact primary generation");
                    imported_commitment.emplace(state.params);
                    imported_roots.emplace(binding.genesis);
                    imported.emplace();
                    imported->snapshot = {binding.entries, binding.arrival_root, binding.active,
                        static_cast<std::size_t>(binding.arrivals), binding.height};
                    imported->import = [&](detail::ChainMetadataIndex& index) {
                        const detail::MetadataShadowLimits limits{verified_restart->max_nodes,
                                                                  verified_restart->max_file_bytes};
                        index.import_private(imported->snapshot, state.genesis, [&](const auto& consume) {
                            const auto header = detail::read_metadata_shadow(verified_restart->artifact,
                                descriptor->metadata, limits, consume);
                            report.metadata_nodes_imported = header.nodes;
                            return header.nodes;
                        });
                    };
                    imported->require_verified_parent = [&](const Hash& parent) {
                        // No imported entry supplies authority for a parent
                        // whose body and root have not already been replayed.
                        (void)state.require_root(*verified, parent);
                    };
                    imported->observe_verified_record = [&](const AnchoredIndexRecord& record) {
                        const auto root = verified->require(record.id);
                        imported_commitment->add(record, root);
                        imported_roots->add(record.id, root);
                    };
                    imported->finish_verified = [&](const Hash& selected_tip, std::uint64_t height, const Work& work) {
                        const auto& expected = descriptor->metadata;
                        const auto anchor = imported_commitment->finish();
                        const auto root = state.require_root(*verified, selected_tip);
                        if (anchor.blocks != expected.arrivals || anchor.digest != expected.anchor ||
                            imported_roots->finish(expected.arrivals) != descriptor->root_map ||
                            selected_tip != expected.tip || height != expected.height || work != expected.work ||
                            root != expected.selected_root || report.selected_coins != expected.coins ||
                            report.selected_transaction_ids != expected.transaction_ids ||
                            report.selected_coins != descriptor->owner_coins)
                            throw Error("verified metadata restart descriptor differs from independent replay");
                        const detail::PersistentBranchView view(nodes, root);
                        if (state.owner_index->verified_root(selected_tip, root,
                                static_cast<std::size_t>(report.selected_coins), view) != descriptor->owner_root)
                            throw Error("verified metadata restart owner root differs from independent replay");
                    };
                }
            }
            restored.emplace(chain.reconstruct_cached([&](const CachedBlockConsumer& consume) {
                state.entries(true, consume, &report, anchor ? anchor->blocks : 0);
            }, tip, state.undo_source, verify, prefix, selected, indexed_metadata,
               imported ? &*imported : nullptr));
            nodes.release_statements();
            if (disk_selected) {
                restored->disk_counts_ = {static_cast<std::size_t>(report.selected_coins),
                                          static_cast<std::size_t>(report.selected_transaction_ids)};
                restored->disk_selected_ = true;
            } else state.check_ledger(restored->ledger());
            if (branch_version(version)) {
                state.check_root_count(*verified);
                verified->commit();
                state.roots = std::move(verified);
                state.persistent = true;
            }
            report.tip = tip;
            report.selected_coins = restored->selected_counts().coins;
            report.selected_transaction_ids = restored->selected_counts().transaction_ids;
            restored_cache = true;
        };
        if (repair) {
            WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
            transaction.begin_apply();
            repair(state);
            transaction.begin_selected();
            // Validate the staged view of all accepted history before committing.
            restore(fixed<48>(state.metadata("tip", 48)));
            state.check_owner_index();
            transaction.commit();
            return;
        }
        if (version == 1) {
            TransactionScope upgrade(state.database);
            restore(fixed<48>(state.metadata("tip", 48)));
            state.install_owner_index();
            state.check_owner_index();
            upgrade.commit();
        } else {
            const auto tip = fixed<48>(state.metadata("tip", 48));
            state.read_snapshot(tip, [&](const ReadTransactionScope&) {
                restore(tip);
                state.check_owner_index();
            });
        }
    }
    // A separate transaction is intentional: first finish legacy/owner-index
    // migration, then atomically activate the new derived representation.
    // The activation transaction checks the snapshot again before writing.
    if (mode == ChainstateMode::persistent_branches && !state.persistent)
        state.activate_branches(restored ? *restored : chain);
    if (mode == ChainstateMode::block_metadata && !state.durable_metadata)
        state.activate_block_metadata(*restored);
    if (mode == ChainstateMode::separate_bodies && !state.separate_bodies)
        state.activate_separate_bodies(*restored);
    if (mode == ChainstateMode::undo_omissions && !state.supports_undo_omissions)
        state.activate_undo_omissions(*restored);
    // Publish this before accepting new blocks. Once the frozen legacy source
    // is no longer current, a missing database must never trigger silent replay
    // of that older source. An interrupted first import still has its journal.
    if (!state.marker_present) {
        const auto frozen_size = state.metadata("legacy_size", 8);
        state.marker_bytes.insert(state.marker_bytes.end(), frozen_size.begin(), frozen_size.end());
        write_file_new(state.marker, state.marker_bytes);
        state.marker_present = true;
    }
    if (restored) {
        chain = std::move(*restored);
        state.metadata_index = chain.metadata_index_;
        if (restored_cache) {
            state.cached = true;
            if (state.persistent) report.branch_roots_verified = report.block_records;
            state.startup_report = report;
        }
    }
    state.loaded = true;
    state.allow_anchored_omissions = allow_anchored_omissions;
    if (state.supports_undo_omissions && anchor) state.undo_omission_prefix = anchor->blocks;
    state.metadata_shadow_eligible = restored_cache && state.persistent && indexed_metadata && !anchor;
#if defined(CUPID_STARTUP_TIMING) && CUPID_STARTUP_TIMING
    timing.success();
#endif
}

ChainChange Chainstate::accept_block(Chain& chain, const Block& block, std::uint64_t now,
                                    const std::function<void(const ChainUpdate&)>& prepare_policy) {
    auto& state = *impl_;
    if (state.operation_active)
        throw CoinViewError("cannot accept a block while a chainstate operation is active");
    require_usable();
    if (codec::parameters(chain.params()) != codec::parameters(state.params))
        throw Error("chain consensus parameters differ from the persistent store");
    if (chain.undo_source_.lock() != state.undo_source)
        throw CoinViewError("chain does not belong to this persistent undo store");

    const auto id = block_id(block.header);
    if (chain.contains(id)) {
        const auto unchanged = chain.add(block, now);
        if (state.durable_metadata && id != state.genesis)
            (void)state.read_block(id, chain.entry(id).body_hash);
        return unchanged;
    }
    if (!chain.contains(block.header.previous)) throw Error("unknown parent block");

    const auto expected_tip = chain.tip();
    const bool direct = block.header.previous == expected_tip;
    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    detail::ReorgWorkspace* reorg = nullptr;
    try {
        state.require_tip(expected_tip);
        const auto before = sqlite3_total_changes64(state.database);
        Impl::PreparedRoots prepared_roots;
        std::optional<LedgerCoinView> resident_parent;
        std::optional<SqliteBranchNodes> old_selected_nodes;
        std::optional<detail::PersistentBranchView> old_selected;
        Hash old_selected_root{};
        if (chain.disk_selected()) {
            // The old tree stays immutable across the write phases. Release
            // its statements before SQL mutation, then use the same root to
            // check the prospective selected view independently.
            old_selected_nodes.emplace(state.database, false);
            old_selected_root = state.require_root(expected_tip);
            old_selected.emplace(*old_selected_nodes, old_selected_root);
        } else resident_parent.emplace(chain.ledger());
        const WriteViewScope parent_scope(transaction, WritePhase::parent);
        const SqliteCoinView stored_parent(state.database, parent_scope);
        const CoinView& independent_parent = old_selected ? static_cast<const CoinView&>(*old_selected)
                                                          : static_cast<const CoinView&>(*resident_parent);
        const MirroredCoinView parent(stored_parent, independent_parent, state.failed);
        std::optional<SqliteBranchNodes> parent_nodes;
        std::optional<detail::PersistentBranchView> authenticated_parent;
        Hash parent_root{};
        if (state.persistent) {
            parent_root = state.materialized_root(block.header.previous);
            parent_nodes.emplace(state.database, false, &parent_scope);
            authenticated_parent.emplace(*parent_nodes, parent_root);
        }
        const auto change = chain.add_from_selected(block, now, expected_tip, parent,
            [&](const ChainUpdate& update) {
                transaction.require_phase(WritePhase::parent);
                if (update.previous_tip != expected_tip ||
                    (direct && (!update.tip_changed || !update.disconnect.empty() || !update.connect.empty()))) {
                    state.failed = true;
                    throw CoinViewError("persistent chain update is inconsistent; reopen the node");
                }
                if (direct && !chain.disk_selected()) check_mirror_delta(chain.ledger(), update.entry.resident_delta(), state.failed);
                if (direct && chain.disk_selected()) {
                    const auto& delta = update.entry.resident_delta();
                    for (const auto& [point, coin] : delta.spent)
                        if (parent.coin(point) != std::optional<Coin>(coin)) mirror_disagreement(state.failed);
                    for (const auto& [point, coin] : delta.created) {
                        (void)coin;
                        if (!delta.spent.contains(point) && parent.coin(point)) mirror_disagreement(state.failed);
                    }
                    for (const auto& id : delta.transaction_ids)
                        if (parent.contains_transaction(id)) mirror_disagreement(state.failed);
                }
                if (reorg) detail::check_reorg_keys(chain, update, block, parent);
                // Parent statements belong to the validation phase only. Close
                // them before changing selected rows or acknowledging COMMIT.
                if (reorg) reorg->unbind();
                stored_parent.release_statements();
                if (parent_nodes) parent_nodes->release_statements();
                if (old_selected_nodes) old_selected_nodes->release_statements();
                if (state.persistent) state.require_changes(before, 0);
                transaction.begin_apply();
                std::size_t expected_writes = 0;
                if (state.persistent) {
                    const WriteViewScope applying_scope(transaction, WritePhase::applying);
                    SqliteBranchNodes nodes(state.database, true, &applying_scope);
                    const auto root = detail::apply_branch_delta(nodes, parent_root, update.entry.resident_delta());
                    if (reorg && root != reorg->root()) mirror_disagreement(state.failed);
                    prepared_roots.emplace(update.id, root);
                    expected_writes = nodes.inserted();
                    const auto rows = state.update_writes(chain, update);
                    if (rows >= std::numeric_limits<std::size_t>::max() - expected_writes)
                        throw Error("branch publication row count overflow");
                    expected_writes += rows + 1; // root row
                }
                state.update(chain, update);
                if (state.persistent) state.insert_root(update.id, prepared_roots.at(update.id));
                transaction.begin_selected();
                const auto& selected_tip = update.tip_changed ? update.id : expected_tip;
                state.require_tip(selected_tip);
                {
                    const WriteViewScope selected_scope(transaction, WritePhase::selected);
                    const SqliteCoinView stored_selected(state.database, selected_scope);
                    const MirroredCoinView selected(stored_selected, update.selected_view, state.failed);
                    std::optional<SqliteBranchNodes> selected_nodes;
                    std::optional<detail::PersistentBranchView> selected_tree;
                    std::optional<MirroredCoinView> authenticated_selected;
                    const CoinView* policy_view = &selected;
                    if (state.persistent) {
                        // Check both the new row and the selected root even on
                        // losing imports. Policy reads still independently
                        // compare the materialized SQL and resident views.
                        (void)state.require_root(prepared_roots, update.id);
                        const auto root = update.tip_changed ? state.require_root(prepared_roots, selected_tip)
                                                             : state.require_root(selected_tip);
                        selected_nodes.emplace(state.database, false, &selected_scope);
                        selected_tree.emplace(*selected_nodes, root);
                        authenticated_selected.emplace(selected, *selected_tree, state.failed);
                        policy_view = &*authenticated_selected;
                    }
                    const detail::ScopedReorgBinding reorg_binding(reorg,
                        selected_nodes ? &*selected_nodes : nullptr);
                    if (chain.disk_selected() && update.tip_changed) {
                        // Include transient candidate outputs as well as each
                        // retained delta's keys in this three-way comparison.
                        detail::check_reorg_keys(chain, update, block, *policy_view);
                    }
                    if (prepare_policy) {
                        prepare_policy(ChainUpdate{update.id, update.entry, update.body,
                            update.previous_tip, update.tip_changed, update.disconnect,
                            update.connect, *policy_view, update.selected_height});
                    }
                }
                if (old_selected_nodes) old_selected_nodes->release_statements();
                transaction.require_phase(WritePhase::selected);
                state.require_tip(selected_tip);
                if (state.persistent) {
                    (void)state.require_root(prepared_roots, update.id);
                    state.require_changes(before, expected_writes);
                }
                if (chain.disk_selected() && update.tip_changed)
                    state.owner_index->prepare(expected_tip, state.require_root(expected_tip),
                        selected_tip, state.require_root(prepared_roots, selected_tip), [&](const auto& apply) {
                            for (std::uint64_t i = 0; i < update.disconnect.size(); ++i)
                                apply(*chain.delta(update.disconnect.at(i)), true);
                            for (std::uint64_t i = 0; i < update.connect.size(); ++i)
                                apply(*chain.delta(update.connect.at(i)), false);
                            apply(update.entry.resident_delta(), false);
                        });
                if (state.persistent) state.publish_roots(prepared_roots);
                transaction.commit();
                if (chain.disk_selected() && update.tip_changed) state.owner_index->publish();
            }, authenticated_parent ? &*authenticated_parent : nullptr, &state.failed,
            old_selected ? &*old_selected : nullptr, authenticated_parent ? &parent_root : nullptr,
            [&]() -> detail::ReorgState& {
                transaction.require_phase(WritePhase::parent);
                if (!chain.disk_selected() || !chain.indexed_metadata() || !parent_nodes)
                    throw CoinViewError("reorganization workspace requires authenticated indexed state");
                if (!state.reorg_workspace)
                    state.reorg_workspace = std::make_unique<detail::ReorgWorkspace>(state.failed);
                reorg = state.reorg_workspace.get();
                reorg->begin(*parent_nodes, old_selected_root, chain.selected_counts());
                return *reorg;
            }, [&](const BlockPath& disconnect, const BlockPath& connect) {
                transaction.require_phase(WritePhase::parent);
                return state.fork_body_omissions(chain, disconnect, connect, static_cast<bool>(prepare_policy));
            });
        // A defensive known-block return cannot leave an outer transaction open.
        if (!transaction.committed() && !transaction.close())
            throw CoinViewError("chainstate write transaction cleanup failed; reopen the node");
        return change;
    } catch (...) {
        // No supported publication operation can throw after acknowledgement.
        // If that invariant is ever broken, the durable state still wins on reopen.
        if (transaction.committed()) state.failed = true;
        else if (reorg) reorg->abort();
        transaction.close();
        throw;
    }
}

std::size_t Chainstate::accept_losing_batch(Chain& chain, std::span<const Block> blocks,
                                          std::uint64_t now) {
    auto& state = *impl_;
    if (state.operation_active)
        throw CoinViewError("cannot accept a batch while a chainstate operation is active");
    require_usable();
    if (codec::parameters(chain.params()) != codec::parameters(state.params))
        throw Error("chain consensus parameters differ from the persistent store");
    if (chain.undo_source_.lock() != state.undo_source)
        throw CoinViewError("chain does not belong to this persistent undo store");
    if (blocks.size() < 2 || blocks.size() > MAX_STAGED_FORK_BLOCKS) return 0;

    const auto expected_tip = chain.tip();
    const auto first_parent = blocks.front().header.previous;
    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    try {
        state.require_tip(expected_tip);
        const auto changes_before = sqlite3_total_changes64(state.database);
        Impl::PreparedRoots prepared_roots;
        const auto require_changes = [&](std::size_t inserted) { state.require_changes(changes_before, inserted); };
        std::optional<LedgerCoinView> resident_parent;
        std::optional<SqliteBranchNodes> disk_parent_nodes;
        std::optional<detail::PersistentBranchView> disk_parent;
        if (chain.disk_selected()) {
            disk_parent_nodes.emplace(state.database, false);
            disk_parent.emplace(*disk_parent_nodes, state.require_root(expected_tip));
        } else resident_parent.emplace(chain.ledger());
        const WriteViewScope parent_scope(transaction, WritePhase::parent);
        const SqliteCoinView stored_parent(state.database, parent_scope);
        const MirroredCoinView parent(stored_parent, disk_parent ? static_cast<const CoinView&>(*disk_parent)
                                                                : static_cast<const CoinView&>(*resident_parent), state.failed);
        std::optional<SqliteBranchNodes> parent_nodes;
        std::optional<detail::PersistentBranchView> authenticated_parent;
        Hash first_root{}, selected_root{};
        if (state.persistent && first_parent != expected_tip && chain.contains(first_parent)) {
            first_root = state.materialized_root(first_parent);
            selected_root = state.require_root(expected_tip);
            parent_nodes.emplace(state.database, false, &parent_scope);
            authenticated_parent.emplace(*parent_nodes, first_root);
        }
        const auto count = chain.add_losing_batch_from_selected(blocks, now, expected_tip, parent,
            [&](const Chain::StagedForkEntries& entries, std::span<const Chain::StagedForkBody> bodies,
                const detail::BranchState& overlay) {
                transaction.require_phase(WritePhase::parent);
                state.require_tip(expected_tip);
                require_changes(0);
                stored_parent.release_statements();
                if (parent_nodes) parent_nodes->release_statements();
                if (disk_parent_nodes) disk_parent_nodes->release_statements();
                transaction.begin_apply();
                auto arrival = chain.arrival_count();
                std::size_t expected_writes = bodies.size();
                {
                    const WriteViewScope applying_scope(transaction, WritePhase::applying);
                    SqliteBranchNodes nodes(state.database, true, &applying_scope);
                    for (const auto& record : bodies) {
                        const auto& entry = entries.at(record.id);
                        state.insert_entry(record.id, entry, record.body, ++arrival);
                        if (state.persistent) {
                            const auto parent_root = prepared_roots.contains(entry.header.previous)
                                ? state.require_root(prepared_roots, entry.header.previous)
                                : state.require_root(entry.header.previous);
                            const auto root = detail::apply_branch_delta(nodes, parent_root, entry.resident_delta());
                            prepared_roots.emplace(record.id, root);
                            state.insert_root(record.id, root);
                        }
                    }
                    if (state.persistent) {
                        const auto rows = (state.entry_writes() + 1) * bodies.size(); // Include the branch root.
                        if (nodes.inserted() > std::numeric_limits<std::size_t>::max() - rows)
                            throw Error("staged branch publication row count overflow");
                        expected_writes = rows + nodes.inserted();
                    }
                }
                transaction.begin_selected();
                state.require_tip(expected_tip);
                {
                    const WriteViewScope selected_scope(transaction, WritePhase::selected);
                    if (state.persistent) {
                        // The original parent mapping remains independently
                        // verified even after all candidate roots are written.
                        if (state.require_root(first_parent) != first_root ||
                            state.require_root(expected_tip) != selected_root)
                            mirror_disagreement(state.failed);
                        const SqliteBranchNodes nodes(state.database, false, &selected_scope);
                        const detail::PersistentBranchView original(nodes, first_root);
                        const detail::PersistentBranchView selected(nodes, selected_root);
                        (void)original.empty();
                        (void)selected.empty();
                        if (!overlay.matches_base(original)) mirror_disagreement(state.failed);
                        for (const auto& [id, root] : prepared_roots) {
                            (void)state.require_root(prepared_roots, id);
                            const detail::PersistentBranchView staged(nodes, root);
                            (void)staged.empty();
                        }
                    } else {
                        const SqliteCoinView stored_selected(state.database, selected_scope);
                        const MirroredCoinView selected(stored_selected, *resident_parent, state.failed);
                        if (!overlay.matches_base(selected)) mirror_disagreement(state.failed);
                    }
                }
                // Counts detect unexpected SQL mutations on the owning connection.
                // The independent key rereads above, not counters, check the base.
                transaction.require_phase(WritePhase::selected);
                state.require_tip(expected_tip);
                require_changes(expected_writes);
                if (state.persistent) state.publish_roots(prepared_roots);
                transaction.commit();
            }, authenticated_parent ? &*authenticated_parent : nullptr);
        if (!transaction.committed()) {
            stored_parent.release_statements();
            if (parent_nodes) parent_nodes->release_statements();
            if (disk_parent_nodes) disk_parent_nodes->release_statements();
            require_changes(0);
            if (!transaction.close())
                throw CoinViewError("chainstate batch transaction cleanup failed; reopen the node");
        }
        return count;
    } catch (...) {
        if (transaction.committed()) state.failed = true;
        transaction.close();
        throw;
    }
}

template<class Consumer>
void Chainstate::Impl::read_snapshot(const std::optional<Hash>& expected_tip, Consumer&& consume) {
    ReadTransactionScope transaction(database, operation_active, failed);
    try {
        // BEGIN alone does not pin a deferred transaction. This first database
        // read fixes the snapshot. Selected-state queries also bind its tip.
        coin_view_read([&] {
            if (expected_tip) {
                if (fixed<48>(metadata("tip", 48)) != *expected_tip)
                    throw Error("persistent tip differs from the requested coin snapshot");
            } else if (metadata("ready", 1) != Bytes{1}) {
                throw Error("chainstate history import is incomplete");
            }
        });
        transaction.require_pinned();
        consume(transaction);
        const bool intact = transaction.pinned();
        if (!transaction.close()) throw CoinViewError("chainstate coin snapshot cleanup failed");
        if (!intact) throw CoinViewError("chainstate coin snapshot ended during the callback");
    } catch (...) {
        // Preserve caller exceptions, including bad_alloc. Cleanup records any
        // unresolved transaction so later APIs cannot reuse an uncertain store.
        transaction.close();
        throw;
    }
}

std::vector<OmittedBodyIdentity> Chainstate::omitted_bodies(const std::filesystem::path& directory,
                                                          const ConsensusParams& params, std::size_t max_bodies,
                                                          HistoryRecoveryMode mode) {
    check_history_directory(directory);
    BlockLog legacy(directory, block_id(genesis_block(params).header), params.network);
    Chainstate store(directory, params);
    auto& state = *store.impl_;
    const auto version = scalar(state.database, "PRAGMA user_version");
    if (!detached_body_version(version)) throw Error("peer body recovery requires schema v5 or later");
    state.durable_metadata = state.separate_bodies = true;
    state.supports_undo_omissions = undo_omission_version(version);
    state.supports_branch_omissions = version == BRANCH_OMISSION_VERSION;
    std::vector<OmittedBodyIdentity> result;
    const bool reindex = mode == HistoryRecoveryMode::reindex;
    const auto tip = reindex ? std::nullopt : std::optional<Hash>(fixed<48>(state.metadata("tip", 48)));
    state.read_snapshot(tip, [&](const ReadTransactionScope&) {
        if (legacy.size() != decode_size(state.metadata("legacy_size", 8)))
            throw Error("legacy journal changed after migration; reopen with the correct history");
        if (reindex) {
            // Only inventory the byte commitments here. The owning write
            // will replay the history and rebuild its damaged derived state.
            block_metadata::check_integrity(state.database);
            block_bodies::check_definition(state.database, true);
        } else {
            state.check_branch_tables();
            state.check_integrity();
        }
        block_metadata::check_count(state.database);
        block_bodies::check_coverage(state.database);
        Statement query(state.database, "SELECT b.arrival,b.id,b.body_hash,p.omitted FROM blocks b "
                                        "JOIN block_bodies p ON p.arrival=b.arrival "
                                        "WHERE p.body IS NULL ORDER BY b.arrival");
        while (query.row()) {
            if (result.size() == max_bodies)
                throw Error("omitted bodies exceed the recovery block allowance");
            const auto arrival = query.number(0);
            const OmittedBodyIdentity body{fixed<48>(query.bytes(1, 48)), fixed<48>(query.bytes(2, 48))};
            (void)block_bodies::check_presence(query, false, 3, arrival, body.id, body.body_hash);
            (void)block_metadata::omitted_header(state.database, arrival, body.id, body.body_hash);
            result.push_back(body);
        }
    });
    return result;
}

void Chainstate::with_coin_view(const Hash& expected_tip,
                               const std::function<void(const CoinView&)>& consume) const {
    coin_view_read([&] { require_usable(); });
    impl_->read_snapshot(expected_tip, [&](const ReadTransactionScope& scope) {
        const SqliteCoinView view(impl_->database, scope);
        if (impl_->persistent) {
            const auto root = impl_->require_root(expected_tip);
            const SqliteBranchNodes nodes(impl_->database, false, &scope);
            const detail::PersistentBranchView tree(nodes, root);
            const MirroredCoinView checked(view, tree, impl_->failed);
            consume(checked);
        } else consume(view);
    });
}

void Chainstate::with_coin_view(const Chain& selected,
                               const std::function<void(const CoinView&)>& consume) const {
    if (selected.disk_selected()) {
        with_coin_view(selected.tip(), consume);
        return;
    }
    const LedgerCoinView resident(selected.ledger());
    with_coin_view(selected.tip(), [&](const CoinView& stored) {
        const MirroredCoinView checked(stored, resident, impl_->failed);
        consume(checked);
    });
}

SelectedStateCounts Chainstate::visit_selected_state(const Chain& selected,
    const std::function<void(const OutPoint&, const Coin&)>& coins,
    const std::function<void(const Hash&)>& history) const {
    require_usable();
    if (!impl_->persistent) throw Error("streamed selected state requires activated branch roots");
    SelectedStateCounts counts;
    impl_->read_snapshot(selected.tip(), [&](const ReadTransactionScope& scope) {
        const SqliteBranchNodes nodes(impl_->database, false, &scope);
        counts = impl_->check_streamed_ledger(nodes, impl_->require_root(selected.tip()), coins, history);
        if (counts != selected.selected_counts()) mirror_disagreement(impl_->failed);
    });
    return counts;
}

void Chainstate::for_owner_coins(const Chain& selected, const Hash& owner,
                                const std::function<void(const OutPoint&, const Coin&)>& consume,
                                const std::function<void()>& charge) const {
    visit_owner_coins_while(selected, owner, [&](const OutPoint& point, const Coin& coin) {
        consume(point, coin);
        return true;
    }, charge);
}

void Chainstate::visit_owner_coins_while(const Chain& selected, const Hash& owner,
                                       const std::function<bool(const OutPoint&, const Coin&)>& visit,
                                       const std::function<void()>& charge) const {
    // The key ends in a four-byte little-endian output index. All valid
    // indexes fit in the first byte, so byte order agrees with OutPoint order.
    static_assert(MAX_OUTPUTS <= 256);
    coin_view_read([&] { require_usable(); });
    impl_->read_snapshot(selected.tip(), [&](const ReadTransactionScope& scope) {
        auto query = coin_view_read([&] {
            return Statement(impl_->database, "SELECT outpoint,value,checksum FROM coins INDEXED BY coins_by_owner "
                                              "WHERE substr(value,11,48)=?1 ORDER BY outpoint");
        });
        coin_view_read([&] { query.bytes(1, owner); });
        if (selected.disk_selected()) {
            // The independently built owner root proves range completeness;
            // SQL rows are still compared one by one, including the final gap.
            const auto root = impl_->require_root(selected.tip());
            const bool complete = impl_->owner_index->visit(selected.tip(), root, selected.selected_counts().coins,
                owner, [&](const OutPoint& point, const Coin& value) {
                scope.require_pinned();
                if (!coin_view_read([&] { return query.row(); })) mirror_disagreement(impl_->failed);
                const auto row = coin_view_read([&] { return checked_coin_row(query); });
                if (row.first != point || row.second != value) mirror_disagreement(impl_->failed);
                const bool more = visit(point, value);
                scope.require_pinned();
                return more;
            }, charge);
            if (complete && coin_view_read([&] { return query.row(); })) mirror_disagreement(impl_->failed);
            return;
        }
        while (coin_view_read([&] { return query.row(); })) {
            if (charge) charge();
            scope.require_pinned();
            const auto [point, value] = coin_view_read([&] { return checked_coin_row(query); });
            const auto& coins = selected.ledger().coins;
            const auto found = coins.find(point);
            if (value.output.owner != owner || found == coins.end() || found->second != value)
                mirror_disagreement(impl_->failed);
            const bool more = visit(point, value);
            scope.require_pinned();
            if (!more) break;
        }
    });
}

Block Chainstate::read_block(const Hash& id, const Hash& expected_body_hash) const {
    require_usable();
    return impl_->read_block(id, expected_body_hash);
}

bool Chainstate::restore_omitted_body(const Chain& chain, const Block& block) {
    auto& state = *impl_;
    require_usable();
    if (!state.allow_anchored_omissions || chain.undo_source_.lock() != state.undo_source)
        throw Error("live omission recovery requires this node's anchored detached body store");
    const auto id = block_id(block.header);
    if (id == state.genesis || !chain.contains(id))
        throw Error("live omission recovery requires an accepted non-genesis block");
    const auto& entry = chain.entry(id);
    const auto header = encode_header(block.header);
    const auto canonical = encode_block(block);
    if (header != encode_header(entry.header) || canonical.size() > MAX_BLOCK_BYTES ||
        block_body_checksum(canonical) != entry.body_hash)
        throw Error("candidate body differs from the authenticated block commitment");

    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    state.require_tip(chain.tip());
    transaction.begin_apply();
    const bool restored = state.replace_body(BodyRepair{id, entry.body_hash, canonical, header}, true);
    transaction.begin_selected();
    transaction.commit();
    return restored;
}

void Chainstate::restore_omitted_branch(const Chain& chain, const Hash& target, std::optional<Hash> replay_through) {
    auto& state = *impl_;
    require_usable();
    if (!state.supports_branch_omissions || chain.undo_source_.lock() != state.undo_source)
        throw Error("live branch recovery requires this node's anchored branch store");
    if (target == state.genesis || !chain.contains(target))
        throw Error("live branch recovery requires an accepted non-genesis block");

    auto ancestor = target;
    std::vector<Hash> lineage;
    state.read_snapshot(chain.tip(), [&](const ReadTransactionScope&) {
        while (state.branch_omitted(ancestor, state.require_root(ancestor))) {
            if (lineage.size() == MAX_BRANCH_REPLAY_BLOCKS)
                throw CoinViewError("omitted branch has no retained ancestor within the replay limit");
            lineage.push_back(ancestor);
            ancestor = chain.entry(ancestor).header.previous;
        }
        std::reverse(lineage.begin(), lineage.end());
        if (lineage.empty()) return;

        Statement body(state.database, "SELECT b.arrival,b.body_hash,p.body IS NOT NULL,p.omitted FROM blocks b "
                                       "LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.id=?1");
        const auto local_body_available = [&](const Hash& id) {
            const auto& checksum = chain.entry(id).body_hash;
            body.bytes(1, id);
            if (!body.row() || fixed<48>(body.bytes(1, 48)) != checksum)
                throw CoinViewError("branch recovery body record differs from the loaded chain index");
            const auto available = state.body_available(body, body.number(2) == 1, 3, body.number(0), id, checksum);
            body.reset();
            return available;
        };
        std::vector<Hash> missing;
        for (const auto& id : lineage)
            if (!local_body_available(id)) missing.push_back(id);
        if (!missing.empty()) {
            const auto first = missing.front();
            throw BlockBodyUnavailable(first, std::move(missing));
        }

        if (!replay_through || !chain.contains(*replay_through)) return;
        const auto target_height = chain.header(target).height;
        std::vector<Hash> following;
        auto id = *replay_through;
        while (id != target && following.size() < MAX_BRANCH_REPLAY_BLOCKS - 1) {
            const auto header = chain.header(id);
            if (header.height <= target_height) break;
            following.push_back(id);
            id = header.previous;
        }
        if (id != target) return;
        for (auto next = following.rbegin(); next != following.rend(); ++next) {
            if (lineage.size() == MAX_BRANCH_REPLAY_BLOCKS ||
                !state.branch_omitted(*next, state.require_root(*next)) || !local_body_available(*next)) break;
            lineage.push_back(*next);
        }
    });
    if (lineage.empty()) return;
    state.replay_branch(chain, ancestor, lineage, [&](const Hash& id, const Hash& checksum) {
        return state.read_block(id, checksum);
    });
}

std::size_t Chainstate::omit_block_bodies(const std::filesystem::path& directory, const ConsensusParams& params,
                                         const RestartAnchor& anchor, std::span<const Hash> blocks,
                                         const BodySource& read) {
    if (blocks.empty()) throw Error("body omission requires at least one block ID");
    return omit_archived_history(directory, params, anchor, blocks, std::nullopt, read).omitted_bodies;
}

HistoryPruneReport Chainstate::prune_history(const std::filesystem::path& directory, const ConsensusParams& params,
    const RestartAnchor& anchor, std::uint64_t keep_recent, const BodySource& read) {
    if (keep_recent == 0) throw Error("pruning must retain at least one recent block");
    return omit_archived_history(directory, params, anchor, {}, keep_recent, read);
}

HistoryPruneReport Chainstate::omit_archived_history(const std::filesystem::path& directory,
    const ConsensusParams& params, const RestartAnchor& anchor, std::span<const Hash> blocks,
    std::optional<std::uint64_t> keep_recent, const BodySource& read) {
    check_history_directory(directory);
    Chain chain(params);
    BlockLog legacy(directory, chain.genesis_id(), params.network);
    Chainstate store(directory, params);
    auto& state = *store.impl_;
    const auto version = scalar(state.database, "PRAGMA user_version");
    const bool prune = keep_recent.has_value();
    if (prune && !undo_omission_version(version)) throw Error("pruning bodies and undo requires schema v6 or later");
    if (!detached_body_version(version))
        throw Error("omitting bodies requires schema v5 or later");
    store.load(chain, legacy, prune ? ChainstateMode::indexed_metadata : ChainstateMode::normal,
               anchor, prune, OmittedBodyPolicy::allow_anchored);
    if (prune && anchor.blocks != chain.arrival_count())
        throw Error("pruning requires a restart anchor for the complete accepted history");
    if (prune) {
        execute(state.database, "PRAGMA temp_store=FILE; PRAGMA temp.cache_size=-8192");
        if (scalar(state.database, "PRAGMA temp_store") != 1 ||
            scalar(state.database, "PRAGMA temp.cache_size") != -8192)
            throw Error("cannot configure file-backed omission workspace");
    }

    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    state.require_tip(chain.tip());
    execute(state.database, "CREATE TEMP TABLE omission_targets(id BLOB PRIMARY KEY,"
                            " matched INTEGER NOT NULL DEFAULT 0) STRICT, WITHOUT ROWID");
    HistoryPruneReport report;
    const auto height = chain.tip_header().height;
    {
        Statement insert(state.database, "INSERT OR IGNORE INTO temp.omission_targets(id) VALUES(?1)");
        const auto schedule = [&](const Hash& id) {
            insert.bytes(1, id);
            insert.done();
            if (sqlite3_changes64(state.database) != 1) throw Error("duplicate body omission block: " + hex(id));
            insert.reset();
        };
        if (prune) {
            if (*keep_recent < height) {
                report.through_height = height - *keep_recent;
                chain.visit_arrivals([&](const Hash& id) {
                    if (chain.entry(id).header.height <= report.through_height) schedule(id);
                });
            }
        } else {
            for (const auto& id : blocks) {
                if (id == state.genesis || !chain.contains(id))
                    throw Error("body omission requires an accepted non-genesis block");
                schedule(id);
            }
        }
    }
    transaction.begin_apply();
    const auto before = sqlite3_total_changes64(state.database);
    std::size_t matched = 0;
    {
        Statement target(state.database, "SELECT matched FROM temp.omission_targets WHERE id=?1");
        Statement mark(state.database, "UPDATE temp.omission_targets SET matched=1 WHERE id=?1");
        Statement lookup(state.database, "SELECT b.arrival,b.body_hash,p.body IS NOT NULL,p.omitted,p.body IS ?2 "
                                         "FROM blocks b LEFT JOIN block_bodies p ON p.arrival=b.arrival WHERE b.id=?1");
        Statement update(state.database, "UPDATE block_bodies SET body=NULL,omitted=?1 WHERE arrival=?2");
        Statement undo_lookup(state.database, "SELECT arrival,work,state_hash,undo FROM blocks WHERE id=?1");
        Statement undo_update(state.database, "UPDATE blocks SET undo=?1 WHERE id=?2");
        read([&](const Block& block, const Hash& checksum) {
            const auto id = block_id(block.header);
            transaction.require_phase(WritePhase::applying);
            target.bytes(1, id);
            if (!target.row()) {
                target.reset();
                return;
            }
            if (target.number(0) != 0) throw Error("archive repeats a requested block: " + hex(id));
            target.reset();
            const auto entry = chain.entry(id);
            const auto header = encode_header(block.header);
            const auto canonical = encode_block(block);
            if (entry.body_hash != checksum || encode_header(entry.header) != header ||
                canonical.size() > MAX_BLOCK_BYTES || block_body_checksum(canonical) != checksum)
                throw Error("archive body differs from the loaded chain index: " + hex(id));
            lookup.bytes(1, id);
            lookup.bytes(2, canonical);
            if (!lookup.row()) throw CoinViewError("accepted body record is missing");
            const auto arrival = lookup.number(0);
            if (arrival <= 0 || static_cast<std::uint64_t>(arrival) > anchor.blocks)
                throw Error("body omission is outside the restart anchor: " + hex(id));
            if (chain.arrival_id(static_cast<std::size_t>(arrival - 1)) != id ||
                fixed<48>(lookup.bytes(1, 48)) != checksum)
                throw CoinViewError("stored body record differs from the loaded chain index");
            const bool retained = block_bodies::check_presence(lookup, lookup.number(2) == 1, 3, arrival, id, checksum);
            if (retained && lookup.number(4) != 1)
                throw Error("retained body differs from the exact archive bytes: " + hex(id));
            if (lookup.row()) throw CoinViewError("accepted body record is duplicated");
            lookup.reset();
            block_metadata::check_record(state.database, arrival, id, header, checksum);
            if (prune && state.omit_undo_record(chain, id, undo_lookup, undo_update, &block))
                ++report.omitted_undo;
            if (retained) {
                update.bytes(1, block_bodies::omission_checksum(arrival, id, checksum));
                update.number(2, arrival);
                update.done();
                update.reset();
                ++report.omitted_bodies;
            }
            mark.bytes(1, id);
            mark.done();
            mark.reset();
            ++matched;
        });
        Statement missing(state.database, "SELECT id FROM temp.omission_targets WHERE matched=0 LIMIT 1");
        if (missing.row()) throw Error("archive lacks a requested block: " + hex(fixed<48>(missing.bytes(0, 48))));
    }
    const auto omitted = report.omitted_bodies + report.omitted_undo;
    state.require_changes(before, matched + omitted);
    if (omitted == 0) {
        if (!transaction.close()) throw CoinViewError("omission transaction cleanup failed");
        return report;
    }
    transaction.begin_selected();
    transaction.commit();
    return report;
}

std::size_t Chainstate::omit_undo(const std::filesystem::path& directory, const ConsensusParams& params,
                                 const RestartAnchor& anchor, std::span<const Hash> blocks) {
    if (blocks.empty()) throw Error("undo omission requires at least one block ID");
    check_history_directory(directory);
    Chain chain(params);
    BlockLog legacy(directory, chain.genesis_id(), params.network);
    Chainstate store(directory, params);
    auto& state = *store.impl_;
    if (!undo_omission_version(scalar(state.database, "PRAGMA user_version")))
        throw Error("omitting undo requires schema v6 or later");
    store.load(chain, legacy, ChainstateMode::normal, anchor);

    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    state.require_tip(chain.tip());
    transaction.begin_apply();
    const auto before = sqlite3_total_changes64(state.database);
    std::size_t omitted = 0;
    {
        Statement lookup(state.database, "SELECT arrival,work,state_hash,undo FROM blocks WHERE id=?1");
        Statement update(state.database, "UPDATE blocks SET undo=?1 WHERE id=?2");
        for (const auto& id : blocks) {
            transaction.require_phase(WritePhase::applying);
            if (state.omit_undo_record(chain, id, lookup, update)) ++omitted;
        }
    }
    state.require_changes(before, omitted);
    if (omitted == 0) {
        if (!transaction.close()) throw CoinViewError("undo omission transaction cleanup failed");
        return 0;
    }
    transaction.begin_selected();
    transaction.commit();
    return omitted;
}

BranchRestoreReport Chainstate::restore_branch_nodes(const std::filesystem::path& directory,
    const ConsensusParams& params, const RestartAnchor& anchor, const Hash& ancestor,
    const Hash& target, const BodySource& read) {
    return restore_branch_nodes(directory, params, anchor, ancestor, target,
        [&](std::span<const BlockBodyIdentity>, const BodyConsumer& consume) { read(consume); });
}

BranchRestoreReport Chainstate::restore_branch_nodes(const std::filesystem::path& directory,
    const ConsensusParams& params, const RestartAnchor& anchor, const Hash& ancestor,
    const Hash& target, const BranchBodySource& read) {
    check_history_directory(directory);
    Chain chain(params);
    BlockLog legacy(directory, chain.genesis_id(), params.network);
    Chainstate store(directory, params);
    auto& state = *store.impl_;
    const auto version = scalar(state.database, "PRAGMA user_version");
    const auto policy = detached_body_version(version)
        ? OmittedBodyPolicy::allow_anchored : OmittedBodyPolicy::require_all;
    store.load(chain, legacy, ChainstateMode::indexed_metadata, anchor, true, policy);
    if (anchor.blocks != chain.arrival_count())
        throw Error("branch recovery requires a restart anchor for the complete accepted history");
    if (!chain.contains(ancestor) || !chain.contains(target) || ancestor == target)
        throw Error("branch recovery requires distinct accepted ancestor and target IDs");

    const auto base_height = chain.entry(ancestor).header.height;
    std::vector<Hash> lineage;
    for (auto id = target; id != ancestor;) {
        const auto header = chain.entry(id).header;
        if (header.height <= base_height)
            throw Error("branch recovery ancestor is not on the target's lineage");
        if (lineage.size() == MAX_BRANCH_REPLAY_BLOCKS)
            throw Error("branch recovery exceeds the 256-block replay limit");
        lineage.push_back(id);
        id = header.previous;
    }
    std::reverse(lineage.begin(), lineage.end());

    // Stage only the requested canonical bodies and finish archive validation
    // before acquiring the primary write transaction.
    if (sqlite3_compileoption_used("TEMP_STORE=3"))
        throw Error("branch recovery requires file-backed SQLite temporary storage");
    execute(state.database, "PRAGMA temp_store=FILE; PRAGMA temp.cache_size=-8192");
    if (scalar(state.database, "PRAGMA temp_store") != 1 || scalar(state.database, "PRAGMA temp.cache_size") != -8192)
        throw Error("cannot configure file-backed branch recovery workspace");
    execute(state.database, "CREATE TEMP TABLE branch_replay_bodies(id BLOB PRIMARY KEY,body BLOB NOT NULL)"
                            " STRICT, WITHOUT ROWID");
    std::uint64_t body_bytes = 0;
    {
        const std::set<Hash> requested(lineage.begin(), lineage.end());
        std::vector<BlockBodyIdentity> identities;
        identities.reserve(lineage.size());
        for (const auto& id : lineage) identities.push_back({id, chain.entry(id).body_hash});
        Statement insert(state.database, "INSERT INTO temp.branch_replay_bodies VALUES(?1,?2)");
        read(identities, [&](const Block& block, const Hash& checksum) {
            const auto id = block_id(block.header);
            if (!requested.contains(id)) return;
            const auto entry = chain.entry(id);
            const auto canonical = encode_block(block);
            if (entry.body_hash != checksum || canonical.size() > MAX_BLOCK_BYTES ||
                block_body_checksum(canonical) != checksum)
                throw Error("archive body differs from the accepted block: " + hex(id));
            insert.bytes(1, id);
            insert.bytes(2, canonical);
            insert.done();
            insert.reset();
            body_bytes += canonical.size();
        });
        if (scalar(state.database, "SELECT count(*) FROM temp.branch_replay_bodies") !=
            static_cast<sqlite3_int64>(lineage.size()))
            throw Error("archive does not cover the requested branch lineage");
    }

    auto report = state.replay_branch(chain, ancestor, lineage, [&](const Hash& id, const Hash& checksum) {
        Statement body(state.database, "SELECT body FROM temp.branch_replay_bodies WHERE id=?1");
        body.bytes(1, id);
        if (!body.row()) throw CoinViewError("staged branch recovery body is missing");
        return checked_block(id, body.bytes(0, MAX_BLOCK_BYTES), checksum);
    });
    report.body_bytes = body_bytes;
    return report;
}

template<class Read>
BranchRestoreReport Chainstate::Impl::replay_branch(const Chain& chain, const Hash& ancestor,
    std::span<const Hash> lineage, Read&& read) {
    BranchRestoreReport report;
    WriteTransactionScope transaction(database, operation_active, failed);
    require_tip(chain.tip());
    auto root = materialized_root(ancestor);
    {
        const WriteViewScope scope(transaction, WritePhase::parent);
        const SqliteBranchNodes nodes(database, false, &scope);
        // Start from a complete tree. Replaying through a partially readable
        // base could retain missing children on unaffected paths.
        detail::mark_branch_tree(nodes, root, [](const Hash&) { return true; });
    }
    transaction.begin_apply();
    const auto before = sqlite3_total_changes64(database);
    {
        const WriteViewScope scope(transaction, WritePhase::applying);
        SqliteBranchNodes nodes(database, true, &scope);
        std::optional<Statement> undo_lookup, undo_update;
        if (supports_undo_omissions) {
            undo_lookup.emplace(database, "SELECT arrival,work,state_hash,undo FROM blocks WHERE id=?1");
            undo_update.emplace(database, "UPDATE blocks SET undo=?1 WHERE id=?2 AND arrival=?3 "
                                          "AND work=?4 AND state_hash=?5 AND undo=?6");
        }
        for (const auto& id : lineage) {
            const auto entry = chain.entry(id);
            const auto block = read(id, entry.body_hash);
            const auto& previous = block.header.previous;
            const auto headers = chain.validation_ancestry(previous);
            const auto delta = validate_block_delta(block, headers, detail::PersistentBranchView(nodes, root),
                params, std::max(unix_time(), block.header.timestamp));
            const auto items = delta.spent.size() + delta.created.size() + delta.transaction_ids.size();
            const auto canonical = codec::delta(delta);
            if (items != entry.undo_items() || entry.undo_hash() != codec::state_hash(id, entry.work, canonical))
                throw CoinViewError("replayed branch undo differs from accepted history");
            root = detail::apply_branch_delta(nodes, root, delta);
            if (root != require_root(id))
                throw CoinViewError("replayed branch root differs from accepted history");
            // Preserve this already validated delta in the same transaction as
            // its repaired tree. Later undo reads still authenticate every row.
            if (undo_lookup && retain_replayed_undo(chain, id, entry, canonical, scope,
                    *undo_lookup, *undo_update, MAX_BRANCH_RESTORED_UNDO_BYTES - report.restored_undo_bytes)) {
                ++report.restored_undos;
                report.restored_undo_bytes += canonical.size();
            }
        }
        report.replayed_blocks = lineage.size();
        report.restored_nodes = nodes.inserted();
    }
    if (supports_branch_omissions) {
        Statement restored(database, "DELETE FROM branch_omissions WHERE block_id=?1");
        for (const auto& id : lineage) {
            if (!branch_omitted(id, require_root(id))) continue;
            restored.bytes(1, id);
            restored.done();
            if (sqlite3_changes64(database) != 1)
                throw CoinViewError("failed to clear a recovered branch omission");
            restored.reset();
            ++report.restored_roots;
        }
    }
    require_changes(before, report.restored_nodes + report.restored_roots + report.restored_undos);
    require_tip(chain.tip());
    if (report.restored_nodes == 0 && report.restored_roots == 0 && report.restored_undos == 0) {
        if (!transaction.close()) throw CoinViewError("branch recovery transaction cleanup failed");
        return report;
    }
    transaction.begin_selected();
    transaction.commit();
    return report;
}

BranchPruneReport Chainstate::prune_branch_state(const std::filesystem::path& directory,
    const ConsensusParams& params, const RestartAnchor& anchor, std::uint64_t keep_recent,
    std::uint64_t interval, const BodySource& read) {
    if (keep_recent == 0) throw Error("branch pruning must retain at least one recent height");
    if (interval < 2 || interval > MAX_BRANCH_REPLAY_BLOCKS)
        throw Error("branch pruning interval must be from 2 through 256");
    check_history_directory(directory);
    Chain chain(params);
    BlockLog legacy(directory, chain.genesis_id(), params.network);
    Chainstate store(directory, params);
    auto& state = *store.impl_;
    if (!undo_omission_version(scalar(state.database, "PRAGMA user_version")))
        throw Error("branch pruning requires schema v6 or v7");
    store.load(chain, legacy, ChainstateMode::indexed_metadata, anchor, true, OmittedBodyPolicy::allow_anchored);
    if (anchor.blocks != chain.arrival_count())
        throw Error("branch pruning requires a restart anchor for the complete accepted history");
    const auto tip = chain.tip();
    const auto height = chain.tip_header().height;
    BranchPruneReport report;
    if (keep_recent < height) report.through_height = height - keep_recent;

    if (sqlite3_compileoption_used("TEMP_STORE=3"))
        throw Error("branch pruning requires file-backed SQLite temporary storage");
    execute(state.database, "PRAGMA temp_store=FILE; PRAGMA temp.cache_size=-8192");
    if (scalar(state.database, "PRAGMA temp_store") != 1 || scalar(state.database, "PRAGMA temp.cache_size") != -8192)
        throw Error("cannot configure file-backed branch pruning workspace");
    execute(state.database, "CREATE TEMP TABLE branch_prune_targets(id BLOB PRIMARY KEY,seen INTEGER NOT NULL DEFAULT 0)"
                            " STRICT, WITHOUT ROWID");
    {
        Statement insert(state.database, "INSERT INTO temp.branch_prune_targets(id) VALUES(?1)");
        chain.visit_arrivals([&](const Hash& id) {
            const auto candidate = chain.entry(id).header.height;
            if (candidate > report.through_height || candidate % interval == 0) return;
            insert.bytes(1, id);
            insert.done();
            insert.reset();
        });
        Statement lookup(state.database, "SELECT seen FROM temp.branch_prune_targets WHERE id=?1");
        Statement seen(state.database, "UPDATE temp.branch_prune_targets SET seen=1 WHERE id=?1");
        read([&](const Block& block, const Hash& checksum) {
            const auto id = block_id(block.header);
            lookup.bytes(1, id);
            if (!lookup.row()) {
                lookup.reset();
                return;
            }
            if (lookup.number(0) != 0) throw Error("archive repeats a branch pruning target");
            lookup.reset();
            const auto canonical = encode_block(block);
            if (chain.entry(id).body_hash != checksum || canonical.size() > MAX_BLOCK_BYTES ||
                block_body_checksum(canonical) != checksum)
                throw Error("archive body differs from the accepted branch pruning target: " + hex(id));
            seen.bytes(1, id);
            seen.done();
            seen.reset();
        });
        Statement missing(state.database, "SELECT id FROM temp.branch_prune_targets WHERE seen=0 LIMIT 1");
        if (missing.row()) throw Error("archive lacks a branch pruning target: " + hex(fixed<48>(missing.bytes(0, 48))));
    }

    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    state.require_tip(tip);
    state.check_branch_tables();
    state.check_branch_omissions(anchor, tip);
    execute(state.database, "CREATE TEMP TABLE gc_marks(hash BLOB PRIMARY KEY NOT NULL) WITHOUT ROWID");
    {
        const WriteViewScope scope(transaction, WritePhase::parent);
        const SqliteBranchNodes nodes(state.database, false, &scope);
        Statement mark(state.database, "INSERT INTO temp.gc_marks VALUES(?1) ON CONFLICT(hash) DO NOTHING");
        const auto visit = [&](const Hash& hash) {
            mark.bytes(1, hash);
            mark.done();
            const auto added = sqlite3_changes64(state.database);
            mark.reset();
            if (added != 0 && added != 1) throw CoinViewError("unexpected branch pruning mark count");
            return added == 1;
        };
        const auto walk = [&](const char* sql, bool require_materialized) {
            Statement roots(state.database, sql);
            while (roots.row()) {
                const auto id = fixed<48>(roots.bytes(0, 48));
                const auto root = state.require_root(id);
                if (state.branch_omitted(id, root)) {
                    if (require_materialized) throw BranchStateUnavailable(id);
                    continue;
                }
                detail::mark_branch_tree(nodes, root, visit);
            }
        };
        // Check every tree currently promised, including trees about to be
        // omitted. Damage to a required node must abort before the sweep.
        walk("SELECT id FROM blocks ORDER BY arrival", false);
        execute(state.database, "DELETE FROM temp.gc_marks");
        walk("SELECT b.id FROM blocks b LEFT JOIN temp.branch_prune_targets t ON t.id=b.id "
             "WHERE t.id IS NULL ORDER BY b.arrival", true);
    }
    const auto targets = scalar(state.database, "SELECT count(*) FROM temp.branch_prune_targets");
    if (targets == 0) {
        report.nodes_retained = static_cast<std::uint64_t>(scalar(state.database, "SELECT count(*) FROM branch_nodes"));
        if (!transaction.close()) throw CoinViewError("branch pruning transaction cleanup failed");
        return report;
    }

    transaction.begin_apply();
    const auto before = sqlite3_total_changes64(state.database);
    if (!state.supports_branch_omissions) {
        execute(state.database, BRANCH_OMISSIONS_TABLE);
        execute(state.database, "PRAGMA user_version=7");
        state.supports_branch_omissions = true;
    }
    {
        Statement planned(state.database, "SELECT id FROM temp.branch_prune_targets");
        Statement insert(state.database, "INSERT INTO branch_omissions VALUES(?1,?2)");
        while (planned.row()) {
            const auto id = fixed<48>(planned.bytes(0, 48));
            const auto root = state.require_root(id);
            if (state.branch_omitted(id, root)) continue;
            insert.bytes(1, id);
            insert.bytes(2, state.branch_omission_marker(id, root));
            insert.done();
            insert.reset();
            ++report.omitted_roots;
        }
    }
    const auto [retained, removed, remaining] = sweep_branch_nodes(state.database);
    if (remaining != 0) throw CoinViewError("branch pruning did not complete its sweep");
    report.nodes_retained = retained;
    report.nodes_removed = removed;
    state.require_changes(before, report.omitted_roots + report.nodes_removed);
    state.require_tip(tip);
    state.check_branch_tables();
    state.check_branch_omissions(anchor, tip);
    if (scalar(state.database, "SELECT count(*) FROM branch_omissions") != targets)
        throw CoinViewError("branch omission coverage differs from the retention plan");
    state.check_integrity();
    transaction.begin_selected();
    transaction.commit();
    return report;
}

bool Chainstate::loaded_cache() const { return impl_->cached; }
std::size_t Chainstate::replayed_blocks() const { return impl_->replayed; }
bool Chainstate::persistent_branches() const {
    require_usable();
    return impl_->persistent;
}
RestartAnchor Chainstate::restart_anchor(const Chain& chain) const {
    require_usable();
    if (!impl_->persistent) throw Error("local restart anchors require activated branch state");
    RestartCommitment commitment(chain.params());
    impl_->read_snapshot(chain.tip(), [&](const ReadTransactionScope&) {
        impl_->commit_restart_snapshot(commitment, [&](const auto& append) {
            chain.visit_arrivals([&](const Hash& id) {
                const auto& entry = chain.entry(id);
                if (!entry.undo_hash()) throw Error("validated entry lacks persistent undo commitment");
                append(AnchoredIndexRecord{id, entry.header, entry.body_hash, entry.work,
                                           *entry.undo_hash(), entry.undo_items()});
            });
        });
    });
    return commitment.finish();
}
void Chainstate::with_metadata_shadow(const Chain& selected,
    const std::function<void(const detail::MetadataShadowBinding&,
                             const detail::MetadataShadowSession&)>& consume,
    const std::function<void(const detail::RestartCacheDescriptor&,
                             const detail::MetadataShadowSession&)>& descriptor_consume) const {
    auto& state = *impl_;
    if (state.operation_active)
        throw CoinViewError("metadata shadow requires an idle owning chainstate");
    if (!state.metadata_shadow_eligible || !state.metadata_index)
        throw Error("metadata shadow requires a successful unanchored indexed open");
    if (descriptor_consume) {
        if (!state.owner_index) throw Error("restart cache descriptor requires disk-selected state");
        state.owner_index->require_collectable();
    }
    state.metadata_index->require_collectable();
    require_usable();
    if (selected.undo_source_.lock() != state.undo_source ||
        selected.metadata_index_ != state.metadata_index ||
        selected.disk_selected() != static_cast<bool>(state.owner_index))
        throw CoinViewError("chain does not own these shadow metadata sources");
    if (codec::parameters(selected.params()) != codec::parameters(state.params))
        throw Error("chain consensus parameters differ from the persistent store");
    selected.require_current_metadata();
    const auto lease = selected.metadata_;
    const auto snapshot = lease->snapshot();
    const auto counts = selected.selected_counts();
    const auto tip_entry = selected.entry(selected.tip());
    if (!std::in_range<std::uint64_t>(snapshot.arrival_count) ||
        !std::in_range<std::uint64_t>(counts.coins) || !std::in_range<std::uint64_t>(counts.transaction_ids) ||
        snapshot.active_height == std::numeric_limits<std::uint64_t>::max() ||
        snapshot.active_height > snapshot.arrival_count || tip_entry.header.height != snapshot.active_height)
        throw CoinViewError("metadata shadow generation counts are inconsistent");
    detail::MetadataShadowBinding binding;
    binding.network = static_cast<std::uint32_t>(state.params.network);
    binding.parameters = tagged_hash("CupidCoin/chainstate-parameters/v1", codec::parameters(state.params));
    binding.genesis = state.genesis;
    binding.arrivals = static_cast<std::uint64_t>(snapshot.arrival_count);
    binding.tip = selected.tip();
    binding.height = snapshot.active_height;
    binding.work = tip_entry.work;
    binding.coins = static_cast<std::uint64_t>(counts.coins);
    binding.transaction_ids = static_cast<std::uint64_t>(counts.transaction_ids);
    binding.entries = snapshot.entries;
    binding.arrival_root = snapshot.arrivals;
    binding.active = snapshot.active;
    auto source = detail::ChainMetadataIndex::shadow(state.metadata_index, lease);
    if (source.genesis() != binding.genesis)
        throw CoinViewError("metadata shadow genesis differs from its owning store");
    state.read_snapshot(binding.tip, [&](const ReadTransactionScope& scope) {
        const auto before = sqlite3_total_changes64(state.database);
        const auto unchanged = [&] {
            return sqlite3_total_changes64(state.database) == before && selected.metadata_ == lease &&
                selected.tip() == binding.tip && selected.selected_counts() == counts &&
                state.metadata_index->published() == snapshot;
        };
        try {
            RestartCommitment commitment(state.params);
            std::optional<detail::RestartRootMapCommitment> root_map;
            std::optional<Statement> primary_records;
            if (descriptor_consume) {
                if (scalar(state.database, "PRAGMA user_version") != 3)
                    throw Error("restart cache descriptor requires schema v3");
                if (state.roots->size() != snapshot.arrival_count)
                    throw CoinViewError("restart descriptor root authority count differs from accepted arrivals");
                root_map.emplace(binding.genesis);
                primary_records.emplace(state.database,
                    "SELECT arrival,id,body_hash,work,state_hash FROM blocks ORDER BY arrival");
            }
            state.commit_restart_snapshot(commitment, [&](const auto& append) {
                source.visit_ordered(detail::OrderedMetadata::arrival, [&](std::uint64_t ordinal, const Hash& id) {
                    const auto record = source.find(id);
                    if (!record) {
                        state.failed = true;
                        throw CoinViewError("shadow arrival lacks a verified metadata entry; reopen the node");
                    }
                    if (primary_records) {
                        if (!primary_records->row() ||
                            !std::in_range<sqlite3_int64>(ordinal + 1) ||
                            primary_records->number(0) != static_cast<sqlite3_int64>(ordinal + 1) ||
                            fixed<48>(primary_records->bytes(1, 48)) != record->id ||
                            fixed<48>(primary_records->bytes(2, 48)) != record->body_hash ||
                            fixed<64>(primary_records->bytes(3, 64)) != record->work ||
                            fixed<48>(primary_records->bytes(4, 48)) != record->undo_hash)
                            throw CoinViewError("restart descriptor primary arrivals differ from verified metadata");
                    }
                    append(*record);
                });
            }, root_map ? &*root_map : nullptr);
            const auto anchor = commitment.finish();
            if (anchor.blocks != binding.arrivals)
                throw CoinViewError("metadata shadow restart count differs from its captured generation");
            binding.anchor = anchor.digest;
            binding.selected_root = state.require_root(binding.tip);
            scope.require_pinned();
            if (descriptor_consume) {
                if (primary_records->row())
                    throw CoinViewError("restart descriptor primary arrivals contain extra records");
                primary_records.reset();
                // The arrival walk checks each entry's membership; this
                // independent traversal also checks complete entry coverage.
                source.visit_entries([](const AnchoredIndexRecord&) {});
                Hash previous{};
                source.visit_ordered(detail::OrderedMetadata::active, [&](std::uint64_t height, const Hash& id) {
                    if (height == 0) {
                        if (id != binding.genesis) throw CoinViewError("restart descriptor active genesis differs");
                    } else {
                        const auto record = source.find(id);
                        if (!record || record->header.height != height || record->header.previous != previous)
                            throw CoinViewError("restart descriptor active ancestry differs");
                    }
                    previous = id;
                });
                if (previous != binding.tip)
                    throw CoinViewError("restart descriptor active tip differs");
                const SqliteBranchNodes nodes(state.database, false, &scope);
                if (state.check_streamed_ledger(nodes, binding.selected_root) != counts)
                    throw CoinViewError("restart descriptor selected counts differ");
                const detail::PersistentBranchView selected_view(nodes, binding.selected_root);
                const auto owner_root = state.owner_index->verified_root(binding.tip, binding.selected_root,
                    counts.coins, selected_view);
                const detail::RestartCacheDescriptor descriptor{
                    binding, root_map->finish(binding.arrivals), owner_root, binding.coins};
                descriptor_consume(descriptor, source);
            }
            if (consume) consume(binding, source);
            scope.require_pinned();
            (void)source.snapshot();
            if (!unchanged()) {
                state.failed = true;
                throw CoinViewError("metadata shadow changed live state; reopen the node");
            }
        } catch (...) {
            if (!unchanged()) state.failed = true;
            throw;
        }
    });
}
void Chainstate::verify_branch_state(const Chain& verified) const {
    require_usable();
    if (!impl_->persistent) return;
    impl_->read_snapshot(verified.tip(), [&](const ReadTransactionScope&) {
        impl_->check_branch_tables();
        if (impl_->durable_metadata) block_metadata::check_integrity(impl_->database);
        impl_->check_ledger(verified.ledger());
        impl_->check_history(verified, true, true);
        const auto derived = impl_->derive_roots(verified, false, false);
        if (!impl_->roots || derived->size() != impl_->roots->size())
            throw CoinViewError("authenticated branch root count differs from independent replay");
        verified.visit_arrivals([&](const Hash& id) {
            if (derived->require(id) != impl_->roots->require(id))
                throw CoinViewError("authenticated branch roots differ from independent replay");
        });
    });
}
BranchGcReport Chainstate::collect_branch_garbage(const Chain& chain, std::optional<RestartAnchor> anchor,
                                                  std::optional<std::uint64_t> max_removals) {
    if (max_removals && (*max_removals == 0 || *max_removals > MAX_BRANCH_GC_REMOVALS))
        throw Error("branch collection deletion limit must be in 1..100000");
    auto& state = *impl_;
    require_usable();
    if (state.operation_active || chain.undo_source_.lock() != state.undo_source)
        throw CoinViewError("branch collection requires the idle owning chainstate");
    if (!state.persistent) throw Error("branch collection requires schema v3 or later; enable branch state first");
    // The mark and independently derived root sets scale with retained history.
    // Force file-backed TEMP storage before beginning the write transaction.
    // SQLITE_TEMP_STORE=3 overrides the pragma, so reject that build.
    if (sqlite3_compileoption_used("TEMP_STORE=3"))
        throw Error("branch collection requires file-backed SQLite temporary storage");
    if (sqlite3_get_autocommit(state.database) == 0 ||
        sqlite3_txn_state(state.database, nullptr) != SQLITE_TXN_NONE) {
        state.failed = true;
        throw CoinViewError("branch collection requires an idle SQLite connection");
    }
    execute(state.database, "PRAGMA temp_store=FILE; PRAGMA temp.cache_size=-8192");
    if (scalar(state.database, "PRAGMA temp_store") != 1 ||
        scalar(state.database, "PRAGMA temp.cache_size") != -8192)
        throw Error("cannot configure file-backed branch collection workspace");

    WriteTransactionScope transaction(state.database, state.operation_active, state.failed);
    BranchGcReport report;
    try {
        state.require_tip(chain.tip());
        state.check_branch_tables();
        state.check_branch_omissions(anchor, chain.tip());
        state.check_integrity();
        if (chain.disk_selected()) {
            const SqliteBranchNodes nodes(state.database, false);
            if (state.check_streamed_ledger(nodes, state.require_root(chain.tip())) != chain.selected_counts())
                throw CoinViewError("selected state counts differ from authenticated tree");
        } else state.check_ledger(chain.ledger());
        execute(state.database,
            "CREATE TEMP TABLE gc_marks(hash BLOB PRIMARY KEY NOT NULL) WITHOUT ROWID;"
            "CREATE TEMP TABLE gc_roots(block_id BLOB PRIMARY KEY NOT NULL,root BLOB NOT NULL) WITHOUT ROWID");
        {
            const WriteViewScope scope(transaction, WritePhase::parent);
            SqliteBranchNodes nodes(state.database, false, &scope);
            Statement parent(state.database, "SELECT root FROM temp.gc_roots WHERE block_id=?1");
            Statement root(state.database, "INSERT INTO temp.gc_roots VALUES(?1,?2)");
            Statement mark(state.database, "INSERT INTO temp.gc_marks VALUES(?1) ON CONFLICT(hash) DO NOTHING");
            const auto visit = [&](const Hash& id) {
                mark.bytes(1, id);
                mark.done();
                const auto changed = sqlite3_changes64(state.database);
                mark.reset();
                if (changed != 0 && changed != 1) throw Error("unexpected branch mark count");
                return changed == 1;
            };
            const auto remember_root = [&](const Hash& id, const Hash& value) {
                root.bytes(1, id);
                root.bytes(2, value);
                root.done();
                root.reset();
            };
            std::size_t seen = 0;
            const auto checked_entry = [&](const Hash& id) {
                if (seen >= chain.arrival_count() || chain.arrival_id(seen++) != id)
                    throw CoinViewError("branch collection history differs from loaded arrival order");
                return chain.entry(id);
            };
            if (anchor) {
                if (!state.roots) throw CoinViewError("branch collection requires loaded root authority");
                const auto body_policy = state.allow_anchored_omissions
                    ? OmittedBodyPolicy::allow_anchored : OmittedBodyPolicy::require_all;
                state.anchored_entries(*anchor, body_policy, [&](const AnchoredIndexRecord& record, const Hash& value) {
                    const auto entry = checked_entry(record.id);
                    if (encode_header(entry.header) != encode_header(record.header) ||
                        entry.body_hash != record.body_hash ||
                        entry.work != record.work || entry.undo_hash() != record.undo_hash ||
                        entry.undo_items() != record.undo_items || state.roots->require(record.id) != value)
                        throw CoinViewError("branch collection prefix differs from loaded authority");
                    remember_root(record.id, value);
                });
                report.roots_anchored = seen;
                // Prefix roots are tentative until the external commitment matches.
                Statement prefix(state.database, "SELECT block_id,root FROM temp.gc_roots");
                while (prefix.row()) {
                    const auto id = fixed<48>(prefix.bytes(0, 48));
                    const auto anchored_root = fixed<48>(prefix.bytes(1, 48));
                    if (state.branch_omitted(id, anchored_root)) ++report.roots_omitted;
                    else detail::mark_branch_tree(nodes, anchored_root, visit);
                }
            }
            state.entries(true, [&](CachedBlock record) {
                const auto id = block_id(record.block.header);
                const auto entry = checked_entry(id);
                if (block_body_checksum(encode_block(record.block)) != entry.body_hash ||
                    record.work != entry.work || !entry.undo_hash() || record.state_hash != *entry.undo_hash())
                    throw CoinViewError("branch collection history differs from loaded index");
                const auto& previous = record.block.header.previous;
                Hash parent_root{};
                if (previous != state.genesis) {
                    parent.bytes(1, previous);
                    if (!parent.row()) throw CoinViewError("branch collection parent was not independently validated");
                    parent_root = fixed<48>(parent.bytes(0, 48));
                    if (parent.row()) throw CoinViewError("duplicate branch collection parent");
                    parent.reset();
                }
                const auto headers = chain.validation_ancestry(previous);
                const auto delta = validate_block_delta(record.block, headers,
                    detail::PersistentBranchView(nodes, parent_root), state.params,
                    std::max(unix_time(), record.block.header.timestamp));
                if (delta != record.delta || record.work != add_work(chain.entry(previous).work,
                                                                    block_work(record.block.header.bits)))
                    throw CoinViewError("branch collection replay disagrees with stored history");
                const auto derived = detail::apply_branch_delta(nodes, parent_root, delta);
                if (state.stored_root(id) != derived)
                    throw CoinViewError("branch collection root differs from independent replay");
                detail::mark_branch_tree(nodes, derived, visit);
                remember_root(id, derived);
            }, nullptr, report.roots_anchored);
            if (seen != chain.arrival_count() ||
                scalar(state.database, "SELECT count(*) FROM branch_roots") != static_cast<sqlite3_int64>(seen))
                throw CoinViewError("branch collection root set differs from accepted history");
            report.roots_verified = seen;
        }
        const auto before = sqlite3_total_changes64(state.database);
        transaction.begin_apply();
        const auto [retained, removed, remaining] = sweep_branch_nodes(state.database, max_removals);
        if (sqlite3_total_changes64(state.database) - before != static_cast<sqlite3_int64>(removed))
            throw CoinViewError("branch collection sweep differs from authenticated marks");
        state.require_tip(chain.tip());
        state.check_integrity();
        execute(state.database, "DROP TABLE temp.gc_roots; DROP TABLE temp.gc_marks");
        report.nodes_retained = retained;
        report.nodes_removed = removed;
        report.unreachable_remaining = remaining;
        transaction.begin_selected();
        transaction.commit();
        return report;
    } catch (...) {
        transaction.close();
        throw;
    }
}
PrivateIndexCollectionReport Chainstate::collect_private_indexes(const Chain& chain) {
    auto& state = *impl_;
    if (state.operation_active)
        throw CoinViewError("private index collection requires an idle owning chainstate");
    if (!state.owner_index && !state.metadata_index)
        throw Error("private index collection requires an enabled index");
    // Preflight both shared indexes before either can change. An old Chain's
    // metadata visitor also owns a read scope on the current shared index.
    if (state.owner_index) state.owner_index->require_collectable();
    if (state.metadata_index) state.metadata_index->require_collectable();
    require_usable();
    if (chain.undo_source_.lock() != state.undo_source ||
        chain.metadata_index_ != state.metadata_index ||
        chain.disk_selected() != static_cast<bool>(state.owner_index))
        throw CoinViewError("chain does not own these private indexes");
    if (codec::parameters(chain.params()) != codec::parameters(state.params))
        throw Error("chain consensus parameters differ from the persistent store");
    chain.require_current_metadata();
    PrivateIndexCollectionReport report;
    state.read_snapshot(chain.tip(), [&](const ReadTransactionScope& scope) {
        const auto before = sqlite3_total_changes64(state.database);
        if (state.owner_index)
            report.owner = state.owner_index->collect(chain.tip(), state.require_root(chain.tip()),
                                                       chain.selected_counts().coins);
        if (state.metadata_index) report.metadata = state.metadata_index->collect();
        scope.require_pinned();
        if (sqlite3_total_changes64(state.database) != before) {
            state.failed = true;
            throw CoinViewError("private index collection changed the durable store; reopen the node");
        }
    });
    return report;
}
std::optional<StartupStorageReport> Chainstate::startup_storage_report() const {
    require_usable();
    return impl_->startup_report;
}
void Chainstate::require_usable() const {
    if (!impl_->loaded || impl_->failed) throw Error("chainstate is unavailable; reopen the node");
    if (impl_->metadata_index) impl_->metadata_index->require_usable();
    if (impl_->owner_index) impl_->owner_index->require_usable();
    if (impl_->persistent) {
        if (!impl_->roots) throw CoinViewError("verified root authority is unavailable");
        // A failed scratch lookup invalidates its authority even if main SQL
        // rolled back cleanly. No later public operation may use that store.
        (void)impl_->roots->size();
    }
}
} // namespace cupid
