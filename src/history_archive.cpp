// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/history_archive.hpp"
#include "cupid/crypto.hpp"
#include "chainstate_codec.hpp"
#include <openssl/rand.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <memory>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#ifdef __linux__
#include <linux/fs.h>
#include <sys/syscall.h>
#endif
#ifdef CUPID_HISTORY_ARCHIVE_TESTING
#include "history_archive_hooks.hpp"
#endif

namespace cupid {
#ifdef CUPID_HISTORY_ARCHIVE_TESTING
namespace history_archive_testing {
namespace { void (*event_hook)(Event) = nullptr; }
void set_event_hook(void (*hook)(Event)) { event_hook = hook; }
void event(Event point) { if (event_hook) event_hook(point); }
}
#define ARCHIVE_EVENT(point) history_archive_testing::event(history_archive_testing::Event::point)
#else
#define ARCHIVE_EVENT(point) static_cast<void>(0)
#endif

namespace {
namespace fs = std::filesystem;
constexpr std::array<Byte, 8> MAGIC{'C','U','P','H','I','S','0','1'};
constexpr std::array<Byte, 8> END{'C','U','P','H','E','N','D','1'};
constexpr std::size_t HEADER_BYTES = 8 + 48 + 48 + 8 + 48 + 64;
constexpr std::size_t PREFIX_BYTES = 4 + 48;
constexpr std::size_t FOOTER_BYTES = 8 + 48;
constexpr std::size_t MIN_BODY_BYTES = BLOCK_HEADER_BYTES + 4;

[[noreturn]] void io_error(const char* action) {
    throw Error(std::string(action) + ": " + std::strerror(errno));
}
class Descriptor {
public:
    explicit Descriptor(int value) : value_(value) {}
    ~Descriptor() { if (value_ >= 0) ::close(value_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    int get() const { return value_; }
    void close_checked() {
        const auto value = std::exchange(value_, -1);
        if (::close(value) != 0) io_error("close history archive");
    }
private:
    int value_;
};
void write_exact(int fd, std::span<const Byte> bytes) {
    while (!bytes.empty()) {
        const auto count = ::write(fd, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) io_error("write history archive");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}
void read_exact(int fd, std::span<Byte> bytes) {
    while (!bytes.empty()) {
        const auto count = ::read(fd, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) io_error("read history archive");
        if (count == 0) throw Error("truncated history archive");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}
std::uint64_t regular_size(int fd) {
    struct stat info{};
    if (::fstat(fd, &info) != 0) io_error("inspect history archive");
    if (!S_ISREG(info.st_mode) || info.st_size < 0)
        throw Error("history archive must be a regular file");
    return static_cast<std::uint64_t>(info.st_size);
}
void require_eof(int fd) {
    Byte extra{};
    for (;;) {
        const auto count = ::read(fd, &extra, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) io_error("read history archive end");
        if (count != 0) throw Error("trailing history archive bytes");
        return;
    }
}
void sync_archive(int fd) {
#ifdef __APPLE__
    if (::fcntl(fd, F_FULLFSYNC, 0) != 0) io_error("flush history archive");
#else
    if (::fsync(fd) != 0) io_error("sync history archive");
#endif
}
std::string temporary_name() {
    std::array<Byte, 16> random{};
    if (RAND_bytes(random.data(), static_cast<int>(random.size())) != 1)
        throw Error("cannot generate history staging name");
    return ".cupid-history-" + hex(random) + ".partial";
}

bool same_directory(const struct stat& expected, const struct stat& actual) {
    return S_ISDIR(expected.st_mode) && S_ISDIR(actual.st_mode) &&
        expected.st_dev == actual.st_dev && expected.st_ino == actual.st_ino;
}

struct CloseDirectoryStream {
    void operator()(DIR* stream) const noexcept { (void)::closedir(stream); }
};

/** Walk only inside an opened staging directory. Never follow a symlink or
 * resolve the absolute staging path during recursive cleanup. The operator
 * must keep the contents private and stable until the operation ends. */
void discard_contents(int directory) {
    const auto scan = ::openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (scan < 0) io_error("open history staging directory for cleanup");
    auto* opened = ::fdopendir(scan);
    if (!opened) {
        const auto saved = errno;
        ::close(scan);
        errno = saved;
        io_error("scan history staging directory");
    }
    const std::unique_ptr<DIR, CloseDirectoryStream> stream(opened);
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(stream.get());
        if (!entry) {
            if (errno) io_error("read history staging directory");
            break;
        }
        const std::string_view name(entry->d_name);
        if (name == "." || name == "..") continue;
        struct stat info{};
        if (::fstatat(directory, entry->d_name, &info, AT_SYMLINK_NOFOLLOW) != 0)
            io_error("inspect history staging entry");
        if (S_ISDIR(info.st_mode)) {
            Descriptor child(::openat(directory, entry->d_name,
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            struct stat actual{};
            if (child.get() < 0 || ::fstat(child.get(), &actual) != 0 || !same_directory(info, actual))
                throw Error("history staging entry changed before cleanup");
            discard_contents(child.get());
            if (::fstatat(directory, entry->d_name, &actual, AT_SYMLINK_NOFOLLOW) != 0 ||
                !same_directory(info, actual))
                throw Error("history staging entry changed during cleanup");
            if (::unlinkat(directory, entry->d_name, AT_REMOVEDIR) != 0)
                io_error("remove history staging subdirectory");
        } else if (::unlinkat(directory, entry->d_name, 0) != 0) {
            io_error("remove history staging entry");
        }
    }
}

/** Owned destination parent and a single fresh sibling staging name.
 * The caller controls the parent. Neither existing files nor empty directories
 * are replaced. After an acknowledged rename, cleanup never removes the final
 * name, including when the subsequent parent sync fails.
 */
class Destination {
public:
    explicit Destination(const fs::path& destination)
        : parent_(fs::absolute(destination.parent_path().empty() ? fs::path(".") :
                              destination.parent_path())),
          final_(destination.filename().string()), temporary_(temporary_name()),
          stage_(parent_ / temporary_),
          directory_(::open(parent_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {
        if (final_.empty() || final_ == "." || final_ == "..")
            throw Error("invalid history destination name");
        if (directory_.get() < 0) io_error("open history destination parent");
        struct stat info{};
        if (::fstat(directory_.get(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0022) != 0)
            throw Error("history destination parent must be owner-controlled");
        if (::fstatat(directory_.get(), final_.c_str(), &info, AT_SYMLINK_NOFOLLOW) == 0)
            throw Error("history destination already exists");
        if (errno != ENOENT) io_error("inspect history destination");
    }
    ~Destination() {
        if (!staged_) return;
        if (directory_stage_) {
            // Failure to clean up an unpublished staging directory must not
            // obscure the original error or affect the intended final name.
            try {
                remove_owned_directory();
            } catch (...) {}
        } else {
            (void)::unlinkat(directory_.get(), temporary_.c_str(), 0);
        }
    }
    Destination(const Destination&) = delete;
    Destination& operator=(const Destination&) = delete;
    int create_file() {
        const auto fd = ::openat(directory_.get(), temporary_.c_str(),
                                 O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) io_error("create staged history archive");
        staged_ = true;
        if (::fchmod(fd, 0600) != 0) {
            const auto saved = errno;
            ::close(fd);
            errno = saved;
            io_error("restrict history archive permissions");
        }
        return fd;
    }
    void create_directory() {
        if (::mkdirat(directory_.get(), temporary_.c_str(), 0700) != 0)
            io_error("create history restore staging directory");
        staged_ = directory_stage_ = true;
        if (::fstatat(directory_.get(), temporary_.c_str(), &stage_identity_, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISDIR(stage_identity_.st_mode))
            throw Error("cannot identify history staging directory");
        stage_directory_.emplace(::openat(directory_.get(), temporary_.c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat actual{};
        if (stage_directory_->get() < 0 || ::fstat(stage_directory_->get(), &actual) != 0 ||
            !same_directory(stage_identity_, actual))
            throw Error("cannot retain history staging directory identity");
        stage_identified_ = true;
    }
    const fs::path& stage() const { return stage_; }
    /** Close all users of the directory before discarding it. Report cleanup
     * failure on success; the destructor still attempts cleanup on exceptions. */
    void discard_directory() {
        if (!staged_ || !directory_stage_) throw Error("missing history staging directory");
        require_stable_directory_path();
        remove_owned_directory();
    }
    void publish() {
        if (!staged_) throw Error("missing history staging object");
        if (directory_stage_) {
            require_stable_directory_path();
            Descriptor staged_directory(::openat(directory_.get(), temporary_.c_str(),
                O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
            struct stat actual{};
            if (staged_directory.get() < 0 || ::fstat(staged_directory.get(), &actual) != 0 ||
                !same_directory(stage_identity_, actual))
                throw Error("history staging directory changed before publication");
            if (::fsync(staged_directory.get()) != 0)
                io_error("sync history restore directory");
        }
        ARCHIVE_EVENT(before_publish);
#if defined(__linux__) && defined(SYS_renameat2)
        if (::syscall(SYS_renameat2, directory_.get(), temporary_.c_str(),
                      directory_.get(), final_.c_str(), RENAME_NOREPLACE) != 0)
            io_error("exclusively publish history");
#elif defined(__APPLE__)
        if (::renameatx_np(directory_.get(), temporary_.c_str(),
                           directory_.get(), final_.c_str(), RENAME_EXCL) != 0)
            io_error("exclusively publish history");
#else
        throw Error("history publication requires an exclusive rename filesystem");
#endif
        staged_ = false;
        ARCHIVE_EVENT(after_publish);
        if (::fsync(directory_.get()) != 0)
            io_error("history published but parent sync failed; inspect the destination");
    }
private:
    void require_stable_directory_path() const {
        struct stat actual{};
        if (!stage_identified_ || ::lstat(stage_.c_str(), &actual) != 0 ||
            !same_directory(stage_identity_, actual))
            throw Error("history staging directory changed before completion");
    }
    void remove_owned_directory() {
        if (!stage_identified_) throw Error("history staging directory identity is unavailable");
        Descriptor owned(::openat(directory_.get(), temporary_.c_str(),
            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat actual{};
        if (owned.get() < 0 || ::fstat(owned.get(), &actual) != 0 ||
            !same_directory(stage_identity_, actual))
            throw Error("history staging directory changed before cleanup");
        discard_contents(owned.get());
        if (::fstatat(directory_.get(), temporary_.c_str(), &actual, AT_SYMLINK_NOFOLLOW) != 0 ||
            !same_directory(stage_identity_, actual))
            throw Error("history staging directory changed during cleanup");
        if (::unlinkat(directory_.get(), temporary_.c_str(), AT_REMOVEDIR) != 0)
            io_error("remove history staging directory");
        staged_ = false;
    }
    fs::path parent_;
    std::string final_;
    std::string temporary_;
    fs::path stage_;
    Descriptor directory_;
    // Hold the original directory open so its inode cannot be recycled.
    std::optional<Descriptor> stage_directory_;
    struct stat stage_identity_{};
    bool stage_identified_ = false;
    bool staged_ = false;
    bool directory_stage_ = false;
};

template<class T> void append_integer(Bytes& bytes, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
std::uint64_t integer(std::span<const Byte> bytes) {
    std::uint64_t result = 0;
    for (std::size_t i = 0; i < bytes.size(); ++i)
        result |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
    return result;
}
template<std::size_t N> std::array<Byte, N> take(std::span<const Byte>& bytes) {
    if (bytes.size() < N) throw Error("truncated history archive field");
    std::array<Byte, N> result{};
    std::copy_n(bytes.begin(), N, result.begin());
    bytes = bytes.subspan(N);
    return result;
}
void append(Bytes& bytes, std::span<const Byte> value) {
    bytes.insert(bytes.end(), value.begin(), value.end());
}
Hash parameter_hash(const ConsensusParams& params) {
    return tagged_hash("CupidCoin/history-parameters/v1", chainstate_codec::parameters(params));
}
HistoryArchiveReport describe(const Chain& chain) {
    HistoryArchiveReport result;
    result.genesis = chain.genesis_id();
    result.parameter_hash = parameter_hash(chain.params());
    result.tip = chain.tip();
    result.work = chain.work();
    result.block_records = chain.arrival_count();
    return result;
}
Bytes header_bytes(const HistoryArchiveReport& report) {
    Bytes bytes(MAGIC.begin(), MAGIC.end());
    append(bytes, report.genesis);
    append(bytes, report.parameter_hash);
    append_integer(bytes, report.block_records);
    append(bytes, report.tip);
    append(bytes, report.work);
    return bytes;
}
void check_selected(const Chain& chain, const HistoryArchiveReport& report) {
    if (chain.genesis_id() != report.genesis || chain.tip() != report.tip ||
        chain.work() != report.work || chain.arrival_count() != report.block_records)
        throw Error("history archive selected state or record count disagrees with replay");
}

/** Compare all derived records across the closed-store boundary without
 * keeping a second resident ledger. This is internal readback accounting,
 * separate from the archive's versioned canonical body commitment.
 */
template<class VisitSelected>
Hash derived_state_digest(const Chain& chain, VisitSelected&& visit_selected) {
    auto digest = tagged_hash("CupidCoin/history-derived-header/v1", header_bytes(describe(chain)));
    chain.visit_arrivals([&](const Hash& id) {
        const auto& entry = chain.entry(id);
        const auto undo = chainstate_codec::delta(*chain.delta(id));
        digest = tagged_hash_parts("CupidCoin/history-derived-block/v1",
                                   {digest, id, entry.work, entry.body_hash, undo});
    });
    const auto add_coin = [&](const OutPoint& point, const Coin& coin) {
        const auto key = chainstate_codec::outpoint(point);
        const auto value = chainstate_codec::coin(coin);
        digest = tagged_hash_parts("CupidCoin/history-derived-coin/v1", {digest, key, value});
    };
    const auto add_transaction = [&](const Hash& id) {
        digest = tagged_hash_parts("CupidCoin/history-derived-transaction/v1", {digest, id});
    };
    if (chain.disk_selected()) {
        if (visit_selected(add_coin, add_transaction) != chain.selected_counts())
            throw Error("restored selected-state counts disagree");
    } else {
        for (const auto& [point, coin] : chain.ledger().coins) add_coin(point, coin);
        for (const auto& id : chain.ledger().transaction_ids) add_transaction(id);
    }
    return digest;
}
Bytes record_prefix(std::span<const Byte> body) {
    if (body.size() < MIN_BODY_BYTES || body.size() > MAX_BLOCK_BYTES)
        throw Error("history archive body exceeds canonical bounds");
    Bytes prefix;
    append_integer(prefix, static_cast<std::uint32_t>(body.size()));
    append(prefix, block_body_checksum(body));
    return prefix;
}
void add_record(HistoryArchiveReport& report, std::span<const Byte> prefix,
                std::uint64_t body_size) {
    report.commitment = tagged_hash_parts("CupidCoin/history-record/v1", {report.commitment, prefix});
    report.body_bytes += body_size;
    report.largest_body_bytes = std::max(report.largest_body_bytes, body_size);
    report.archive_bytes += PREFIX_BYTES + body_size;
}

/** Visit a Node's actual retained canonical bodies in exact acceptance order.
 * With no destination descriptor this computes the same identity for readback.
 */
template<class ReadBlock>
HistoryArchiveReport stream_chain(const Chain& chain, ReadBlock&& read, int fd = -1) {
    auto report = describe(chain);
    const auto header = header_bytes(report);
    report.commitment = tagged_hash("CupidCoin/history-header/v1", header);
    report.archive_bytes = HEADER_BYTES + FOOTER_BYTES;
    if (fd >= 0) write_exact(fd, header);
    chain.visit_arrivals([&](const Hash& id) {
        const auto body = encode_block(read(id));
        const auto prefix = record_prefix(body);
        add_record(report, prefix, body.size());
        if (fd >= 0) {
            write_exact(fd, prefix);
            write_exact(fd, body);
            ARCHIVE_EVENT(archive_written);
        }
    });
    if (fd >= 0) {
        write_exact(fd, END);
        write_exact(fd, report.commitment);
    }
    return report;
}

HistoryArchiveReport read_archive_header(int fd, const ConsensusParams& params, std::uint64_t size) {
    if (size < HEADER_BYTES + FOOTER_BYTES) throw Error("truncated history archive");
    std::array<Byte, HEADER_BYTES> header{};
    read_exact(fd, header);
    std::span<const Byte> fields(header);
    if (take<8>(fields) != MAGIC) throw Error("unknown history archive version");
    HistoryArchiveReport report;
    report.genesis = take<48>(fields);
    report.parameter_hash = take<48>(fields);
    report.block_records = integer(take<8>(fields));
    report.tip = take<48>(fields);
    report.work = take<64>(fields);
    if (report.genesis != block_id(genesis_block(params).header) ||
        report.parameter_hash != parameter_hash(params))
        throw Error("history archive belongs to different consensus parameters");
    // Physical file length bounds an untrusted record count, without restricting
    // the number of valid historical blocks that can fit in an archive.
    if (report.block_records > (size - HEADER_BYTES - FOOTER_BYTES) /
                                   (PREFIX_BYTES + MIN_BODY_BYTES))
        throw Error("history archive record count exceeds file length");
    report.commitment = tagged_hash("CupidCoin/history-header/v1", header);
    report.archive_bytes = HEADER_BYTES + FOOTER_BYTES;
    return report;
}

struct ArchiveRecord {
    std::array<Byte, PREFIX_BYTES> prefix{};
    std::uint64_t length = 0;
    Hash body_hash{};
    Block block;
};

ArchiveRecord read_archive_record(int fd, std::uint64_t remaining, const Hash* expected = nullptr) {
    ArchiveRecord record;
    if (remaining < PREFIX_BYTES) throw Error("truncated history archive record");
    read_exact(fd, record.prefix);
    record.length = integer(std::span<const Byte>(record.prefix).first(4));
    if (record.length < MIN_BODY_BYTES || record.length > MAX_BLOCK_BYTES ||
        record.length > remaining - PREFIX_BYTES)
        throw Error("history archive body length is invalid");
    if (expected && !std::equal(expected->begin(), expected->end(), record.prefix.begin() + 4))
        throw Error("history archive body differs from independently retained checksum");
    Bytes body(static_cast<std::size_t>(record.length));
    read_exact(fd, body);
    record.body_hash = block_body_checksum(body);
    if (!std::equal(record.body_hash.begin(), record.body_hash.end(), record.prefix.begin() + 4))
        throw Error("history archive body checksum failed");
    record.block = decode_block(body);
    if (encode_block(record.block) != body) throw Error("noncanonical history archive body");
    return record;
}

/** Strict parser; the supplied replay owns its consensus state and consumes
 * each complete canonical block synchronously. Never recover/truncate a tail.
 */
template<class Consume>
HistoryArchiveReport read_archive(int fd, const ConsensusParams& params, Consume&& consume,
                                  std::optional<Hash> expected) {
    const auto size = regular_size(fd);
    auto report = read_archive_header(fd, params, size);
    for (std::uint64_t i = 0; i < report.block_records; ++i) {
        const auto record = read_archive_record(fd, size - report.archive_bytes);
        consume(record.block, report.archive_bytes - FOOTER_BYTES, record.body_hash);
        add_record(report, record.prefix, record.length);
    }
    std::array<Byte, FOOTER_BYTES> footer{};
    read_exact(fd, footer);
    std::span<const Byte> trailer(footer);
    if (take<8>(trailer) != END || take<48>(trailer) != report.commitment)
        throw Error("history archive final commitment failed");
    require_eof(fd);
    if (report.archive_bytes != size || regular_size(fd) != size)
        throw Error("history archive size changed or is inconsistent");
    if (expected && report.commitment != *expected)
        throw Error("history archive differs from expected export commitment");
    return report;
}
void require_added(const ChainChange& change) {
    if (!change.added) throw Error("duplicate history archive block");
}
int open_archive(const fs::path& archive) {
    const auto fd = ::open(archive.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) io_error("open history archive");
    return fd;
}
void stream_bound_bodies(Descriptor& file, const ConsensusParams& params, const Hash& expected,
                         const Chainstate::BodyConsumer& consume) {
    read_archive(file.get(), params, [&](const Block& block, std::uint64_t, const Hash& checksum) {
        consume(block, checksum);
    }, expected);
    file.close_checked();
}
template<class ReadBlock>
HistoryArchiveReport export_chain(const Chain& source, ReadBlock&& read, const fs::path& archive,
                                  const Node* node = nullptr) {
    Destination destination(archive);
    Descriptor file(destination.create_file());
    const auto written = stream_chain(source, read, file.get());
    sync_archive(file.get());
    if (::lseek(file.get(), 0, SEEK_SET) < 0) io_error("rewind staged history archive");
    Chain replay(source.params());
    const auto checked = read_archive(file.get(), replay.params(), [&](const Block& block, std::uint64_t, const Hash&) {
        const auto id = block_id(block.header);
        require_added(replay.add(block, std::max(unix_time(), block.header.timestamp)));
        const auto& original = source.entry(id);
        const auto& verified = replay.entry(id);
        if (original.body_hash != verified.body_hash || original.work != verified.work ||
            *source.delta(id) != *replay.delta(id) || encode_header(original.header) != encode_header(verified.header))
            throw Error("history archive replay disagrees with source block index");
    }, written.commitment);
    check_selected(replay, checked);
    if (checked != written || !replay.same_arrivals(source))
        throw Error("history archive replay disagrees with source ledger or history");
    if (source.disk_selected()) {
        if (!node) throw Error("disk-selected archive export requires the owning node");
        node->compare_replayed_state(replay);
    } else if (replay.ledger() != source.ledger())
        throw Error("history archive replay disagrees with source ledger or history");
    file.close_checked();
    destination.publish();
    return checked;
}
} // namespace

HistoryArchiveReport export_history_archive(const Node& source, const fs::path& archive) {
    return export_chain(source.chain(), [&](const Hash& id) { return source.block(id); }, archive, &source);
}

HistoryArchiveReport export_history_archive(const fs::path& source, const ConsensusParams& params,
                                            const fs::path& archive) {
    for (const auto* name : {"blocks.log", "chainstate.required", "chainstate.sqlite"}) {
        if (!fs::is_regular_file(fs::symlink_status(source / name)))
            throw Error("export requires an existing initialized chainstate");
    }
    Chain chain(params);
    BlockLog legacy(source, chain.genesis_id(), params.network);
    Chainstate store(source, params);
    store.load(chain, legacy, ChainstateMode::normal);
    if (!store.loaded_cache()) throw Error("export requires a completed cached chainstate");
    return export_chain(chain, [&](const Hash& id) {
        return store.read_block(id, chain.entry(id).body_hash);
    }, archive);
}

namespace {
template<class Accept>
HistoryArchiveReport replay_archive(int fd, Chain& replay, Accept&& accept,
    std::optional<Hash> expected, const std::function<void(const HistoryArchiveLocation&)>& visit) {
    const auto report = read_archive(fd, replay.params(), [&](const Block& block, std::uint64_t offset, const Hash& body_hash) {
        require_added(accept(block, std::max(unix_time(), block.header.timestamp)));
        if (visit) visit(HistoryArchiveLocation{offset, block_id(block.header), body_hash});
    }, expected);
    check_selected(replay, report);
    return report;
}

void add_audit_amount(Amount& total, Amount amount) {
    if (amount > MAX_MONEY - total) throw Error("Supply audit total exceeds the money range");
    total += amount;
}

template<class VisitCoins>
void reconcile_selected_supply(const Chain& chain, VisitCoins&& visit_coins, HistorySupplyAudit& audit) {
    audit.selected_height = chain.tip_header().height;
    for (std::uint64_t height = 0; height < audit.selected_height;) {
        ++height;
        const auto delta = chain.delta(chain.active_id(height));
        Amount spent = 0, regular_outputs = 0, reward = 0;
        for (const auto& [point, coin] : delta->spent) {
            (void)point;
            add_audit_amount(spent, coin.output.amount);
        }
        for (const auto& [point, coin] : delta->created) {
            (void)point;
            add_audit_amount(coin.coinbase ? reward : regular_outputs, coin.output.amount);
        }
        // Output/input pairs within a block cancel from its net delta.
        if (regular_outputs > spent) throw Error("Supply audit found more regular outputs than spent value");
        const auto permitted_subsidy = subsidy(height, chain.params());
        Amount permitted_reward = permitted_subsidy;
        add_audit_amount(permitted_reward, spent - regular_outputs);
        if (reward > permitted_reward) throw Error("Supply audit found a coinbase above the permitted reward");
        add_audit_amount(audit.scheduled_subsidy, permitted_subsidy);
        add_audit_amount(audit.unclaimed_reward, permitted_reward - reward);
        if (audit.unclaimed_reward > audit.scheduled_subsidy)
            throw Error("Supply audit found a negative selected supply");
    }

    visit_coins([&](const OutPoint&, const Coin& coin) {
        add_audit_amount(audit.utxo_value, coin.output.amount);
        ++audit.utxos;
    });
    if (audit.utxo_value != audit.scheduled_subsidy - audit.unclaimed_reward)
        throw Error("Supply audit does not reconcile with the selected UTXO set");
}

HistoryArchiveReport verify_archive(const fs::path& archive, const ConsensusParams& params,
    std::optional<Hash> expected, const std::function<void(const HistoryArchiveLocation&)>& visit) {
    Descriptor file(open_archive(archive));
    Chain replay(params);
    return replay_archive(file.get(), replay, [&](const Block& block, std::uint64_t now) {
        return replay.add(block, now);
    }, expected, visit);
}

// Activate v3 with only genesis present before opening the indexed mode.
// This never imports a ledger, cache, or restart anchor from the source.
void activate_disk_archive_store(const fs::path& directory, const ConsensusParams& params) {
    Chain genesis(params);
    BlockLog legacy(directory, genesis.genesis_id(), params.network);
    Chainstate store(directory, params);
    store.load(genesis, legacy, ChainstateMode::persistent_branches);
}

void require_disk_archive_store(const Chain& chain, const Chainstate& store) {
    if (!chain.disk_selected() || !chain.indexed_metadata() || !store.persistent_branches())
        throw Error("history replay requires authenticated indexed state");
}

HistoryArchiveReport replay_disk_archive(int fd, const ConsensusParams& params,
    const fs::path& workspace_parent, std::optional<Hash> expected,
    const std::function<void(const HistoryArchiveLocation&)>& visit,
    const std::function<void(const Chain&, const Chainstate&)>& finish = {}) {
    (void)read_archive_header(fd, params, regular_size(fd));
    if (::lseek(fd, 0, SEEK_SET) < 0) io_error("rewind history archive header");
    // Reuse exclusive directory staging and cleanup, but never publish a name.
    Destination workspace(workspace_parent / temporary_name());
    workspace.create_directory();
    activate_disk_archive_store(workspace.stage(), params);
    // Activate v3 while history is empty, then construct the disk-selected
    // representation before accepting any archive block. No anchor is used.
    HistoryArchiveReport report;
    {
        Chain replay(params);
        BlockLog legacy(workspace.stage(), replay.genesis_id(), params.network);
        Chainstate store(workspace.stage(), params);
        store.load(replay, legacy, ChainstateMode::indexed_metadata, std::nullopt, true);
        require_disk_archive_store(replay, store);
        report = replay_archive(fd, replay, [&](const Block& block, std::uint64_t now) {
            return store.accept_block(replay, block, now);
        }, expected, visit);
        if (finish) finish(replay, store);
        store.require_usable();
    }
    workspace.discard_directory();
    return report;
}

HistoryArchiveReport verify_archive_disk(const fs::path& archive, const ConsensusParams& params,
    const fs::path& workspace_parent, std::optional<Hash> expected,
    const std::function<void(const HistoryArchiveLocation&)>& visit) {
    Descriptor file(open_archive(archive));
    return replay_disk_archive(file.get(), params, workspace_parent, expected, visit);
}
} // namespace

HistoryArchiveReport export_history_archive_disk(const fs::path& source, const ConsensusParams& params,
    const fs::path& archive, const fs::path& workspace_parent) {
    for (const auto* name : {"blocks.log", "chainstate.required", "chainstate.sqlite"}) {
        if (!fs::is_regular_file(fs::symlink_status(source / name)))
            throw Error("export requires an existing initialized chainstate");
    }
    Chain chain(params);
    BlockLog legacy(source, chain.genesis_id(), params.network);
    Chainstate store(source, params);
    store.load(chain, legacy, ChainstateMode::indexed_metadata, std::nullopt, true);
    if (!store.loaded_cache()) throw Error("export requires a completed cached chainstate");
    require_disk_archive_store(chain, store);
    Destination destination(archive);
    Descriptor file(destination.create_file());
    const auto written = stream_chain(chain, [&](const Hash& id) {
        return store.read_block(id, chain.entry(id).body_hash);
    }, file.get());
    sync_archive(file.get());
    if (::lseek(file.get(), 0, SEEK_SET) < 0) io_error("rewind staged history archive");
    const auto derived = derived_state_digest(chain, [&](const auto& coins, const auto& history) {
        return store.visit_selected_state(chain, coins, history);
    });
    const auto source_anchor = store.restart_anchor(chain);
    const auto checked = replay_disk_archive(file.get(), params, workspace_parent, written.commitment, {},
        [&](const Chain& replay, const Chainstate& replay_store) {
            if (!replay.same_arrivals(chain) || replay_store.restart_anchor(replay) != source_anchor ||
                derived_state_digest(replay, [&](const auto& coins, const auto& history) {
                    return replay_store.visit_selected_state(replay, coins, history);
                }) != derived)
                throw Error("history archive replay disagrees with source ledger or history");
        });
    if (checked != written) throw Error("history archive replay disagrees with source archive");
    store.require_usable();
    file.close_checked();
    destination.publish();
    return checked;
}

HistoryArchiveReport verify_history_archive(const fs::path& archive, const ConsensusParams& params,
                                            std::optional<Hash> expected) {
    return verify_archive(archive, params, expected, {});
}

HistoryArchiveReport verify_history_archive_disk(const fs::path& archive, const ConsensusParams& params,
    const fs::path& workspace_parent, std::optional<Hash> expected) {
    return verify_archive_disk(archive, params, workspace_parent, expected, {});
}

HistorySupplyAudit audit_history_supply(const fs::path& archive, const ConsensusParams& params,
    const Hash& expected, const std::optional<fs::path>& workspace_parent) {
    Descriptor file(open_archive(archive));
    HistorySupplyAudit audit;
    if (workspace_parent) {
        audit.history = replay_disk_archive(file.get(), params, *workspace_parent, expected, {},
            [&](const Chain& chain, const Chainstate& store) {
                reconcile_selected_supply(chain, [&](const auto& coins) {
                    store.visit_selected_state(chain, coins, {});
                }, audit);
            });
    } else {
        Chain chain(params);
        audit.history = replay_archive(file.get(), chain, [&](const Block& block, std::uint64_t now) {
            return chain.add(block, now);
        }, expected, {});
        reconcile_selected_supply(chain, [&](const auto& coins) {
            for (const auto& [point, coin] : chain.ledger().coins) coins(point, coin);
        }, audit);
    }
    return audit;
}

HistoryArchiveReport verify_history_archive_locations(const fs::path& archive,
    const ConsensusParams& params, const Hash& expected,
    const std::function<void(const HistoryArchiveLocation&)>& visit) {
    return verify_archive(archive, params, expected, visit);
}

HistoryArchiveReport verify_history_archive_locations_disk(const fs::path& archive,
    const ConsensusParams& params, const fs::path& workspace_parent,
    const Hash& expected, const std::function<void(const HistoryArchiveLocation&)>& visit) {
    return verify_archive_disk(archive, params, workspace_parent, expected, visit);
}

Block read_history_archive_body(const fs::path& archive, const ConsensusParams& params,
    std::uint64_t offset, const Hash& expected_id, const Hash& expected_body_hash) {
    Descriptor file(open_archive(archive));
    const auto size = regular_size(file.get());
    const auto report = read_archive_header(file.get(), params, size);
    // The file length came from off_t, so an offset inside it is representable
    // by lseek. Subtract only after checking the untrusted offset's range.
    if (report.block_records == 0 || expected_id == report.genesis ||
        offset < HEADER_BYTES || offset >= size - FOOTER_BYTES)
        throw Error("invalid history archive record offset or identity");
    if (::lseek(file.get(), static_cast<off_t>(offset), SEEK_SET) < 0)
        io_error("seek history archive record");
    auto record = read_archive_record(file.get(), size - FOOTER_BYTES - offset, &expected_body_hash);
    if (record.body_hash != expected_body_hash || block_id(record.block.header) != expected_id)
        throw Error("history archive body differs from independently retained identity");
    if (regular_size(file.get()) != size) throw Error("history archive size changed during recovery");
    return std::move(record.block);
}

std::uint64_t recover_history_archive_body(const fs::path& archive, const ConsensusParams& params,
    std::uint64_t offset, const Hash& expected_id, const Hash& expected_body_hash, const fs::path& target) {
    const auto body = encode_block(read_history_archive_body(archive, params, offset, expected_id, expected_body_hash));
    Destination destination(target);
    Descriptor file(destination.create_file());
    write_exact(file.get(), body);
    sync_archive(file.get());
    if (::lseek(file.get(), 0, SEEK_SET) < 0) io_error("rewind recovered history body");
    Bytes checked(body.size());
    read_exact(file.get(), checked);
    require_eof(file.get());
    if (checked != body) throw Error("recovered history body readback disagrees");
    file.close_checked();
    destination.publish();
    return body.size();
}

std::size_t omit_history_archive_bodies(const fs::path& archive, const fs::path& directory,
    const ConsensusParams& params, const Hash& expected, const RestartAnchor& anchor,
    std::span<const Hash> blocks) {
    Descriptor file(open_archive(archive));
    return Chainstate::omit_block_bodies(directory, params, anchor, blocks, [&](const auto& consume) {
        stream_bound_bodies(file, params, expected, consume);
    });
}

HistoryPruneReport prune_history_archive(const fs::path& archive, const fs::path& directory,
    const ConsensusParams& params, const Hash& expected, const RestartAnchor& anchor, std::uint64_t keep_recent) {
    Descriptor file(open_archive(archive));
    return Chainstate::prune_history(directory, params, anchor, keep_recent, [&](const auto& consume) {
        stream_bound_bodies(file, params, expected, consume);
    });
}

BranchRestoreReport restore_history_branch_nodes(const fs::path& archive, const fs::path& directory,
    const ConsensusParams& params, const Hash& expected, const RestartAnchor& anchor,
    const Hash& ancestor, const Hash& target) {
    Descriptor file(open_archive(archive));
    return Chainstate::restore_branch_nodes(directory, params, anchor, ancestor, target, [&](const auto& consume) {
        stream_bound_bodies(file, params, expected, consume);
    });
}

BranchPruneReport prune_history_branch_state(const fs::path& archive, const fs::path& directory,
    const ConsensusParams& params, const Hash& expected, const RestartAnchor& anchor,
    std::uint64_t keep_recent, std::uint64_t interval) {
    Descriptor file(open_archive(archive));
    return Chainstate::prune_branch_state(directory, params, anchor, keep_recent, interval, [&](const auto& consume) {
        stream_bound_bodies(file, params, expected, consume);
    });
}

std::uint64_t restore_history_archive_omissions(const fs::path& archive, const fs::path& directory,
                                              const ConsensusParams& params, const Hash& expected,
                                              HistoryRecoveryMode mode) {
    Descriptor file(open_archive(archive));
    return Chainstate::restore_omitted_bodies(directory, params, [&](const Chainstate::BodyConsumer& consume) {
        stream_bound_bodies(file, params, expected, consume);
    }, mode);
}

namespace {
HistoryArchiveReport restore_archive(const fs::path& archive, const fs::path& target,
    const ConsensusParams& params, const Hash& expected, bool disk) {
    Descriptor file(open_archive(archive));
    Destination destination(target);
    destination.create_directory();
    const auto mode = disk ? ChainstateMode::indexed_metadata : ChainstateMode::normal;
    if (disk) activate_disk_archive_store(destination.stage(), params);
    HistoryArchiveReport report;
    Hash derived{};
    {
        Chain chain(params);
        BlockLog legacy(destination.stage(), chain.genesis_id(), params.network);
        Chainstate store(destination.stage(), params);
        store.load(chain, legacy, mode, std::nullopt, disk);
        if (disk) require_disk_archive_store(chain, store);
        report = read_archive(file.get(), params, [&](const Block& block, std::uint64_t, const Hash&) {
            require_added(store.accept_block(chain, block, std::max(unix_time(), block.header.timestamp)));
            ARCHIVE_EVENT(restore_block_committed);
        }, expected);
        check_selected(chain, report);
        derived = derived_state_digest(chain, [&](const auto& coins, const auto& history) {
            return store.visit_selected_state(chain, coins, history);
        });
        store.require_usable();
    }
    ARCHIVE_EVENT(restore_replay_finished);
    // Reopen the closed store through normal integrity checks and compare the
    // actual persisted history, without retaining a second replay ledger.
    {
        Node restored(destination.stage(), params, mode, {}, unix_time, std::nullopt, disk);
        if (disk && (!restored.persistent_branches() || !restored.chain().disk_selected() ||
                     !restored.chain().indexed_metadata()))
            throw Error("restored store did not reopen in authenticated indexed mode");
        if (!restored.loaded_chainstate() || !restored.pending().empty() ||
            stream_chain(restored.chain(), [&](const Hash& id) { return restored.block(id); }) != report ||
            derived_state_digest(restored.chain(), [&](const auto& coins, const auto& history) {
                return restored.visit_selected_state(coins, history);
            }) != derived)
            throw Error("restored chainstate readback disagrees with verified history");
    }
    file.close_checked();
    destination.publish();
    return report;
}
} // namespace

HistoryArchiveReport restore_history_archive(const fs::path& archive, const fs::path& target,
                                             const ConsensusParams& params, const Hash& expected) {
    return restore_archive(archive, target, params, expected, false);
}

HistoryArchiveReport restore_history_archive_disk(const fs::path& archive, const fs::path& target,
    const ConsensusParams& params, const Hash& expected) {
    return restore_archive(archive, target, params, expected, true);
}
} // namespace cupid
