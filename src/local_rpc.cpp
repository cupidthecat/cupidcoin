// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/local_rpc.hpp"
#include "local_rpc_runtime.hpp"
#include "mining_ranges.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <new>
#include <openssl/rand.h>
#include <type_traits>
#include <utility>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace cupid {
namespace {
using Clock = std::chrono::steady_clock;
using Deadline = Clock::time_point;
using Milliseconds = std::chrono::milliseconds;
constexpr Byte legacy_version = 1, scoped_version = 2;
enum Operation : Byte { info = 1, balance = 2, pending = 3, utxos = 4, history = 5,
                        submit = 6, prepare = 7, prepare_multi = 8, observe_fee = 9,
                        prepare_batches = 10, mining_header = 11, mining_proof = 12, transaction_status = 13,
                        prepare_batches_rate = 14, estimate_fee = 15, mining_template = 16,
                        prepare_batches_economical = 17, collect_private_indexes = 18, first_receipts = 19,
                        payment_status = 20, mining_allocate = 21, mining_range_proof = 22,
                        replace_pending = 23, pending_payment_request = 24 };
constexpr Byte ok = 0, rejected = 1, history_unavailable = 2;
class RequestRejected : public Error {
public:
    using Error::Error;
};
constexpr auto max_history_entries = MAX_HISTORY_BLOCKS * (MAX_BLOCK_SIGNATURES + 1);
constexpr auto max_mining_request = 2 + sizeof(std::uint32_t) + 3 * Hash{}.size() + 2 * sizeof(std::uint64_t);
constexpr auto max_collection_reply = 3 + 2 * (1 + 7 * sizeof(std::uint64_t));
constexpr auto max_first_receipts_reply =
    3 + 2 * Hash{}.size() + (3 + MAX_WATCH_OWNERS) * sizeof(std::uint64_t);
constexpr auto mining_refresh = std::chrono::seconds(30);
constexpr auto scope_size = sizeof(std::uint32_t) + Hash{}.size();

bool mining_operation(Byte operation) noexcept {
    return operation == Operation::mining_header || operation == Operation::mining_proof ||
           operation == Operation::mining_template || operation == Operation::mining_allocate ||
           operation == Operation::mining_range_proof;
}

bool reads_confirmed_bodies(Byte operation) noexcept {
    return operation == Operation::history || operation == Operation::observe_fee ||
           operation == Operation::first_receipts || operation == Operation::pending_payment_request;
}

std::size_t mining_reply_limit(Byte operation) noexcept {
    if (operation == Operation::mining_allocate)
        return 3 + scope_size + Hash{}.size() + 2 * sizeof(std::uint64_t) + BLOCK_HEADER_BYTES;
    if (operation == Operation::mining_range_proof) return 3 + scope_size + 1 + Hash{}.size();
    return 3 + (operation == Operation::mining_template ? MAX_BLOCK_BYTES : BLOCK_HEADER_BYTES);
}

std::size_t wallet_reply_limit(Byte operation) noexcept {
    if (operation == Operation::collect_private_indexes) return max_collection_reply;
    if (operation == Operation::first_receipts) return max_first_receipts_reply;
    if (operation == Operation::replace_pending) return 3 + Hash{}.size();
    return MAX_LOCAL_RPC_REPLY;
}

std::size_t wallet_scope_size(const Chain& chain) noexcept {
    return chain.params().network == REGTEST_NETWORK ? 0 : scope_size;
}

void check_timeout(Milliseconds timeout) {
    if (timeout.count() <= 0 || timeout > Milliseconds{30000})
        throw Error("Local RPC timeout must be in 1..30000 ms");
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) {
            if (fd_ >= 0) ::close(fd_);
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }
private:
    int fd_;
};

bool same_inode(const struct stat& left, const struct stat& right) {
    return left.st_dev == right.st_dev && left.st_ino == right.st_ino;
}

class Directory {
public:
    explicit Directory(const std::filesystem::path& path, bool create)
        : path_(absolute_directory(path)), fd_(open_directory(path_, create)) { check(); }
    void check() const {
        struct stat info{}, named{};
        if (::fstat(fd_.get(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 0777) != 0700)
            throw Error("Local RPC requires an owner-only (0700) node directory");
        if (::lstat(path_.c_str(), &named) != 0 || !S_ISDIR(named.st_mode) || !same_inode(info, named))
            throw Error("Local RPC node directory changed");
    }
    const std::filesystem::path& node_path() const { return path_; }
    std::filesystem::path pinned_path() const {
        return "/proc/self/fd/" + std::to_string(fd_.get());
    }
    sockaddr_un address() const {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;
        const auto name = (pinned_path() / LOCAL_RPC_SOCKET).string();
        if (name.size() >= sizeof(address.sun_path)) throw Error("Local RPC socket path too long");
        std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
        return address;
    }
    int fd() const { return fd_.get(); }
    void require_empty() const {
        struct stat info{};
        if (::fstatat(fd(), LOCAL_RPC_SOCKET, &info, AT_SYMLINK_NOFOLLOW) == 0 || errno != ENOENT)
            throw Error("Local RPC socket name occupied; preserve it until inspected");
    }
    struct stat socket_identity(bool private_mode = true) const {
        check();
        struct stat info{};
        if (::fstatat(fd(), LOCAL_RPC_SOCKET, &info, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISSOCK(info.st_mode) || info.st_uid != ::geteuid() || info.st_nlink != 1 ||
            (private_mode && (info.st_mode & 0777) != 0600))
            throw Error("Local RPC requires an owner-only (0600) filesystem socket");
        return info;
    }
private:
    static std::filesystem::path absolute_directory(const std::filesystem::path& path) {
        if (path.empty()) throw Error("Local RPC requires a node directory");
        auto directory = std::filesystem::absolute(path);
        for (const auto& component : directory)
            if (component == "..") throw Error("Local RPC directory cannot contain parent traversal");
        directory = directory.lexically_normal();
        while (directory.filename().empty() && directory != directory.parent_path())
            directory = directory.parent_path();
        return directory;
    }
    static void check_ancestor(int fd) {
        struct stat info{};
        if (::fstat(fd, &info) != 0 || !S_ISDIR(info.st_mode) ||
            (info.st_uid != 0 && info.st_uid != ::geteuid()) ||
            ((info.st_mode & 0022) != 0 && (info.st_mode & S_ISVTX) == 0))
            throw Error("Local RPC requires trusted directory ancestors");
    }
    static Fd open_directory(const std::filesystem::path& path, bool create) {
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        Fd current(::open("/", flags));
        if (current.get() < 0) throw Error("Cannot open local RPC root directory");
        check_ancestor(current.get());
        // SQLite uses SQLITE_OPEN_NOFOLLOW and cannot open through procfs.
        // Walk the absolute path with no symlinks, and reject ancestors that
        // another account could rename. Sticky directories such as /tmp are
        // safe when each child is owned by root or this account.
        for (const auto& component : path.relative_path()) {
            if (component.empty() || component == ".") continue;
            auto next = ::openat(current.get(), component.c_str(), flags);
            if (next < 0 && errno == ENOENT && create) {
                if (::mkdirat(current.get(), component.c_str(), 0700) != 0 && errno != EEXIST)
                    throw Error("Cannot create local RPC directory");
                if (::fsync(current.get()) != 0) throw Error("Cannot persist local RPC directory");
                next = ::openat(current.get(), component.c_str(), flags);
            }
            Fd opened(next);
            if (opened.get() < 0) throw Error("Cannot open local RPC node directory");
            check_ancestor(opened.get());
            current = std::move(opened);
        }
        return current;
    }
    std::filesystem::path path_;
    Fd fd_;
};

Fd stream_socket() {
    Fd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (fd.get() < 0) throw Error("Cannot create local RPC socket");
    return fd;
}

void authenticate(int fd) {
    int type = 0, domain = 0;
    socklen_t length = sizeof(type);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) != 0 ||
        length != sizeof(type) || type != SOCK_STREAM)
        throw Error("Local RPC peer has wrong socket type");
    length = sizeof(domain);
    if (::getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &length) != 0 ||
        length != sizeof(domain) || domain != AF_UNIX)
        throw Error("Local RPC peer has wrong socket domain");
    struct ucred cred{};
    length = sizeof(cred);
    if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &length) != 0 ||
        length != sizeof(cred) || cred.uid != ::geteuid())
        throw Error("Local RPC peer UID does not match effective UID");
}

bool wait_ready(int fd, short events, Deadline deadline) {
    for (;;) {
        const auto left = std::chrono::ceil<Milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) return false;
        pollfd descriptor{fd, events, 0};
        const auto count = ::poll(&descriptor, 1, static_cast<int>(left));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || (descriptor.revents & POLLNVAL))
            throw Error("Local RPC socket poll failed");
        if (count == 0) return false;
        if (descriptor.revents & (events | POLLHUP | POLLERR)) return true;
    }
}

void ready(int fd, short events, Deadline deadline) {
    if (!wait_ready(fd, events, deadline)) throw Error("Local RPC I/O deadline exceeded");
}

void send_all(int fd, std::span<const Byte> bytes, Deadline deadline) {
    while (!bytes.empty()) {
        ready(fd, POLLOUT, deadline);
        const auto count = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) throw Error("Local RPC write failed");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}

