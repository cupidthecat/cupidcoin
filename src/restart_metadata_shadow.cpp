// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "restart_metadata_shadow.hpp"
#include "restart_cache_descriptor.hpp"
#include "cupid/crypto.hpp"
#include <sqlite3.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace cupid::detail {
namespace {
namespace tree = metadata_tree;
constexpr std::array<Byte, 8> MAGIC{'C','P','M','D','S','H','0','1'};
constexpr std::uint64_t FRAME_PREFIX_BYTES = Hash{}.size() + 4;
constexpr std::uint64_t MIN_FRAME_BYTES = FRAME_PREFIX_BYTES + tree::ORDERED_BYTES;
constexpr std::uint64_t MAX_FRAME_BYTES = FRAME_PREFIX_BYTES + tree::LEAF_BYTES;

[[noreturn]] void invalid(const char* message) { throw Error(message); }
[[noreturn]] void io_error(const char* action) {
    throw Error(std::string(action) + ": " + std::strerror(errno));
}
[[noreturn]] void sql_error(sqlite3* db, const char* action) {
    throw Error(std::string(action) + ": " + sqlite3_errmsg(db));
}
std::uint64_t add(std::uint64_t left, std::uint64_t right) {
    if (right > std::numeric_limits<std::uint64_t>::max() - left)
        invalid("metadata shadow size or count overflows");
    return left + right;
}
std::uint64_t multiply(std::uint64_t left, std::uint64_t right) {
    if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
        invalid("metadata shadow size or count overflows");
    return left * right;
}
std::uint64_t tree_nodes(std::uint64_t leaves) {
    return leaves == 0 ? 0 : add(multiply(leaves - 1, 2), 1);
}
std::uint64_t binding_bound(const MetadataShadowBinding& binding) {
    if (binding.height == std::numeric_limits<std::uint64_t>::max() ||
        binding.height > binding.arrivals ||
        binding.arrivals > std::numeric_limits<std::size_t>::max() ||
        binding.coins > std::numeric_limits<std::size_t>::max() ||
        binding.transaction_ids > std::numeric_limits<std::size_t>::max())
        invalid("metadata shadow binding counts are invalid");
    if (is_zero(binding.genesis) || is_zero(binding.tip) || is_zero(binding.active) ||
        (is_zero(binding.entries) != (binding.arrivals == 0)) ||
        (is_zero(binding.arrival_root) != (binding.arrivals == 0)) ||
        (is_zero(binding.selected_root) != (binding.coins == 0 && binding.transaction_ids == 0)) ||
        (binding.height == 0 && binding.tip != binding.genesis) ||
        (binding.arrivals == 0 && (binding.coins != 0 || binding.transaction_ids != 0)))
        invalid("metadata shadow binding roots are invalid");
    return add(multiply(tree_nodes(binding.arrivals), 2), tree_nodes(binding.height + 1));
}
void header_shape(const MetadataShadowHeader& header) {
    const auto maximum = binding_bound(header.binding);
    if (header.nodes == 0 || header.nodes > maximum ||
        header.frame_bytes < multiply(header.nodes, MIN_FRAME_BYTES) ||
        header.frame_bytes > multiply(header.nodes, MAX_FRAME_BYTES))
        invalid("metadata shadow frame counts or lengths are invalid");
    (void)add(METADATA_SHADOW_HEADER_BYTES, header.frame_bytes);
}
void allowance(const MetadataShadowHeader& header, const MetadataShadowLimits& limits) {
    header_shape(header);
    if (header.nodes > limits.max_nodes ||
        add(METADATA_SHADOW_HEADER_BYTES, header.frame_bytes) > limits.max_file_bytes)
        invalid("metadata shadow exceeds its caller limits");
}
void source_binding(const MetadataShadowBinding& expected, const MetadataShadowSession& source,
                    const MetadataShadowLimits& limits) {
    (void)binding_bound(expected);
    if (limits.max_nodes == 0 || limits.max_file_bytes < METADATA_SHADOW_HEADER_BYTES + MIN_FRAME_BYTES)
        invalid("metadata shadow caller limits permit no artifact");
    const auto& actual = source.snapshot();
    if (actual.entries != expected.entries || actual.arrivals != expected.arrival_root ||
        actual.active != expected.active || actual.arrival_count != expected.arrivals ||
        actual.active_height != expected.height || source.genesis() != expected.genesis)
        invalid("metadata shadow source generation differs from captured binding");
}
template<class T>
void put_integer(std::span<Byte> destination, std::size_t offset, T value) noexcept {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        destination[offset + i] = static_cast<Byte>(value >> (8 * i));
}
template<class T>
T integer(std::span<const Byte> source, std::size_t offset) noexcept {
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= static_cast<T>(source[offset + i]) << (8 * i);
    return value;
}
template<std::size_t N>
void put_bytes(std::span<Byte> destination, std::size_t offset, const std::array<Byte, N>& value) noexcept {
    std::copy(value.begin(), value.end(), destination.begin() + static_cast<std::ptrdiff_t>(offset));
}
template<std::size_t N>
std::array<Byte, N> field(std::span<const Byte> source, std::size_t offset) noexcept {
    std::array<Byte, N> result{};
    std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(offset), N, result.begin());
    return result;
}

struct FileClose { void operator()(std::FILE* file) const noexcept { (void)std::fclose(file); } };
struct DirectoryHandle {
    int fd = -1;
    ~DirectoryHandle() { if (fd >= 0) (void)::close(fd); }
    void sync_and_close() {
        if (fd < 0) invalid("metadata shadow directory is not open");
        if (::fsync(fd) != 0) io_error("sync metadata shadow directory");
        if (::close(std::exchange(fd, -1)) != 0) io_error("close metadata shadow directory");
    }
};
/** Bounded stdio buffering provides a checked flush without claiming durable retention. */
class Stream {
public:
    Stream(const std::filesystem::path& path, bool output, bool synchronize = false) {
        if (path.empty() || std::find(path.native().begin(), path.native().end(), '\0') != path.native().end())
            invalid("metadata shadow file path is invalid");
        const auto flags = output ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY;
        int descriptor;
        if (output && synchronize) {
            const auto parent = path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
            const auto name = path.filename();
            if (name.empty() || name == "." || name == "..") invalid("metadata shadow needs a file name");
            directory_.fd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (directory_.fd < 0) io_error("open metadata shadow directory");
            descriptor = ::openat(directory_.fd, name.c_str(), flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        } else descriptor = ::open(path.c_str(), flags | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (descriptor < 0) io_error("open metadata shadow file");
        struct stat info{};
        if (::fstat(descriptor, &info) != 0) {
            const auto saved = errno;
            (void)::close(descriptor);
            errno = saved;
            io_error("inspect metadata shadow file");
        }
        if (!S_ISREG(info.st_mode) || info.st_size < 0) {
            (void)::close(descriptor);
            invalid("metadata shadow must be a regular file");
        }
        auto* file = ::fdopen(descriptor, output ? "wb" : "rb");
        if (!file) {
            const auto saved = errno;
            (void)::close(descriptor);
            errno = saved;
            io_error("open metadata shadow stream");
        }
        file_.reset(file);
        if (std::setvbuf(file, buffer_.data(), _IOFBF, buffer_.size()) != 0)
            invalid("cannot configure metadata shadow stream buffer");
    }
    std::uint64_t size() const {
        struct stat info{};
        if (::fstat(::fileno(file_.get()), &info) != 0) io_error("inspect metadata shadow file");
        if (!S_ISREG(info.st_mode) || info.st_size < 0) invalid("metadata shadow file type changed");
        return static_cast<std::uint64_t>(info.st_size);
    }
    void write(std::span<const Byte> bytes) {
        while (!bytes.empty()) {
            errno = 0;
            const auto count = std::fwrite(bytes.data(), 1, bytes.size(), file_.get());
            if (count > bytes.size()) invalid("invalid metadata shadow write result");
            bytes = bytes.subspan(count);
            if (std::ferror(file_.get())) {
                if (errno == EINTR) { std::clearerr(file_.get()); continue; }
                io_error("write metadata shadow file");
            }
            if (count == 0) io_error("write metadata shadow file");
        }
    }
    void read(std::span<Byte> bytes) {
        while (!bytes.empty()) {
            errno = 0;
            const auto count = std::fread(bytes.data(), 1, bytes.size(), file_.get());
            if (count > bytes.size()) invalid("invalid metadata shadow read result");
            bytes = bytes.subspan(count);
            if (std::ferror(file_.get())) {
                if (errno == EINTR) { std::clearerr(file_.get()); continue; }
                io_error("read metadata shadow file");
            }
            if (count == 0) invalid("truncated metadata shadow file");
        }
    }
    void end() {
        Byte extra{};
        errno = 0;
        const auto count = std::fread(&extra, 1, 1, file_.get());
        if (std::ferror(file_.get()) || (count == 0 && !std::feof(file_.get())))
            io_error("read metadata shadow end");
        if (count != 0) invalid("trailing metadata shadow bytes");
    }
    void flush() {
        if (std::fflush(file_.get()) != 0) io_error("flush metadata shadow file");
    }
    void sync() {
        if (::fsync(::fileno(file_.get())) != 0) io_error("sync metadata shadow file");
    }
    void close() {
        if (std::fclose(file_.release()) != 0) io_error("close metadata shadow file");
    }
    void sync_directory() { directory_.sync_and_close(); }
private:
    DirectoryHandle directory_;
    // The buffer must remain alive until the stream has closed.
    std::array<char, 16 * 1024> buffer_{};
    std::unique_ptr<std::FILE, FileClose> file_;
};

struct Finalize { void operator()(sqlite3_stmt* value) const noexcept { (void)sqlite3_finalize(value); } };
using Statement = std::unique_ptr<sqlite3_stmt, Finalize>;
struct DatabaseClose { void operator()(sqlite3* db) const noexcept { (void)sqlite3_close_v2(db); } };
void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) sql_error(db, "metadata shadow SQL");
}
Statement statement(sqlite3* db, const char* sql) {
    sqlite3_stmt* value = nullptr;
    const auto result = sqlite3_prepare_v2(db, sql, -1, &value, nullptr);
    Statement owned(value);
    if (result != SQLITE_OK) sql_error(db, "prepare metadata shadow SQL");
    return owned;
}
void bind_blob(sqlite3* db, sqlite3_stmt* query, int index, std::span<const Byte> bytes) {
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        sqlite3_bind_blob(query, index, bytes.data(), static_cast<int>(bytes.size()), SQLITE_TRANSIENT) != SQLITE_OK)
        sql_error(db, "bind metadata shadow field");
}
void reset(sqlite3* db, sqlite3_stmt* query) {
    if (sqlite3_reset(query) != SQLITE_OK || sqlite3_clear_bindings(query) != SQLITE_OK)
        sql_error(db, "reset metadata shadow SQL");
}
std::uint64_t number(sqlite3* db, const char* sql) {
    const auto query = statement(db, sql);
    if (sqlite3_step(query.get()) != SQLITE_ROW || sqlite3_column_type(query.get(), 0) != SQLITE_INTEGER ||
        sqlite3_column_int64(query.get(), 0) < 0)
        sql_error(db, "read metadata shadow count");
    const auto value = static_cast<std::uint64_t>(sqlite3_column_int64(query.get(), 0));
    if (sqlite3_step(query.get()) != SQLITE_DONE) sql_error(db, "finish metadata shadow count");
    return value;
}
std::span<const Byte> blob(sqlite3_stmt* query, int column) {
    if (sqlite3_column_type(query, column) != SQLITE_BLOB) invalid("metadata shadow SQL field is not a blob");
    const auto size = sqlite3_column_bytes(query, column);
    const auto* data = static_cast<const Byte*>(sqlite3_column_blob(query, column));
    if (size <= 0 || !data) invalid("metadata shadow SQL field is empty");
    return {data, static_cast<std::size_t>(size)};
}
void canonical_node(const Hash& id, std::span<const Byte> bytes) {
    if (is_zero(id)) invalid("metadata shadow node has an empty identity");
    const auto node = tree::decode_node(id, bytes, {});
    if ((node.record && is_zero(node.record->id)) || (node.binding && is_zero(*node.binding)))
        invalid("metadata shadow leaf has an empty identity");
}