void read_all(int fd, std::span<Byte> bytes, Deadline deadline) {
    while (!bytes.empty()) {
        ready(fd, POLLIN, deadline);
        const auto count = ::recv(fd, bytes.data(), bytes.size(), 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) throw Error("Local RPC truncated frame or read failure");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}

void require_eof(int fd, Deadline deadline) {
    for (;;) {
        ready(fd, POLLIN, deadline);
        Byte extra{};
        const auto count = ::recv(fd, &extra, 1, 0);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count != 0) throw Error("Local RPC expected exactly one frame");
        return;
    }
}

class Writer {
public:
    template<class T> void integer(T value) {
        static_assert(std::is_unsigned_v<T>);
        for (std::size_t i = 0; i < sizeof(T); ++i) {
            data.push_back(static_cast<Byte>(value));
            value = static_cast<T>(value >> 8);
        }
    }
    void hash(const Hash& value) { append(value); }
    void append(std::span<const Byte> value) { data.insert(data.end(), value.begin(), value.end()); }
    void flag(bool value) { integer<Byte>(value ? 1 : 0); }
    Bytes data;
};

class Reader {
public:
    explicit Reader(std::span<const Byte> data) : data_(data) {}
    template<class T> T integer() {
        static_assert(std::is_unsigned_v<T>);
        const auto part = take(sizeof(T));
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < part.size(); ++i)
            value |= static_cast<std::uint64_t>(part[i]) << (i * 8);
        return static_cast<T>(value);
    }
    Hash hash() {
        Hash value{};
        const auto part = take(value.size());
        std::copy(part.begin(), part.end(), value.begin());
        return value;
    }
    bool flag() {
        const auto value = integer<Byte>();
        if (value > 1) throw Error("Invalid local RPC boolean");
        return value == 1;
    }
    Amount amount() {
        const auto value = integer<Amount>();
        if (value > MAX_MONEY) throw Error("Local RPC amount exceeds money range");
        return value;
    }
    std::size_t count(std::size_t maximum, std::size_t width) {
        const auto n = integer<std::uint32_t>();
        if (n > maximum || n > data_.size() / width)
            throw Error("Invalid local RPC item count");
        return n;
    }
    std::span<const Byte> rest() { return take(data_.size()); }
    void finish() const {
        if (!data_.empty()) throw Error("Trailing local RPC fields");
    }
private:
    std::span<const Byte> take(std::size_t count) {
        if (count > data_.size()) throw Error("Truncated local RPC field");
        const auto part = data_.first(count);
        data_ = data_.subspan(count);
        return part;
    }
    std::span<const Byte> data_;
};

void send_frame(int fd, std::span<const Byte> bytes, std::size_t limit, Deadline deadline) {
    if (bytes.empty() || bytes.size() > limit) throw Error("Local RPC frame exceeds limit");
    Writer length;
    length.integer(static_cast<std::uint32_t>(bytes.size()));
    send_all(fd, length.data, deadline);
    send_all(fd, bytes, deadline);
}

Bytes read_frame(int fd, std::size_t limit, Deadline deadline) {
    std::array<Byte, 4> length{};
    read_all(fd, length, deadline);
    Reader prefix(length);
    const auto size = prefix.integer<std::uint32_t>();
    if (size == 0 || size > limit) throw Error("Invalid local RPC frame length");
    Bytes bytes(size);
    read_all(fd, bytes, deadline);
    require_eof(fd, deadline);
    return bytes;
}