/** This connection has no reference to live authority. Every failed attempt
 * discards it, including when some bounded import batches have committed.
 */
class Spool final : public tree::NodeSource {
public:
    Spool() {
        if (sqlite3_compileoption_used("TEMP_STORE=3")) invalid("metadata shadow requires file-backed scratch");
        sqlite3* value = nullptr;
        const auto result = sqlite3_open_v2("", &value, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
            SQLITE_OPEN_PRIVATECACHE | SQLITE_OPEN_FULLMUTEX, nullptr);
        database_.reset(value);
        if (result != SQLITE_OK) invalid("cannot open metadata shadow workspace");
        sqlite3_limit(db(), SQLITE_LIMIT_LENGTH, 4096);
        if (sqlite3_db_config(db(), SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr) != SQLITE_OK)
            sql_error(db(), "configure metadata shadow workspace");
        execute(db(), "PRAGMA trusted_schema=OFF; PRAGMA temp_store=FILE; PRAGMA cache_size=-1024;"
            "PRAGMA auto_vacuum=NONE; PRAGMA cache_spill=ON; PRAGMA mmap_size=0; PRAGMA synchronous=OFF");
        {
            const auto cache = statement(db(), "PRAGMA cache_size");
            if (sqlite3_step(cache.get()) != SQLITE_ROW ||
                sqlite3_column_int64(cache.get(), 0) != -METADATA_INDEX_CACHE_KIB ||
                sqlite3_step(cache.get()) != SQLITE_DONE || number(db(), "PRAGMA temp_store") != 1 ||
                number(db(), "PRAGMA cache_spill") == 0 || number(db(), "PRAGMA auto_vacuum") != 0)
                invalid("cannot configure metadata shadow page cache");
        }
        execute(db(), "CREATE TABLE metadata_shadow_nodes("
            "hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
            "node BLOB NOT NULL CHECK(length(node) IN (57,147,349))) WITHOUT ROWID;"
            "CREATE TABLE metadata_shadow_marks(hash BLOB PRIMARY KEY NOT NULL CHECK(length(hash)=48),"
            "verified INTEGER NOT NULL CHECK(verified IN (0,1))) WITHOUT ROWID");
        read_ = statement(db(), "SELECT node FROM metadata_shadow_nodes WHERE hash=?1");
        insert_ = statement(db(), "INSERT INTO metadata_shadow_nodes(hash,node) VALUES(?1,?2)");
        mark_ = statement(db(), "INSERT INTO metadata_shadow_marks(hash,verified) VALUES(?1,0) "
            "ON CONFLICT(hash) DO NOTHING");
        verify_ = statement(db(), "UPDATE metadata_shadow_marks SET verified=1 WHERE hash=?1");
    }
    bool contains(const Hash& id, std::span<const Byte> expected) {
        auto* query = read_.get();
        bind_blob(db(), query, 1, id);
        const auto result = sqlite3_step(query);
        if (result == SQLITE_DONE) { reset(db(), query); return false; }
        if (result != SQLITE_ROW) sql_error(db(), "read metadata shadow node");
        const bool same = std::ranges::equal(blob(query, 0), expected);
        if (sqlite3_step(query) != SQLITE_DONE) sql_error(db(), "finish metadata shadow node");
        reset(db(), query);
        if (!same) invalid("metadata shadow duplicate content differs");
        return true;
    }
    void insert(const Hash& id, std::span<const Byte> bytes) {
        canonical_node(id, bytes);
        begin();
        auto* query = insert_.get();
        bind_blob(db(), query, 1, id);
        bind_blob(db(), query, 2, bytes);
        if (sqlite3_step(query) != SQLITE_DONE || sqlite3_changes(db()) != 1)
            sql_error(db(), "insert metadata shadow node");
        reset(db(), query);
        if (!contains(id, bytes)) invalid("metadata shadow inserted node is missing");
        advance();
    }
    std::size_t read_node(const Hash& id, std::span<Byte> destination) override {
        auto* query = read_.get();
        bind_blob(db(), query, 1, id);
        if (sqlite3_step(query) != SQLITE_ROW) sql_error(db(), "required metadata shadow node is missing");
        const auto value = blob(query, 0);
        if (value.size() > destination.size()) invalid("metadata shadow node exceeds fixed buffer");
        std::copy(value.begin(), value.end(), destination.begin());
        const auto size = value.size();
        if (sqlite3_step(query) != SQLITE_DONE) sql_error(db(), "finish metadata shadow node lookup");
        reset(db(), query);
        return size;
    }
    void mark(const Hash& id, bool verification) {
        begin();
        auto* query = verification ? verify_.get() : mark_.get();
        bind_blob(db(), query, 1, id);
        if (sqlite3_step(query) != SQLITE_DONE) sql_error(db(), "mark metadata shadow reachability");
        if (verification && sqlite3_changes(db()) != 1)
            invalid("metadata shadow verification reached an unmarked node");
        reset(db(), query);
        advance();
    }
    void finish() {
        if (writing_) {
            execute(db(), "COMMIT");
            writing_ = false;
            pending_ = 0;
        }
        if (sqlite3_get_autocommit(db()) == 0 || sqlite3_txn_state(db(), "main") != SQLITE_TXN_NONE)
            invalid("metadata shadow workspace did not finish its transaction");
    }
    void require_union(std::uint64_t nodes, bool verified) {
        finish();
        if (number(db(), "SELECT count(*) FROM metadata_shadow_nodes") != nodes ||
            number(db(), "SELECT count(*) FROM metadata_shadow_marks") != nodes ||
            number(db(), "SELECT count(*) FROM metadata_shadow_nodes n LEFT JOIN metadata_shadow_marks m "
                         "ON n.hash=m.hash WHERE m.hash IS NULL") != 0 ||
            number(db(), "SELECT count(*) FROM metadata_shadow_marks m LEFT JOIN metadata_shadow_nodes n "
                         "ON n.hash=m.hash WHERE n.hash IS NULL") != 0 ||
            (verified && number(db(), "SELECT count(*) FROM metadata_shadow_marks WHERE verified=1") != nodes))
            invalid("metadata shadow nodes differ from the complete reachable union");
    }
    template<class Visit>
    void sorted(const Visit& visit) {
        finish();
        const auto query = statement(db(), "SELECT hash,node FROM metadata_shadow_nodes ORDER BY hash");
        for (;;) {
            const auto result = sqlite3_step(query.get());
            if (result == SQLITE_DONE) break;
            if (result != SQLITE_ROW) sql_error(db(), "scan metadata shadow nodes");
            const auto key = blob(query.get(), 0);
            if (key.size() != Hash{}.size()) invalid("metadata shadow node key length differs");
            const auto id = field<Hash{}.size()>(key, 0);
            const auto bytes = blob(query.get(), 1);
            canonical_node(id, bytes);
            visit(id, bytes);
        }
    }
    void close() {
        finish();
        // Finalize every statement before checking close. On failure the owned
        // connection remains disposable and is released by close_v2 on unwind.
        for (auto* query : {&read_, &insert_, &mark_, &verify_}) {
            if (sqlite3_finalize(query->release()) != SQLITE_OK) sql_error(db(), "finalize metadata shadow SQL");
        }
        if (sqlite3_close(db()) != SQLITE_OK) sql_error(db(), "close metadata shadow workspace");
        (void)database_.release();
    }
private:
    sqlite3* db() const noexcept { return database_.get(); }
    void begin() {
        if (!writing_) { execute(db(), "BEGIN IMMEDIATE"); writing_ = true; }
    }
    void advance() {
        if (++pending_ == METADATA_INDEX_BUILD_BATCH) finish();
    }
    std::unique_ptr<sqlite3, DatabaseClose> database_;
    Statement read_, insert_, mark_, verify_;
    bool writing_ = false;
    std::size_t pending_ = 0;
};