class Listener {
public:
    explicit Listener(const Directory& directory) : directory_(directory), fd_(stream_socket()) {
        directory_.require_empty();
        const auto address = directory_.address();
        if (::bind(fd_.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
            throw Error("Cannot bind local RPC socket; occupied names are never removed");
        try {
            identity_ = directory_.socket_identity(false);
            owned_ = true;
            if (::fchmodat(directory_.fd(), LOCAL_RPC_SOCKET, 0600, 0) != 0)
                throw Error("Cannot restrict local RPC socket permissions");
            check();
            if (::listen(fd_.get(), 8) != 0) throw Error("Cannot listen on local RPC socket");
        } catch (...) { cleanup(); throw; }
    }
    ~Listener() { cleanup(); }
    int fd() const { return fd_.get(); }
    void check() const {
        if (!same_inode(identity_, directory_.socket_identity()))
            throw Error("Local RPC socket was replaced");
    }
private:
    void cleanup() noexcept {
        struct stat current{};
        if (owned_ && ::fstatat(directory_.fd(), LOCAL_RPC_SOCKET, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
            S_ISSOCK(current.st_mode) && current.st_uid == ::geteuid() && same_inode(identity_, current))
            (void)::unlinkat(directory_.fd(), LOCAL_RPC_SOCKET, 0);
        owned_ = false;
    }
    const Directory& directory_;
    Fd fd_;
    struct stat identity_{};
    bool owned_ = false;
};

Fd connect_peer(const Directory& directory, Deadline deadline) {
    const auto identity = directory.socket_identity();
    auto fd = stream_socket();
    const auto address = directory.address();
    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        // AF_UNIX returns EAGAIN for a full listen queue; refuse instead of
        // spinning. EINPROGRESS is supported by the normal nonblocking path.
        if (errno != EINPROGRESS) throw Error("Cannot connect to local RPC socket");
        ready(fd.get(), POLLOUT, deadline);
        int error = 0;
        socklen_t length = sizeof(error);
        if (::getsockopt(fd.get(), SOL_SOCKET, SO_ERROR, &error, &length) != 0 ||
            length != sizeof(error) || error != 0) throw Error("Local RPC connection failed");
    }
    authenticate(fd.get());
    if (!same_inode(identity, directory.socket_identity()))
        throw Error("Local RPC socket changed during connection");
    return fd;
}

void owners_write(Writer& writer, const WatchOwners& owners) {
    writer.integer(static_cast<std::uint32_t>(owners.values().size()));
    for (const auto& owner : owners.values()) writer.hash(owner);
}

WatchOwners owners_read(Reader& reader) {
    const auto count = reader.count(MAX_WATCH_OWNERS, Hash{}.size());
    std::vector<Hash> owners;
    owners.reserve(count);
    for (std::size_t i = 0; i < count; ++i) owners.push_back(reader.hash());
    if (!std::is_sorted(owners.begin(), owners.end())) throw Error("Noncanonical local RPC owners");
    return WatchOwners(owners);
}

void validate_payment_manifest(std::span<const Hash> owners) {
    if (owners.empty() || owners.size() > MAX_LOCAL_RPC_PAYMENT_OWNERS)
        throw Error("Local RPC payment manifest owner count exceeds limit");
    if (is_zero(owners.front()) || !std::is_sorted(owners.begin(), owners.end()) ||
        std::adjacent_find(owners.begin(), owners.end()) != owners.end())
        throw Error("Noncanonical or duplicate local RPC payment manifest owners");
}

std::vector<Hash> payment_manifest_read(Reader& reader) {
    const auto count = reader.count(MAX_LOCAL_RPC_PAYMENT_OWNERS, Hash{}.size());
    std::vector<Hash> owners;
    owners.reserve(count);
    for (std::size_t i = 0; i < count; ++i) owners.push_back(reader.hash());
    validate_payment_manifest(owners);
    return owners;
}

Hash payment_manifest_commitment(std::span<const Hash> owners) {
    Writer encoded;
    encoded.integer(static_cast<std::uint32_t>(owners.size()));
    for (const auto& owner : owners) encoded.hash(owner);
    return tagged_hash("CupidCoin/rpc-payment-owners/v1", encoded.data);
}

void validate_batch_intent(std::span<const Hash> owners, const Hash& expected_tip,
                           const Hash& change, const Hash& recipient, Amount amount, Amount fee) {
    if (is_zero(expected_tip) || is_zero(recipient) || is_zero(change) ||
        !std::binary_search(owners.begin(), owners.end(), change) ||
        amount == 0 || amount > MAX_MONEY || fee > MAX_MONEY - amount)
        throw Error("Invalid local RPC payment manifest intent or tip");
}

void key_write(Writer& writer, const WatchUtxoKey& key) {
    writer.hash(key.owner);
    writer.hash(key.point.txid);
    writer.integer(key.point.index);
}

WatchUtxoKey key_read(Reader& reader) {
    WatchUtxoKey key{reader.hash(), {reader.hash(), reader.integer<std::uint32_t>()}};
    if (is_zero(key.owner) || key.point.index >= MAX_OUTPUTS)
        throw Error("Invalid local RPC UTXO key");
    return key;
}

void cursor_write(Writer& writer, const std::optional<WatchUtxoCursor>& cursor) {
    writer.flag(cursor.has_value());
    if (cursor) {
        writer.hash(cursor->owner_set);
        writer.hash(cursor->tip);
        key_write(writer, cursor->after);
    }
}

std::optional<WatchUtxoCursor> cursor_read(Reader& reader) {
    if (!reader.flag()) return std::nullopt;
    return WatchUtxoCursor{reader.hash(), reader.hash(), key_read(reader)};
}

void tip_write(Writer& writer, const Hash& tip, std::uint64_t height) {
    writer.hash(tip);
    writer.integer(height);
}

void transaction_observation_write(Writer& writer, const Hash& id, const TransactionObservation& observation) {
    writer.hash(id);
    tip_write(writer, observation.tip, observation.tip_height);
    writer.integer(static_cast<Byte>(observation.status));
}

TransactionObservation transaction_observation_read(Reader& reader, const Hash& id) {
    if (reader.hash() != id) throw Error("Local RPC transaction status ID mismatch");
    TransactionObservation result{reader.hash(), reader.integer<std::uint64_t>(),
                                  static_cast<TransactionStatus>(reader.integer<Byte>())};
    if (is_zero(result.tip) || result.status > TransactionStatus::confirmed ||
        (result.status == TransactionStatus::confirmed && result.tip_height == 0))
        throw Error("Invalid local RPC transaction status");
    return result;
}

void check_history_count(std::uint64_t first, std::uint64_t count) {
    if (first == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
        throw Error("Local RPC history range invalid");
}

void check_utxo_count(std::uint64_t count) {
    if (count == 0 || count > MAX_WATCH_UTXOS) throw Error("Local RPC UTXO count invalid");
}

void collection_write(Writer& writer, const std::optional<IndexCollectionReport>& report) {
    writer.flag(report.has_value());
    if (!report) return;
    writer.integer(report->roots_verified);
    writer.integer(report->nodes_retained);
    writer.integer(report->nodes_removed);
    writer.integer(report->file_bytes_before);
    writer.integer(report->file_bytes_after);
    writer.integer(report->reusable_bytes_before);
    writer.integer(report->reusable_bytes_after);
}

std::optional<IndexCollectionReport> collection_read(Reader& reader) {
    if (!reader.flag()) return std::nullopt;
    IndexCollectionReport report;
    report.roots_verified = reader.integer<std::uint64_t>();
    report.nodes_retained = reader.integer<std::uint64_t>();
    report.nodes_removed = reader.integer<std::uint64_t>();
    report.file_bytes_before = reader.integer<std::uint64_t>();
    report.file_bytes_after = reader.integer<std::uint64_t>();
    report.reusable_bytes_before = reader.integer<std::uint64_t>();
    report.reusable_bytes_after = reader.integer<std::uint64_t>();
    if (report.roots_verified == 0 ||
        report.nodes_retained > std::numeric_limits<std::uint64_t>::max() - report.nodes_removed ||
        report.reusable_bytes_before > report.file_bytes_before ||
        report.reusable_bytes_after > report.file_bytes_after)
        throw Error("Invalid local RPC private index collection report");
    return report;
}

void dispatch(Node& node, Byte operation, Reader& reader, Writer& reply) {
    switch (operation) {
    case Operation::info:
        reader.finish();
        tip_write(reply, node.chain().tip(), node.chain().tip_header().height);
        reply.integer(static_cast<std::uint64_t>(node.pending().size()));
        return;
    case Operation::collect_private_indexes: {
        reader.finish();
        const auto report = node.collect_private_indexes();
        collection_write(reply, report.owner);
        collection_write(reply, report.metadata);
        return;
    }
    case Operation::transaction_status: {
        const auto id = reader.hash();
        reader.finish();
        transaction_observation_write(reply, id, node.transaction_status(id));
        return;
    }
    case Operation::payment_status: {
        const auto tx = decode_transaction(reader.rest());
        const auto result = node.payment_status(tx);
        transaction_observation_write(reply, transaction_id(tx), result.transaction);
        reply.integer(result.inputs ? static_cast<Byte>(*result.inputs) : Byte{0});
        return;
    }
    case Operation::balance: {
        const auto owners = owners_read(reader);
        reader.finish();
        const auto result = node.watch_balance(owners);
        tip_write(reply, result.tip, result.tip_height);
        reply.integer(result.confirmed);
        reply.integer(result.mature_next_block);
        return;
    }
    case Operation::pending: {
        const auto owners = owners_read(reader);
        reader.finish();
        const auto result = node.pending_history(owners);
        tip_write(reply, result.tip, result.tip_height);
        reply.integer(static_cast<std::uint32_t>(result.entries.size()));
        for (const auto& entry : result.entries) {
            reply.hash(entry.txid);
            reply.integer(entry.received);
            reply.integer(entry.spent);
        }
        return;
    }
    case Operation::utxos: {
        const auto owners = owners_read(reader);
        const auto count = reader.integer<std::uint64_t>();
        const auto cursor = cursor_read(reader);
        reader.finish();
        check_utxo_count(count);
        const auto result = node.watch_utxos(owners, count, cursor);
        reply.hash(result.owner_set);
        tip_write(reply, result.tip, result.tip_height);
        cursor_write(reply, result.cursor);
        reply.integer(static_cast<std::uint32_t>(result.entries.size()));
        for (const auto& entry : result.entries) {
            key_write(reply, entry.key);
            reply.integer(entry.amount);
            reply.integer(entry.height);
            reply.flag(entry.coinbase);
            reply.flag(entry.mature_next_block);
            reply.flag(entry.reserved);
        }
        return;
    }
    case Operation::history: {
        const auto owners = owners_read(reader);
        const auto first = reader.integer<std::uint64_t>();
        const auto count = reader.integer<std::uint64_t>();
        const auto expected = reader.flag() ? std::optional<Hash>(reader.hash()) : std::nullopt;
        reader.finish();
        check_history_count(first, count);
        const auto result = expected ? watch_history(node, WatchHistoryCursor{owners, *expected, first}, count)
                                     : watch_history(node, owners, first, count);
        const auto& page = result.history;
        tip_write(reply, page.tip, page.tip_height);
        reply.integer(page.first_height);
        reply.flag(page.next_height.has_value());
        if (page.next_height) reply.integer(*page.next_height);
        reply.integer(static_cast<std::uint32_t>(page.entries.size()));
        for (const auto& entry : page.entries) {
            reply.hash(entry.txid);
            reply.hash(entry.block);
            reply.integer(entry.height);
            reply.integer(entry.confirmations);
            reply.flag(entry.coinbase);
            reply.integer(entry.received);
            reply.integer(entry.spent);
        }
        return;
    }
    case Operation::first_receipts: {
        const auto owners = owners_read(reader);
        const auto expected_tip = reader.hash();
        const auto first = reader.integer<std::uint64_t>();
        const auto count = reader.integer<std::uint64_t>();
        reader.finish();
        check_history_count(first, count);
        const auto result = confirmed_first_receipts(node, owners, first, count, expected_tip);
        tip_write(reply, result.tip, result.tip_height);
        reply.hash(owners.commitment());
        reply.integer(first);
        reply.integer(count);
        for (const auto& entry : result.entries) reply.integer(entry.height.value_or(0));
        return;
    }
    case Operation::submit: {
        const auto expected = reader.hash();
        const auto tx = decode_transaction(reader.rest());
        if (transaction_id(tx) != expected) throw Error("Local RPC transaction ID mismatch");
        reply.data.reserve(reply.data.size() + expected.size());
        reply.hash(node.submit(tx));
        return;
    }
    case Operation::replace_pending: {
        const auto old_id = reader.hash();
        const auto expected = reader.hash();
        const auto fee = reader.amount();
        const auto tx = decode_transaction(reader.rest());
        reply.data.reserve(reply.data.size() + expected.size());
        reply.hash(node.replace_pending(old_id, tx, expected, fee));
        return;
    }
    case Operation::pending_payment_request: {
        const auto id = reader.hash();
        reader.finish();
        const auto deadline = Clock::now() + LOCAL_RPC_PAYMENT_WORK_TIMEOUT;
        const PaymentPreparationLimits budget{MAX_LOCAL_RPC_PAYMENT_COIN_ROWS,
            MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS, deadline};
        const auto request = node.pending_payment_request(id, budget);
        const auto encoded = encode_payment_request(request, node.chain().params().network);
        if (Clock::now() >= deadline) throw Error("Local RPC payment preparation expired");
        reply.append(encoded);
        return;
    }
    case Operation::prepare: {
        const auto owner = reader.hash();
        const auto recipient = reader.hash();
        const auto amount = reader.amount();
        const auto fee = reader.amount();
        reader.finish();
        reply.append(encode_payment_request(node.prepare_payment(owner, recipient, amount, fee)));
        return;
    }
    case Operation::prepare_multi: {
        const auto owners = owners_read(reader);
        const auto change = reader.hash();
        const auto recipient = reader.hash();
        const auto amount = reader.amount();
        const auto fee = reader.amount();
        reader.finish();
        if (!owners.contains(change)) throw Error("Local RPC change owner not in requested set");
        const auto request = node.prepare_payment(owners, change, recipient, amount, fee);
        reply.append(encode_payment_request(request, node.chain().params().network));
        return;
    }
    case Operation::observe_fee: {
        const auto blocks = reader.integer<std::uint64_t>();
        const auto expected = reader.flag() ? std::optional<Hash>(reader.hash()) : std::nullopt;
        reader.finish();
        const auto result = observe_fee_rate(node, blocks, expected);
        tip_write(reply, result.tip, result.tip_height);
        reply.integer(result.scanned_blocks);
        reply.integer(result.sample_blocks);
        reply.integer(result.transactions);
        reply.integer(result.total_fee);
        reply.integer(result.total_bytes);
        reply.flag(result.rate_per_kb.has_value());
        if (result.rate_per_kb) reply.integer(*result.rate_per_kb);
        reply.integer(static_cast<Byte>(result.status));
        return;
    }
    case Operation::estimate_fee: {
        const auto target = reader.integer<std::uint64_t>();
        const auto expected = reader.flag() ? std::optional<Hash>(reader.hash()) : std::nullopt;
        reader.finish();
        const auto result = node.estimate_confirmation_fee(target, expected);
        tip_write(reply, result.tip, result.tip_height);
        for (const auto value : {result.target, result.history_start_height, result.observations,
                result.successes, result.removed, result.immature, result.unknown_pending,
                result.sample_count, result.sample_successes, result.sample_admission_blocks,
                result.sample_confirmation_blocks, result.tail_count, result.tail_successes})
            reply.integer(value);
        reply.flag(result.rate_per_kb.has_value());
        if (result.rate_per_kb) reply.integer(*result.rate_per_kb);
        reply.integer(static_cast<Byte>(result.status));
        return;
    }
    case Operation::prepare_batches:
    case Operation::prepare_batches_rate:
    case Operation::prepare_batches_economical: {
        const auto deadline = Clock::now() + LOCAL_RPC_PAYMENT_WORK_TIMEOUT;
        const auto owners = payment_manifest_read(reader);
        const auto expected_tip = reader.hash();
        const auto change = reader.hash();
        const auto recipient = reader.hash();
        const auto amount = reader.amount();
        const auto fee_or_rate = reader.amount();
        std::optional<EconomicalPaymentPolicy> policy;
        if (operation == Operation::prepare_batches_economical) {
            policy = EconomicalPaymentPolicy{fee_or_rate, reader.amount(), reader.amount(), reader.amount(),
                reader.integer<std::uint32_t>(), reader.flag()};
            const auto costs = wallet_fee_costs(*policy);
            if (amount < costs.dust_threshold) throw Error("payment amount is dust at the specified policy");
        }
        reader.finish();
        const bool rate_based = operation != Operation::prepare_batches;
        const auto minimum_fee = rate_based ? quote_fee(1, 1, fee_or_rate).fee : fee_or_rate;
        validate_batch_intent(owners, expected_tip, change, recipient, amount, minimum_fee);
        if (node.chain().tip() != expected_tip) throw Error("Local RPC payment preparation tip changed");
        const PaymentPreparationLimits budget{MAX_LOCAL_RPC_PAYMENT_COIN_ROWS,
            MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS, deadline};
        std::size_t offset = 0;
        const auto next = [&]() -> std::optional<WatchOwners> {
            if (offset == owners.size()) return std::nullopt;
            const auto page = std::span(owners).subspan(offset,
                std::min(MAX_WATCH_OWNERS, owners.size() - offset));
            offset += page.size();
            return WatchOwners(page);
        };
        const auto request = policy
            ? node.prepare_payment_batches_economical(next, change, recipient, amount, *policy, budget)
            : rate_based
            ? node.prepare_payment_batches_at_rate(next, change, recipient, amount, fee_or_rate, budget)
            : node.prepare_payment_batches(next, change, recipient, amount, fee_or_rate, budget);
        const auto encoded = encode_payment_request(request, node.chain().params().network);
        if (encoded.size() > MAX_LOCAL_RPC_REPLY - 3 - 2 * Hash{}.size())
            throw Error("Local RPC payment manifest reply exceeds limit");
        if (Clock::now() >= deadline || node.chain().tip() != expected_tip)
            throw Error("Local RPC payment preparation expired or tip changed");
        reply.hash(expected_tip);
        reply.hash(payment_manifest_commitment(owners));
        reply.append(encoded);
        return;
    }
    default:
        throw Error("Unknown local RPC operation");
    }
}
class MiningJob {
public:
    MiningJob(const Hash& reward_owner, std::function<std::uint64_t()> clock)
        : reward_owner_(reward_owner), clock_(std::move(clock)) {
        if (!clock_) throw Error("Mining clock is required");
    }

    void invalidate() noexcept {
        current_.reset();
        epoch_.reset();
        ranges_.begin_job();
    }

    void dispatch(Node& node, Byte operation, Reader& reader, Writer& reply) {
        if (!mining_operation(operation))
            throw Error("Mining socket accepts only mining requests");
        const auto network = reader.integer<std::uint32_t>();
        const auto genesis = reader.hash();
        if (network != node.chain().params().network || genesis != node.chain().genesis_id())
            throw Error("Mining worker network or genesis differs from node");
        const auto now = clock_();
        // A wall-clock rollback can invalidate a cached job before its
        // steady-clock refresh deadline. Retire its ranges as well.
        if (current_ && timestamp_too_far_in_future(current_->header.timestamp, now, node.chain().params()))
            invalidate();
        const bool allocate = operation == Operation::mining_allocate;
        const bool range_proof = operation == Operation::mining_range_proof;
        if (allocate || range_proof) {
            reply.integer(network);
            reply.hash(genesis);
        }
        if (operation == Operation::mining_header || operation == Operation::mining_template || allocate) {
            reader.finish();
            if (!current_ || current_->header.previous != node.chain().tip() || Clock::now() >= refresh_at_) {
                auto replacement = node.mining_template(reward_owner_, now);
                const auto id = block_id(replacement.header);
                if (!current_ || id != id_) {
                    epoch_.reset();
                    ranges_.begin_job();
                }
                current_ = std::move(replacement);
                id_ = id;
                refresh_at_ = Clock::now() + mining_refresh;
            }
            if (timestamp_too_far_in_future(current_->header.timestamp, clock_(), node.chain().params())) {
                invalidate();
                throw Error("Mining job timestamp is too far in the future");
            }
            if (allocate) {
                if (!epoch_) {
                    Hash epoch{};
                    if (RAND_bytes(epoch.data(), static_cast<int>(epoch.size())) != 1 || is_zero(epoch))
                        throw Error("Cannot generate mining allocation epoch");
                    epoch_ = epoch;
                }
                const auto first = ranges_.allocate();
                reply.hash(*epoch_);
                reply.integer(first);
                reply.integer(LOCAL_MINING_RANGE_NONCES);
            }
            if (operation == Operation::mining_template) reply.append(encode_block(*current_));
            else reply.append(encode_header(current_->header));
            return;
        }

        const auto job = reader.hash();
        const auto epoch = range_proof ? std::optional<Hash>(reader.hash()) : std::nullopt;
        const auto first = range_proof ? reader.integer<std::uint64_t>() : 0;
        const auto nonce = reader.integer<std::uint64_t>();
        reader.finish();
        if (!current_ || job != id_ || current_->header.previous != node.chain().tip() ||
            (range_proof && (!epoch_ || epoch != epoch_))) {
            reply.flag(false);
            return;
        }
        if (range_proof && (!ranges_.issued(first) || !mining_range_contains(first, nonce)))
            throw Error("Mining proof outside an issued nonce range");
        auto solved = current_->header;
        solved.nonce = nonce;
        if (!valid_proof(solved, node.chain().params())) throw Error("Invalid mining proof");
        const auto identifier = block_id(solved);
        Block block{solved, current_->transactions};
        reply.data.reserve(reply.data.size() + 1 + identifier.size());
        const auto accepted_at = clock_();
        if (timestamp_too_far_in_future(solved.timestamp, accepted_at, node.chain().params())) {
            invalidate();
            reply.flag(false);
            return;
        }
        const auto accepted = node.accept_block(block, accepted_at);
        if (!accepted.added || !accepted.tip_changed) throw Error("Mined block did not advance the tip");
        invalidate();
        reply.flag(true);
        reply.hash(identifier);
    }
private:
    Hash reward_owner_;
    std::function<std::uint64_t()> clock_;
    std::optional<Block> current_;
    Hash id_{};
    Deadline refresh_at_{};
    MiningRangeCursor ranges_;
    std::optional<Hash> epoch_;
};

Bytes dispatch_request(Node& node, std::span<const Byte> request, bool wallet_enabled = true,
                       MiningJob* mining = nullptr) {
    Reader reader(request);
    const auto version = reader.integer<Byte>();
    const auto operation = reader.integer<Byte>();
    const auto& chain = node.chain();
    const bool scoped = !mining_operation(operation) && wallet_enabled && wallet_scope_size(chain) != 0;
    if (version != (scoped ? scoped_version : legacy_version)) throw Error("Unsupported local RPC version");
    Writer reply;
    reply.data = {version, operation, ok};
    try {
        if (mining_operation(operation)) {
            if (!mining) throw Error("Local RPC mining is disabled");
            mining->dispatch(node, operation, reader, reply);
        } else {
            if (!wallet_enabled) throw Error("Local RPC wallet operations are disabled");
            if (scoped) {
                const auto network = reader.integer<std::uint32_t>();
                const auto genesis = reader.hash();
                if (network != chain.params().network || genesis != chain.genesis_id())
                    throw Error("Local RPC profile differs from the requested network or genesis");
                reply.integer(network);
                reply.hash(genesis);
            }
            dispatch(node, operation, reader, reply);
            if (mining && (operation == Operation::submit || operation == Operation::replace_pending)) mining->invalidate();
        }
    } catch (const ReplacementPublicationUncertain&) {
        if (mining) mining->invalidate();
        reply.data = {version, operation, rejected};
    } catch (const BlockBodyUnavailable& missing) {
        reply.data = {version, operation, rejected};
        if (reads_confirmed_bodies(operation)) {
            reply.data.back() = history_unavailable;
            if (scoped) {
                reply.integer(chain.params().network);
                reply.hash(chain.genesis_id());
            }
            reply.hash(missing.id);
        }
    } catch (const Error&) {
        reply.data = {version, operation, rejected};
    }
    // Poisoned storage is an owner failure, including when the peer disappears.
    return std::move(reply.data);
}
} // namespace

struct LocalRpcServer::Impl {
    Directory directory;
    Node node;
    Listener listener;
    Milliseconds timeout;
    static std::filesystem::path checked_path(const Directory& directory) {
        directory.require_empty();
        directory.check();
        return directory.node_path();
    }
    Impl(const std::filesystem::path& path, ConsensusParams params, Milliseconds timeout)
        : directory(path, true), node(checked_path(directory), params), listener(directory), timeout(timeout) {}
};

LocalRpcServer::LocalRpcServer(const std::filesystem::path& directory, ConsensusParams params,
                               Milliseconds timeout) {
    if (!supported_test_network(params.network)) throw Error("local RPC requires a supported test network");
    check_timeout(timeout);
    impl_ = std::make_unique<Impl>(directory, params, timeout);
}

LocalRpcServer::~LocalRpcServer() = default;

std::filesystem::path prepare_local_rpc_directory(const std::filesystem::path& path) {
    const Directory directory(path, true);
    directory.require_empty();
    return directory.node_path();
}

struct LocalRpcRuntime::Impl {
    Impl(const std::filesystem::path& path, bool wallet_ops, std::optional<Hash> mining_owner,
         std::function<std::uint64_t()> mining_clock)
        : directory(path, false), listener(directory), wallet_enabled(wallet_ops) {
        if (mining_owner) mining.emplace(*mining_owner, std::move(mining_clock));
    }

    struct Peer {
        explicit Peer(Fd socket) : fd(std::move(socket)), expires(Clock::now() + LOCAL_RPC_TIMEOUT) {}
        Fd fd;
        Deadline expires;
        enum class Phase { prefix, body, eof, reply };
        Phase phase = Phase::prefix;
        std::array<Byte, 4> prefix{};
        Bytes body;
        std::size_t offset = 0;
    };
    Directory directory;
    Listener listener;
    bool wallet_enabled;
    std::optional<Peer> peer;
    std::optional<MiningJob> mining;

    void accept_one() {
        listener.check();
        Fd fd(::accept4(listener.fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (fd.get() < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) return;
            throw Error("Local RPC runtime accept failed");
        }
        try {
            authenticate(fd.get());
            peer.emplace(std::move(fd));
        } catch (const Error&) {
            // An unauthenticated peer gets no data and owns no request slot.
        }
    }

    void advance(Node& node, short events) {
        auto& p = *peer;
        if (Clock::now() >= p.expires || (events & (POLLERR | POLLNVAL)) != 0) {
            peer.reset();
            return;
        }
        // A complete request may invoke one synchronous Node operation. All
        // transport work is nonblocking and has a fixed quantum independent
        // of TCP frame credits.
        std::size_t budget = 65'536;
        for (unsigned attempt = 0; attempt < 16 && budget != 0; ++attempt) {
            if (Clock::now() >= p.expires) { peer.reset(); return; }
            if (p.phase == Peer::Phase::eof) {
                Byte extra{};
                const auto count = ::recv(p.fd.get(), &extra, 1, 0);
                if (count < 0 && errno == EINTR) continue;
                if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
                if (count != 0) { peer.reset(); return; }
                listener.check();
                // The complete frame and EOF have been verified before any
                // state change. The caller is the sole Node owner.
                auto reply = dispatch_request(node, p.body, wallet_enabled, mining ? &*mining : nullptr);
                const auto operation = p.body[1]; // dispatch read both request bytes successfully
                const auto limit = mining_operation(operation) ? mining_reply_limit(operation)
                    : wallet_enabled ? wallet_reply_limit(operation) + wallet_scope_size(node.chain()) : 3;
                if (reply.empty() || reply.size() > limit)
                    throw Error("Local RPC reply exceeds limit");
                Writer length;
                length.integer(static_cast<std::uint32_t>(reply.size()));
                length.append(reply);
                p.body = std::move(length.data);
                p.phase = Peer::Phase::reply;
                p.offset = 0;
                // Maintenance can outlast the request I/O deadline. Give its
                // bounded response a fresh deadline after synchronous work.
                if (operation == Operation::collect_private_indexes)
                    p.expires = Clock::now() + LOCAL_RPC_TIMEOUT;
                // Give TCP peers another turn before starting the response.
                return;
            }
            const bool sending = p.phase == Peer::Phase::reply;
            auto buffer = p.phase == Peer::Phase::prefix ? std::span<Byte>(p.prefix) : std::span<Byte>(p.body);
            auto remaining = buffer.subspan(p.offset);
            const auto size = std::min(budget, remaining.size());
            const auto count = sending
                ? ::send(p.fd.get(), remaining.data(), size, MSG_NOSIGNAL)
                : ::recv(p.fd.get(), remaining.data(), size, 0);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (count <= 0) { peer.reset(); return; }
            const auto used = static_cast<std::size_t>(count);
            p.offset += used;
            budget -= used;
            if (p.offset != buffer.size()) continue;
            if (sending) { peer.reset(); return; }
            if (p.phase == Peer::Phase::prefix) {
                Reader prefix(p.prefix);
                const auto length = prefix.integer<std::uint32_t>();
                const auto limit = wallet_enabled ? MAX_LOCAL_RPC_REQUEST + wallet_scope_size(node.chain()) : max_mining_request;
                if (length == 0 || length > limit) {
                    peer.reset();
                    return;
                }
                p.body.resize(length);
                p.offset = 0;
                p.phase = Peer::Phase::body;
            } else {
                p.phase = Peer::Phase::eof;
            }
        }
    }
};

LocalRpcRuntime::LocalRpcRuntime(const std::filesystem::path& directory, bool wallet_enabled,
                                 std::optional<Hash> mining_owner,
                                 std::function<std::uint64_t()> mining_clock)
    : impl_(std::make_unique<Impl>(directory, wallet_enabled, mining_owner, std::move(mining_clock))) {}
LocalRpcRuntime::~LocalRpcRuntime() = default;
int LocalRpcRuntime::fd() const {
    return impl_->peer ? impl_->peer->fd.get() : impl_->listener.fd();
}
short LocalRpcRuntime::events() const {
    return impl_->peer && impl_->peer->phase == Impl::Peer::Phase::reply ? POLLOUT : POLLIN;
}
Deadline LocalRpcRuntime::deadline() const {
    return impl_->peer ? impl_->peer->expires : Deadline::max();
}
void LocalRpcRuntime::service(Node& node, short events) {
    if (!impl_->peer) {
        if (events & (POLLERR | POLLHUP | POLLNVAL)) throw Error("Local RPC runtime listener failed");
        if (events & POLLIN) impl_->accept_one();
        return;
    }
    if (Clock::now() >= deadline()) { impl_->peer.reset(); return; }
    if (events == 0) return;
    // A changed socket/directory is a service failure, not a malformed peer.
    impl_->listener.check();
    try {
        impl_->advance(node, events);
    } catch (const Error&) {
        impl_->peer.reset();
    } catch (const std::bad_alloc&) {
        // An allocation failure can leave the node usable. Drop this
        // peer without allocating a reply, then check storage health below.
        impl_->peer.reset();
    }
    // Never suppress poisoned Node state, even on a transport failure.
    (void)node.chain();
}

bool LocalRpcServer::serve_one(Milliseconds wait) {
    if (wait.count() <= 0 || wait > Milliseconds{1000}) throw Error("Invalid local RPC accept wait");
    auto& impl = *impl_;
    impl.listener.check();
    if (!wait_ready(impl.listener.fd(), POLLIN, Clock::now() + wait)) return false;
    Fd peer(::accept4(impl.listener.fd(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (peer.get() < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) return false;
        throw Error("Local RPC accept failed");
    }
    const auto deadline = Clock::now() + impl.timeout;
    try {
        authenticate(peer.get());
        impl.listener.check();
        const auto extra = wallet_scope_size(impl.node.chain());
        const auto request = read_frame(peer.get(), MAX_LOCAL_RPC_REQUEST + extra, deadline);
        const auto reply = dispatch_request(impl.node, request);
        const auto reply_deadline = request[1] == Operation::collect_private_indexes
            ? Clock::now() + impl.timeout : deadline;
        send_frame(peer.get(), reply, wallet_reply_limit(request[1]) + extra, reply_deadline);
    } catch (const Error&) {
        // Authentication, framing and transport errors affect this peer only.
    } catch (const std::bad_alloc&) {
        // Close this peer without allocating an error reply. A latched storage
        // failure must still stop the owner at the health check below.
    }
    // Fatal storage failures must stop the service, not be hidden by a
    // per-request error. This throws if the node needs reopening.
    (void)impl.node.chain();
    return true;
}

LocalRpcClient::LocalRpcClient(std::filesystem::path directory, Milliseconds timeout)
    : directory_(std::move(directory)), timeout_(timeout) { check_timeout(timeout_); }

LocalRpcClient::LocalRpcClient(std::filesystem::path directory, const ConsensusParams& params, Milliseconds timeout)
    : LocalRpcClient(std::move(directory), timeout) {
    if (!supported_test_network(params.network)) throw Error("local RPC requires a supported test network");
    network_ = params.network;
    if (network_ != REGTEST_NETWORK) genesis_ = block_id(genesis_block(params).header);
}

Bytes LocalRpcClient::exchange(Byte operation, std::span<const Byte> body) const {
    return exchange(operation, body, timeout_);
}

Bytes LocalRpcClient::exchange(Byte operation, std::span<const Byte> body, Milliseconds timeout) const {
    const bool mining = mining_operation(operation);
    const auto scoped = genesis_.has_value() && !mining;
    const auto version = scoped ? scoped_version : legacy_version;
    const auto extra = scoped ? scope_size : 0;
    const auto request_limit = mining ? max_mining_request : MAX_LOCAL_RPC_REQUEST + extra;
    const auto reply_limit = mining ? mining_reply_limit(operation) : wallet_reply_limit(operation) + extra;
    if (body.size() > request_limit - 2 - extra) throw Error("Local RPC request exceeds limit");
    const auto deadline = Clock::now() + timeout;
    const Directory directory(directory_, false);
    const auto fd = connect_peer(directory, deadline);
    Writer request;
    request.data = {version, operation};
    if (scoped) {
        request.integer(network_);
        request.hash(*genesis_);
    }
    request.append(body);
    send_frame(fd.get(), request.data, request_limit, deadline);
    if (::shutdown(fd.get(), SHUT_WR) != 0) throw Error("Cannot finish local RPC request");
    auto reply = read_frame(fd.get(), reply_limit, deadline);
    Reader reader(reply);
    if (reader.integer<Byte>() != version || reader.integer<Byte>() != operation)
        throw Error("Local RPC reply version or operation mismatch");
    const auto status = reader.integer<Byte>();
    if (status == rejected) {
        reader.finish();
        throw RequestRejected("Local RPC request rejected by node");
    }
    if (status != ok && (status != history_unavailable || !reads_confirmed_bodies(operation)))
        throw Error("Invalid local RPC reply status");
    if (scoped && (reader.integer<std::uint32_t>() != network_ || reader.hash() != *genesis_))
        throw Error("Local RPC reply network or genesis mismatch");
    if (status == history_unavailable) {
        const auto id = reader.hash();
        reader.finish();
        throw BlockBodyUnavailable(id);
    }
    const auto payload = reader.rest();
    return Bytes(payload.begin(), payload.end());
}

LocalRpcInfo LocalRpcClient::info() const {
    const auto response = exchange(Operation::info, {});
    Reader reader(response);
    LocalRpcInfo result{reader.hash(), reader.integer<std::uint64_t>(), reader.integer<std::uint64_t>()};
    reader.finish();
    if (result.pending_count > MAX_MEMPOOL_TXS) throw Error("Invalid local RPC pending count");
    return result;
}

PrivateIndexCollectionReport LocalRpcClient::collect_private_indexes(Milliseconds timeout) const {
    if (timeout.count() <= 0 || timeout > LOCAL_RPC_COLLECTION_TIMEOUT)
        throw Error("Local RPC collection timeout must be in 1..300000 ms");
    const auto response = exchange(Operation::collect_private_indexes, {}, timeout);
    Reader reader(response);
    PrivateIndexCollectionReport result{collection_read(reader), collection_read(reader)};
    reader.finish();
    if (!result.owner && !result.metadata)
        throw Error("Local RPC collection report has no enabled index");
    return result;
}

TransactionObservation LocalRpcClient::transaction_status(const Hash& id) const {
    if (is_zero(id)) throw Error("Transaction status requires a nonzero transaction ID");
    const auto response = exchange(Operation::transaction_status, id);
    Reader reader(response);
    const auto result = transaction_observation_read(reader, id);
    reader.finish();
    return result;
}

PaymentObservation LocalRpcClient::payment_status(const Transaction& tx) const {
    if (tx.network != network_ || tx.coinbase || tx.inputs.empty() || tx.inputs.size() > MAX_INPUTS)
        throw Error("Payment status requires a payment for the selected network");
    const auto id = transaction_id(tx);
    Bytes response;
    try {
        response = exchange(Operation::payment_status, encode_transaction(tx));
    } catch (const RequestRejected&) {
        // Older servers can still check the exact ID. There is no input observation.
        return {transaction_status(id), std::nullopt};
    }
    Reader reader(response);
    const auto result = transaction_observation_read(reader, id);
    const auto inputs = reader.integer<Byte>();
    reader.finish();
    if (inputs > static_cast<Byte>(PaymentInputState::reserved) ||
        (inputs != 0) != (result.status == TransactionStatus::unknown))
        throw Error("Invalid local RPC payment input state");
    if (inputs == 0) return {result, std::nullopt};
    return {result, static_cast<PaymentInputState>(inputs)};
}

BlockHeader LocalRpcClient::mining_header(std::uint32_t network, const Hash& genesis) const {
    Writer request;
    request.integer(network);
    request.hash(genesis);
    const auto header = decode_header(exchange(Operation::mining_header, request.data));
    if (header.network != network || header.nonce != 0 || header.height == 0 || is_zero(header.previous))
        throw Error("Invalid local RPC mining header");
    return header;
}

Block LocalRpcClient::mining_template(std::uint32_t network, const Hash& genesis) const {
    Writer request;
    request.integer(network);
    request.hash(genesis);
    auto block = decode_block(exchange(Operation::mining_template, request.data));
    if (block.header.network != network || block.header.nonce != 0 || block.header.height == 0 ||
        is_zero(block.header.previous) || block.transactions.empty() ||
        merkle_root(block.transactions) != block.header.merkle)
        throw Error("Invalid local RPC mining template");
    return block;
}

std::optional<Hash> LocalRpcClient::submit_mining_proof(const BlockHeader& solved, const Hash& genesis) const {
    auto template_header = solved;
    template_header.nonce = 0;
    Writer request;
    request.integer(solved.network);
    request.hash(genesis);
    request.hash(block_id(template_header));
    request.integer(solved.nonce);
    const auto response = exchange(Operation::mining_proof, request.data);
    Reader reader(response);
    const auto id = reader.flag() ? std::optional<Hash>(reader.hash()) : std::nullopt;
    reader.finish();
    if (id && *id != block_id(solved)) throw Error("Local RPC mining acknowledgment differs from the solved header");
    return id;
}

LocalMiningRange LocalRpcClient::allocate_mining_range(std::uint32_t network, const Hash& genesis) const {
    Writer request;
    request.integer(network);
    request.hash(genesis);
    const auto response = exchange(Operation::mining_allocate, request.data);
    Reader reader(response);
    if (reader.integer<std::uint32_t>() != network || reader.hash() != genesis)
        throw Error("Local RPC mining allocation network or genesis mismatch");
    const auto epoch = reader.hash();
    const auto first = reader.integer<std::uint64_t>();
    const auto count = reader.integer<std::uint64_t>();
    const auto header = decode_header(reader.rest());
    if (header.version != 1 || header.network != network || header.nonce != 0 || header.height == 0 ||
        is_zero(header.previous) || is_zero(epoch) || count != LOCAL_MINING_RANGE_NONCES ||
        !mining_range_contains(first, first))
        throw Error("Invalid local RPC mining allocation");
    return {header, epoch, first, count};
}

std::optional<Hash> LocalRpcClient::submit_mining_range_proof(const BlockHeader& solved, const Hash& genesis,
                                                              const Hash& epoch, std::uint64_t first) const {
    if (is_zero(epoch) || !mining_range_contains(first, solved.nonce))
        throw Error("Mining proof outside the specified nonce range");
    auto template_header = solved;
    template_header.nonce = 0;
    Writer request;
    request.integer(solved.network);
    request.hash(genesis);
    request.hash(block_id(template_header));
    request.hash(epoch);
    request.integer(first);
    request.integer(solved.nonce);
    const auto response = exchange(Operation::mining_range_proof, request.data);
    Reader reader(response);
    if (reader.integer<std::uint32_t>() != solved.network || reader.hash() != genesis)
        throw Error("Local RPC mining proof network or genesis mismatch");
    const auto id = reader.flag() ? std::optional<Hash>(reader.hash()) : std::nullopt;
    reader.finish();
    if (id && *id != block_id(solved)) throw Error("Local RPC mining acknowledgment differs from the solved header");
    return id;
}

WatchBalance LocalRpcClient::watch_balance(const WatchOwners& owners) const {
    Writer writer;
    owners_write(writer, owners);
    const auto response = exchange(Operation::balance, writer.data);
    Reader reader(response);
    WatchBalance result{reader.hash(), reader.integer<std::uint64_t>(), reader.amount(), reader.amount()};
    reader.finish();
    if (result.mature_next_block > result.confirmed) throw Error("Invalid local RPC balance");
    return result;
}

PendingHistory LocalRpcClient::watch_pending(const WatchOwners& owners) const {
    Writer writer;
    owners_write(writer, owners);
    const auto response = exchange(Operation::pending, writer.data);
    Reader reader(response);
    PendingHistory result{reader.hash(), reader.integer<std::uint64_t>(), {}};
    const auto count = reader.count(MAX_MEMPOOL_TXS, Hash{}.size() + 16);
    result.entries.reserve(count);
    for (std::size_t i = 0; i < count; ++i)
        result.entries.push_back({reader.hash(), reader.amount(), reader.amount()});
    reader.finish();
    return result;
}

WatchUtxoPage LocalRpcClient::watch_utxos(const WatchOwners& owners, std::uint64_t count,
                                         std::optional<WatchUtxoCursor> cursor) const {
    check_utxo_count(count);
    Writer writer;
    owners_write(writer, owners);
    writer.integer(count);
    cursor_write(writer, cursor);
    const auto response = exchange(Operation::utxos, writer.data);
    Reader reader(response);
    WatchUtxoPage result{reader.hash(), reader.hash(), reader.integer<std::uint64_t>(), cursor_read(reader), {}};
    if (result.owner_set != owners.commitment() || (cursor && cursor->tip != result.tip))
        throw Error("Local RPC UTXO snapshot mismatch");
    const auto entries = reader.count(static_cast<std::size_t>(count), 2 * Hash{}.size() + 4 + 16 + 3);
    result.entries.reserve(entries);
    for (std::size_t i = 0; i < entries; ++i) {
        WatchUtxoEntry entry{key_read(reader), reader.amount(), reader.integer<std::uint64_t>(),
                             reader.flag(), reader.flag(), reader.flag()};
        if (!owners.contains(entry.key.owner) || entry.amount == 0 || entry.height > result.tip_height ||
            (cursor && !(cursor->after < entry.key)) ||
            (!result.entries.empty() && !(result.entries.back().key < entry.key)))
            throw Error("Invalid local RPC UTXO entry");
        result.entries.push_back(entry);
    }
    reader.finish();
    if (result.cursor && (result.entries.empty() || result.cursor->owner_set != result.owner_set ||
        result.cursor->tip != result.tip || result.cursor->after != result.entries.back().key))
        throw Error("Invalid local RPC UTXO continuation");
    return result;
}

WatchHistoryPage LocalRpcClient::watch_history(const WatchOwners& owners, std::uint64_t first,
                                              std::uint64_t count, std::optional<Hash> expected_tip) const {
    check_history_count(first, count);
    Writer writer;
    owners_write(writer, owners);
    writer.integer(first);
    writer.integer(count);
    writer.flag(expected_tip.has_value());
    if (expected_tip) writer.hash(*expected_tip);
    const auto response = exchange(Operation::history, writer.data);
    Reader reader(response);
    HistoryPage page{reader.hash(), reader.integer<std::uint64_t>(), reader.integer<std::uint64_t>(),
                     std::nullopt, {}};
    if (reader.flag()) page.next_height = reader.integer<std::uint64_t>();
    if (page.first_height != first || (expected_tip && page.tip != *expected_tip))
        throw Error("Local RPC history snapshot mismatch");
    const auto entries = reader.count(static_cast<std::size_t>(std::min(max_history_entries,
        count * (MAX_BLOCK_SIGNATURES + 1))), 2 * Hash{}.size() + 33);
    page.entries.reserve(entries);
    for (std::size_t i = 0; i < entries; ++i) {
        HistoryEntry entry{reader.hash(), reader.hash(), reader.integer<std::uint64_t>(),
            reader.integer<std::uint64_t>(), reader.flag(), reader.amount(), reader.amount()};
        if (entry.height < first || entry.height > page.tip_height || entry.height - first >= count ||
            entry.confirmations != page.tip_height - entry.height + 1 ||
            (!page.entries.empty() && entry.height < page.entries.back().height))
            throw Error("Invalid local RPC history entry");
        page.entries.push_back(entry);
    }
    reader.finish();
    if (page.next_height && (*page.next_height <= first || *page.next_height - first != count ||
        *page.next_height > page.tip_height))
        throw Error("Invalid local RPC history continuation");
    return {owners, std::move(page)};
}

OwnerFirstReceipts LocalRpcClient::watch_first_receipts(const WatchOwners& owners, std::uint64_t first,
        std::uint64_t count, const Hash& expected_tip) const {
    check_history_count(first, count);
    Writer writer;
    owners_write(writer, owners);
    writer.hash(expected_tip);
    writer.integer(first);
    writer.integer(count);
    const auto response = exchange(Operation::first_receipts, writer.data);
    Reader reader(response);
    OwnerFirstReceipts result{reader.hash(), reader.integer<std::uint64_t>(), {}};
    if (result.tip != expected_tip || first > result.tip_height ||
        count - 1 > result.tip_height - first || reader.hash() != owners.commitment() ||
        reader.integer<std::uint64_t>() != first || reader.integer<std::uint64_t>() != count)
        throw Error("Local RPC receipt snapshot mismatch");
    result.entries.reserve(owners.values().size());
    for (const auto& owner : owners.values()) {
        const auto height = reader.integer<std::uint64_t>();
        if (height != 0 && (height < first || height - first >= count))
            throw Error("Invalid local RPC receipt height");
        result.entries.push_back({owner, height == 0 ? std::nullopt : std::optional(height)});
    }
    reader.finish();
    return result;
}

PaymentRequest LocalRpcClient::prepare_payment(const Hash& owner, const Hash& recipient,
                                                Amount amount, Amount fee) const {
    if (network_ != REGTEST_NETWORK) throw Error("Single-owner payment preparation is regtest only");
    Writer writer;
    writer.hash(owner);
    writer.hash(recipient);
    writer.integer(amount);
    writer.integer(fee);
    const auto response = exchange(Operation::prepare, writer.data);
    auto request = decode_payment_request(response);
    const auto intent = inspect_payment_request(request).intent;
    if (request.mode != PaymentRequestMode::single_owner || intent.owner != owner ||
        intent.recipient != recipient || intent.amount != amount || intent.fee != fee)
        throw Error("Local RPC payment preparation intent mismatch");
    return request;
}

PaymentRequest LocalRpcClient::prepare_payment(const WatchOwners& owners, const Hash& change_owner,
                                                const Hash& recipient, Amount amount, Amount fee) const {
    if (!owners.contains(change_owner)) throw Error("Local RPC change owner not in requested set");
    Writer writer;
    owners_write(writer, owners);
    writer.hash(change_owner);
    writer.hash(recipient);
    writer.integer(amount);
    writer.integer(fee);
    auto request = decode_payment_request(exchange(Operation::prepare_multi, writer.data), network_);
    const auto checked = inspect_payment_request(request, network_);
    if (request.mode != PaymentRequestMode::multi_owner || checked.intent.recipient != recipient ||
        checked.intent.amount != amount || checked.intent.fee != fee ||
        (request.transaction.outputs.size() == 2 && request.transaction.outputs[1].owner != change_owner) ||
        !std::all_of(checked.prevouts.begin(), checked.prevouts.end(),
                     [&](const auto& output) { return owners.contains(output.owner); }))
        throw Error("Local RPC multi-owner payment preparation intent mismatch");
    return request;
}

PaymentRequest LocalRpcClient::prepare_payment_batches(std::span<const Hash> owners,
        const Hash& expected_tip, const Hash& change_owner, const Hash& recipient,
        Amount amount, Amount fee) const {
    return prepare_manifest(owners, expected_tip, change_owner, recipient, amount, fee, false);
}

PaymentRequest LocalRpcClient::prepare_payment_batches_at_rate(std::span<const Hash> owners,
        const Hash& expected_tip, const Hash& change_owner, const Hash& recipient,
        Amount amount, Amount rate_per_kb) const {
    return prepare_manifest(owners, expected_tip, change_owner, recipient, amount, rate_per_kb, true);
}

PaymentRequest LocalRpcClient::prepare_payment_batches_economical(std::span<const Hash> owners,
        const Hash& expected_tip, const Hash& change_owner, const Hash& recipient,
        Amount amount, const EconomicalPaymentPolicy& policy) const {
    return prepare_manifest(owners, expected_tip, change_owner, recipient, amount, policy.rate_per_kb, true, &policy);
}

PaymentRequest LocalRpcClient::prepare_manifest(std::span<const Hash> owners,
        const Hash& expected_tip, const Hash& change_owner, const Hash& recipient,
        Amount amount, Amount fee_or_rate, bool rate_based, const EconomicalPaymentPolicy* policy) const {
    if (owners.empty() || owners.size() > MAX_LOCAL_RPC_PAYMENT_OWNERS)
        throw Error("Local RPC payment manifest owner count exceeds limit");
    std::vector<Hash> manifest(owners.begin(), owners.end());
    std::sort(manifest.begin(), manifest.end());
    validate_payment_manifest(manifest);
    const auto minimum_fee = rate_based ? quote_fee(1, 1, fee_or_rate).fee : fee_or_rate;
    validate_batch_intent(manifest, expected_tip, change_owner, recipient, amount, minimum_fee);
    if (policy) {
        const auto costs = wallet_fee_costs(*policy);
        if (amount < costs.dust_threshold || minimum_fee > policy->max_fee)
            throw Error("payment exceeds economical fee policy");
    }
    Writer writer;
    writer.integer(static_cast<std::uint32_t>(manifest.size()));
    for (const auto& owner : manifest) writer.hash(owner);
    writer.hash(expected_tip);
    writer.hash(change_owner);
    writer.hash(recipient);
    writer.integer(amount);
    writer.integer(fee_or_rate);
    if (policy) {
        writer.integer(policy->future_rate_per_kb);
        writer.integer(policy->max_fee);
        writer.integer(policy->max_no_change_excess);
        writer.integer(static_cast<std::uint32_t>(policy->max_inputs));
        writer.flag(policy->consolidate);
    }
    const auto response = exchange(policy ? Operation::prepare_batches_economical :
        rate_based ? Operation::prepare_batches_rate : Operation::prepare_batches, writer.data);
    Reader reader(response);
    if (reader.hash() != expected_tip || reader.hash() != payment_manifest_commitment(manifest))
        throw Error("Local RPC payment preparation snapshot mismatch");
    auto request = decode_payment_request(reader.rest(), network_);
    const auto checked = inspect_payment_request(request, network_);
    const auto fee = policy ? inspect_economical_payment(request, *policy, network_).terms.fee :
        rate_based ? quote_fee(request.transaction.inputs.size(),
        request.transaction.outputs.size(), fee_or_rate).fee : fee_or_rate;
    if (request.mode != PaymentRequestMode::multi_owner || checked.intent.recipient != recipient ||
        checked.intent.amount != amount || checked.intent.fee != fee ||
        (request.transaction.outputs.size() == 2 && request.transaction.outputs[1].owner != change_owner) ||
        !std::all_of(checked.prevouts.begin(), checked.prevouts.end(), [&](const auto& output) {
            return std::binary_search(manifest.begin(), manifest.end(), output.owner);
        }))
        throw Error("Local RPC payment manifest preparation intent mismatch");
    return request;
}

FeeObservation LocalRpcClient::fee_observe(std::uint64_t blocks, std::optional<Hash> expected_tip) const {
    if (blocks == 0 || blocks > MAX_FEE_OBSERVATION_BLOCKS) throw Error("Invalid local RPC fee window");
    Writer writer;
    writer.integer(blocks);
    writer.flag(expected_tip.has_value());
    if (expected_tip) writer.hash(*expected_tip);
    const auto response = exchange(Operation::observe_fee, writer.data);
    Reader reader(response);
    FeeObservation result;
    result.tip = reader.hash();
    result.tip_height = reader.integer<std::uint64_t>();
    result.scanned_blocks = reader.integer<std::uint64_t>();
    result.sample_blocks = reader.integer<std::uint64_t>();
    result.transactions = reader.integer<std::uint64_t>();
    result.total_fee = reader.integer<std::uint64_t>();
    result.total_bytes = reader.integer<std::uint64_t>();
    if (reader.flag()) result.rate_per_kb = reader.integer<Amount>();
    const auto status = reader.integer<Byte>();
    reader.finish();
    if (status > static_cast<Byte>(FeeObservationStatus::observed) ||
        (expected_tip && result.tip != *expected_tip) || is_zero(result.tip) ||
        result.scanned_blocks != std::min(blocks, result.tip_height) ||
        result.sample_blocks > result.scanned_blocks || result.sample_blocks > result.transactions ||
        result.transactions > result.sample_blocks * MAX_BLOCK_SIGNATURES ||
        result.total_fee > result.sample_blocks * MAX_MONEY ||
        result.total_bytes > result.sample_blocks * MAX_BLOCK_BYTES)
        throw Error("Invalid local RPC fee observation bounds");
    result.status = static_cast<FeeObservationStatus>(status);
    if (result.transactions == 0) {
        if (result.rate_per_kb || result.total_fee != 0 || result.total_bytes != 0 ||
            result.status != FeeObservationStatus::no_data)
            throw Error("Invalid empty local RPC fee observation");
        return result;
    }
    const auto expected_status = result.transactions < MIN_FEE_OBSERVATION_TRANSACTIONS ||
        result.sample_blocks < MIN_FEE_OBSERVATION_SAMPLE_BLOCKS
        ? FeeObservationStatus::low_sample : FeeObservationStatus::observed;
    const auto minimum_bytes = quote_fee(1, 1, 0).bytes;
    if (!result.rate_per_kb || result.total_bytes < result.transactions * minimum_bytes ||
        result.status != expected_status)
        throw Error("Invalid local RPC fee observation sample");
    // The validated byte and fee bounds keep both products representable.
    const auto quotient = result.total_fee / result.total_bytes;
    const auto remainder = (result.total_fee % result.total_bytes) * 1000;
    const auto rate = quotient * 1000 + remainder / result.total_bytes +
        (remainder % result.total_bytes != 0 ? 1 : 0);
    if (*result.rate_per_kb != rate) throw Error("Invalid local RPC fee observation rate");
    return result;
}

ConfirmationFeeEstimate LocalRpcClient::fee_estimate(std::uint64_t target, std::optional<Hash> expected_tip) const {
    if (target == 0 || target > MAX_CONFIRMATION_FEE_TARGET)
        throw Error("Invalid local RPC confirmation fee target");
    Writer writer;
    writer.integer(target);
    writer.flag(expected_tip.has_value());
    if (expected_tip) writer.hash(*expected_tip);
    const auto response = exchange(Operation::estimate_fee, writer.data);
    Reader reader(response);
    ConfirmationFeeEstimate result;
    result.tip = reader.hash();
    result.tip_height = reader.integer<std::uint64_t>();
    for (auto* value : {&result.target, &result.history_start_height, &result.observations,
            &result.successes, &result.removed, &result.immature, &result.unknown_pending,
            &result.sample_count, &result.sample_successes, &result.sample_admission_blocks,
            &result.sample_confirmation_blocks, &result.tail_count, &result.tail_successes})
        *value = reader.integer<std::uint64_t>();
    if (reader.flag()) result.rate_per_kb = reader.amount();
    const auto status = reader.integer<Byte>();
    reader.finish();
    if (status > static_cast<Byte>(ConfirmationFeeStatus::estimated) ||
        is_zero(result.tip) || (expected_tip && *expected_tip != result.tip) ||
        result.target != target || result.history_start_height > result.tip_height ||
        result.observations > MAX_CONFIRMATION_FEE_RECORDS ||
        result.immature > MAX_CONFIRMATION_FEE_RECORDS - result.observations ||
        result.successes > result.observations || result.removed > result.observations - result.successes ||
        result.unknown_pending > MAX_MEMPOOL_TXS ||
        (result.tip_height - result.history_start_height < target && result.observations != 0))
        throw Error("Invalid local RPC confirmation fee estimate bounds");
    result.status = static_cast<ConfirmationFeeStatus>(status);
    if (result.status != ConfirmationFeeStatus::estimated) {
        if (result.rate_per_kb || result.sample_count || result.sample_successes ||
            result.sample_admission_blocks || result.sample_confirmation_blocks ||
            result.tail_count || result.tail_successes ||
            (result.status == ConfirmationFeeStatus::unknown_pending && result.unknown_pending == 0) ||
            (result.status == ConfirmationFeeStatus::insufficient_samples && result.unknown_pending != 0) ||
            (result.status == ConfirmationFeeStatus::unavailable &&
                (result.observations || result.immature || result.successes || result.removed)))
            throw Error("Invalid unavailable local RPC confirmation fee estimate");
        return result;
    }
    if (!result.rate_per_kb || result.unknown_pending != 0 ||
        (*result.rate_per_kb != 0 && (*result.rate_per_kb & (*result.rate_per_kb - 1)) != 0) ||
        *result.rate_per_kb > MAX_MONEY * 1000 / quote_fee(1, 1, 0).bytes ||
        result.sample_count < MIN_CONFIRMATION_FEE_SAMPLES || result.sample_count > result.observations ||
        result.sample_successes > result.sample_count || result.sample_successes > result.successes ||
        result.sample_admission_blocks < MIN_CONFIRMATION_FEE_BLOCKS ||
        result.sample_admission_blocks > std::min(result.sample_count, CONFIRMATION_FEE_WINDOW) ||
        result.sample_confirmation_blocks < MIN_CONFIRMATION_FEE_BLOCKS ||
        result.sample_confirmation_blocks > std::min(result.sample_successes, CONFIRMATION_FEE_WINDOW) ||
        result.tail_count < result.sample_count || result.tail_count > result.observations ||
        result.tail_successes < result.sample_successes || result.tail_successes > result.successes ||
        result.tail_successes > result.tail_count ||
        result.tail_count - result.tail_successes < result.sample_count - result.sample_successes ||
        result.observations - result.successes < result.tail_count - result.tail_successes ||
        result.sample_successes * 100 < result.sample_count * CONFIRMATION_FEE_SUCCESS_PERCENT ||
        result.tail_successes * 100 < result.tail_count * CONFIRMATION_FEE_SUCCESS_PERCENT)
        throw Error("Invalid local RPC confirmation fee estimate evidence");
    return result;
}

Hash LocalRpcClient::submit(const Transaction& tx, const Hash& expected_txid) const {
    if (tx.network != network_) throw Error("Local RPC transaction belongs to a different network");
    if (transaction_id(tx) != expected_txid) throw Error("Local RPC transaction ID mismatch");
    Writer writer;
    writer.hash(expected_txid);
    writer.append(encode_transaction(tx));
    const auto response = exchange(Operation::submit, writer.data);
    Reader reader(response);
    const auto id = reader.hash();
    reader.finish();
    if (id != expected_txid) throw Error("Local RPC submission acknowledgement mismatch");
    return id;
}

Hash LocalRpcClient::replace_pending(const Hash& old_id, const Transaction& tx,
        const Hash& expected_id, Amount expected_fee) const {
    if (tx.network != network_ || transaction_id(tx) != expected_id || old_id == expected_id || expected_fee > MAX_MONEY)
        throw Error("Local RPC replacement does not match the reviewed network, IDs or fee");
    Writer writer;
    writer.hash(old_id);
    writer.hash(expected_id);
    writer.integer(expected_fee);
    writer.append(encode_transaction(tx));
    Bytes response;
    try {
        response = exchange(Operation::replace_pending, writer.data);
    } catch (const Error& error) {
        throw Error(std::string("Local RPC replacement not acknowledged; check both transaction IDs before retrying: ") + error.what());
    }
    Reader reader(response);
    const auto id = reader.hash();
    reader.finish();
    if (id != expected_id) throw Error("Local RPC replacement acknowledgement mismatch");
    return id;
}

PaymentRequest LocalRpcClient::pending_payment_request(const Hash& id) const {
    if (is_zero(id)) throw Error("Local RPC fee bump requires a nonzero transaction ID");
    const auto response = exchange(Operation::pending_payment_request, id);
    auto request = decode_payment_request(response, network_);
    if (request.mode != PaymentRequestMode::multi_owner || transaction_id(request.transaction) != id)
        throw Error("Local RPC pending payment differs from the requested transaction");
    return request;
}
} // namespace cupid