std::array<tree::TreeDescriptor, 3> descriptors(const MetadataShadowBinding& binding) {
    return {{{tree::LEAF, binding.entries, binding.arrivals, {}},
             {static_cast<Byte>(OrderedMetadata::arrival), binding.arrival_root, binding.arrivals, {}},
             {static_cast<Byte>(OrderedMetadata::active), binding.active, binding.height + 1, binding.genesis}}};
}
bool same_header(const BlockHeader& left, const BlockHeader& right) noexcept {
    return left.version == right.version && left.network == right.network && left.previous == right.previous &&
        left.merkle == right.merkle && left.timestamp == right.timestamp && left.bits == right.bits &&
        left.height == right.height && left.nonce == right.nonce;
}
bool same_record(const AnchoredIndexRecord& left, const AnchoredIndexRecord& right) noexcept {
    return left.id == right.id && same_header(left.header, right.header) && left.body_hash == right.body_hash &&
        left.work == right.work && left.undo_hash == right.undo_hash && left.undo_items == right.undo_items;
}
bool next_leaf(tree::Cursor& cursor, Spool& spool) {
    while (cursor.next()) {
        spool.mark(cursor.id(), true);
        if (cursor.node().leaf()) return true;
    }
    return false;
}
void authenticate_and_compare(Spool& spool, const MetadataShadowHeader& header,
                              const MetadataShadowSession& source) {
    const auto roots = descriptors(header.binding);
    auto buffers = std::make_unique<tree::WalkBuffers>();
    for (const auto& root : roots) {
        tree::Cursor cursor(spool, root, *buffers);
        while (cursor.next()) spool.mark(cursor.id(), false);
    }
    spool.require_union(header.nodes, false);
    // This second traversal authenticates every edge again. Marks never skip a
    // prefix, and a visitor failure remains outside the live source's read catch.
    {
        tree::Cursor cursor(spool, roots[0], *buffers);
        source.visit_entries([&](const AnchoredIndexRecord& record) {
            if (!next_leaf(cursor, spool) || !cursor.node().record || !same_record(*cursor.node().record, record))
                invalid("metadata shadow entry sequence differs from the source");
        });
        if (next_leaf(cursor, spool)) invalid("metadata shadow entry sequence has extra records");
    }
    for (std::size_t index = 1; index < roots.size(); ++index) {
        tree::Cursor cursor(spool, roots[index], *buffers);
        source.visit_ordered(static_cast<OrderedMetadata>(roots[index].kind),
            [&](std::uint64_t ordinal, const Hash& id) {
                if (!next_leaf(cursor, spool) || !cursor.node().binding ||
                    cursor.node().ordinal != ordinal || *cursor.node().binding != id)
                    invalid("metadata shadow ordered sequence differs from the source");
                if (index == 2 && ordinal == header.binding.height && id != header.binding.tip)
                    invalid("metadata shadow active tip differs from captured binding");
            });
        if (next_leaf(cursor, spool)) invalid("metadata shadow ordered sequence has extra records");
    }
    spool.require_union(header.nodes, true);
}
} // namespace

MetadataShadowHeaderBytes encode_metadata_shadow_header(const MetadataShadowHeader& header) {
    header_shape(header);
    MetadataShadowHeaderBytes bytes{};
    put_bytes(bytes, 0, MAGIC);
    put_integer<std::uint32_t>(bytes, 8, 1);
    put_integer<std::uint32_t>(bytes, 12, METADATA_SHADOW_HEADER_BYTES);
    const auto& binding = header.binding;
    put_integer<std::uint32_t>(bytes, 16, binding.network);
    put_integer<std::uint32_t>(bytes, 20, 3);
    put_bytes(bytes, 24, binding.parameters);
    put_bytes(bytes, 72, binding.genesis);
    put_integer<std::uint64_t>(bytes, 120, binding.arrivals);
    put_bytes(bytes, 128, binding.anchor);
    put_bytes(bytes, 176, binding.tip);
    put_integer<std::uint64_t>(bytes, 224, binding.height);
    put_bytes(bytes, 232, binding.work);
    put_bytes(bytes, 296, binding.selected_root);
    put_integer<std::uint64_t>(bytes, 344, binding.coins);
    put_integer<std::uint64_t>(bytes, 352, binding.transaction_ids);
    put_bytes(bytes, 360, binding.entries);
    put_bytes(bytes, 408, binding.arrival_root);
    put_bytes(bytes, 456, binding.active);
    put_integer<std::uint64_t>(bytes, 504, header.nodes);
    put_integer<std::uint64_t>(bytes, 512, header.frame_bytes);
    return bytes;
}
MetadataShadowHeader decode_metadata_shadow_header(std::span<const Byte> bytes) {
    if (bytes.size() != METADATA_SHADOW_HEADER_BYTES || !std::ranges::equal(bytes.first(8), MAGIC) ||
        integer<std::uint32_t>(bytes, 8) != 1 || integer<std::uint32_t>(bytes, 12) != METADATA_SHADOW_HEADER_BYTES ||
        integer<std::uint32_t>(bytes, 20) != 3)
        invalid("metadata shadow header magic, version, length or schema differs");
    MetadataShadowHeader result;
    auto& binding = result.binding;
    binding.network = integer<std::uint32_t>(bytes, 16);
    binding.parameters = field<48>(bytes, 24);
    binding.genesis = field<48>(bytes, 72);
    binding.arrivals = integer<std::uint64_t>(bytes, 120);
    binding.anchor = field<48>(bytes, 128);
    binding.tip = field<48>(bytes, 176);
    binding.height = integer<std::uint64_t>(bytes, 224);
    binding.work = field<64>(bytes, 232);
    binding.selected_root = field<48>(bytes, 296);
    binding.coins = integer<std::uint64_t>(bytes, 344);
    binding.transaction_ids = integer<std::uint64_t>(bytes, 352);
    binding.entries = field<48>(bytes, 360);
    binding.arrival_root = field<48>(bytes, 408);
    binding.active = field<48>(bytes, 456);
    result.nodes = integer<std::uint64_t>(bytes, 504);
    result.frame_bytes = integer<std::uint64_t>(bytes, 512);
    header_shape(result);
    return result;
}
MetadataShadowReport export_metadata_shadow(const std::filesystem::path& path,
    const MetadataShadowBinding& expected, const MetadataShadowSession& source,
    const MetadataShadowLimits& limits, bool synchronize) {
    source_binding(expected, source, limits);
    Spool spool;
    MetadataShadowHeader header{expected, 0, 0};
    source.visit_nodes([&](const Hash& id, std::span<const Byte> bytes) {
        canonical_node(id, bytes);
        if (spool.contains(id, bytes)) return;
        header.nodes = add(header.nodes, 1);
        header.frame_bytes = add(header.frame_bytes, add(FRAME_PREFIX_BYTES, bytes.size()));
        allowance(header, limits);
        spool.insert(id, bytes);
    });
    spool.finish();
    allowance(header, limits);
    authenticate_and_compare(spool, header, source);
    Stream output(path, true, synchronize);
    output.write(encode_metadata_shadow_header(header));
    Hash previous{};
    MetadataShadowReport written;
    spool.sorted([&](const Hash& id, std::span<const Byte> bytes) {
        if (written.nodes != 0 && !(previous < id)) invalid("metadata shadow export order differs");
        std::array<Byte, FRAME_PREFIX_BYTES> prefix{};
        put_bytes(prefix, 0, id);
        put_integer<std::uint32_t>(prefix, Hash{}.size(), static_cast<std::uint32_t>(bytes.size()));
        output.write(prefix);
        output.write(bytes);
        previous = id;
        written.nodes = add(written.nodes, 1);
        written.frame_bytes = add(written.frame_bytes, add(FRAME_PREFIX_BYTES, bytes.size()));
    });
    if (written.nodes != header.nodes || written.frame_bytes != header.frame_bytes)
        invalid("metadata shadow export count changed");
    output.flush();
    if (output.size() != add(METADATA_SHADOW_HEADER_BYTES, header.frame_bytes))
        invalid("metadata shadow output length differs");
    spool.close();
    if (synchronize) output.sync();
    output.close();
    if (synchronize) output.sync_directory();
    return written;
}
void write_restart_cache_descriptor_file(const std::filesystem::path& path,
                                         const RestartCacheDescriptorBytes& bytes) {
    (void)decode_restart_cache_descriptor(bytes);
    Stream output(path, true, true);
    output.write(bytes);
    output.flush();
    if (output.size() != bytes.size()) invalid("restart cache descriptor output length differs");
    output.sync();
    output.close();
    output.sync_directory();
}
MetadataShadowHeader read_metadata_shadow(const std::filesystem::path& path,
    const MetadataShadowBinding& expected, const MetadataShadowLimits& limits,
    const std::function<void(const Hash&, std::span<const Byte>)>& consume) {
    (void)binding_bound(expected);
    if (limits.max_nodes == 0 || limits.max_file_bytes < METADATA_SHADOW_HEADER_BYTES + MIN_FRAME_BYTES)
        invalid("metadata shadow caller limits permit no artifact");
    Stream input(path, false);
    const auto actual_bytes = input.size();
    if (actual_bytes < METADATA_SHADOW_HEADER_BYTES || actual_bytes > limits.max_file_bytes)
        invalid("metadata shadow file length exceeds its limits");
    MetadataShadowHeaderBytes encoded{};
    input.read(encoded);
    const auto header = decode_metadata_shadow_header(encoded);
    if (header.binding != expected) invalid("metadata shadow captured binding differs");
    allowance(header, limits);
    if (actual_bytes != add(METADATA_SHADOW_HEADER_BYTES, header.frame_bytes))
        invalid("metadata shadow file length differs from header");
    Hash previous{};
    std::uint64_t consumed = 0;
    for (std::uint64_t index = 0; index < header.nodes; ++index) {
        std::array<Byte, FRAME_PREFIX_BYTES> prefix{};
        input.read(prefix);
        const auto id = field<48>(prefix, 0);
        const auto length = integer<std::uint32_t>(prefix, Hash{}.size());
        if (is_zero(id) || (index != 0 && !(previous < id)))
            invalid("metadata shadow frames are not strictly ordered unique hashes");
        if (length != tree::ORDERED_BYTES && length != tree::BRANCH_BYTES && length != tree::LEAF_BYTES)
            invalid("metadata shadow node frame length is invalid");
        consumed = add(consumed, add(FRAME_PREFIX_BYTES, length));
        if (consumed > header.frame_bytes) invalid("metadata shadow frames exceed their declared bytes");
        std::array<Byte, tree::LEAF_BYTES> node{};
        const auto bytes = std::span<Byte>(node).first(length);
        input.read(bytes);
        canonical_node(id, bytes);
        consume(id, bytes);
        previous = id;
    }
    if (consumed != header.frame_bytes) invalid("metadata shadow frame byte count differs");
    input.end();
    if (input.size() != actual_bytes) invalid("metadata shadow input length changed");
    input.close();
    return header;
}
MetadataShadowReport compare_metadata_shadow(const std::filesystem::path& path,
    const MetadataShadowBinding& expected, const MetadataShadowSession& source,
    const MetadataShadowLimits& limits) {
    source_binding(expected, source, limits);
    std::optional<Spool> spool;
    const auto header = read_metadata_shadow(path, expected, limits,
        [&](const Hash& id, std::span<const Byte> bytes) {
            if (!spool) spool.emplace();
            spool->insert(id, bytes);
        });
    if (!spool) invalid("metadata shadow contains no nodes");
    spool->finish();
    authenticate_and_compare(*spool, header, source);
    spool->close();
    return {header.nodes, header.frame_bytes};
}
} // namespace cupid::detail
