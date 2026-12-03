// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/local_rpc.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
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
constexpr Byte version = 1;
enum Operation : Byte { info = 1, balance = 2, pending = 3, utxos = 4, history = 5, submit = 6, prepare = 7 };
constexpr Byte ok = 0, rejected = 1;
constexpr auto max_history_entries = MAX_HISTORY_BLOCKS * (MAX_BLOCK_SIGNATURES + 1);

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

void check_history_count(std::uint64_t first, std::uint64_t count) {
    if (first == 0 || count == 0 || count > MAX_HISTORY_BLOCKS)
        throw Error("Local RPC history range invalid");
}

void check_utxo_count(std::uint64_t count) {
    if (count == 0 || count > MAX_WATCH_UTXOS) throw Error("Local RPC UTXO count invalid");
}

void dispatch(Node& node, Byte operation, Reader& reader, Writer& reply) {
    switch (operation) {
    case Operation::info:
        reader.finish();
        tip_write(reply, node.chain().tip(), node.chain().tip_header().height);
        reply.integer(static_cast<std::uint64_t>(node.pending().size()));
        return;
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
    case Operation::submit: {
        const auto expected = reader.hash();
        const auto tx = decode_transaction(reader.rest());
        if (transaction_id(tx) != expected) throw Error("Local RPC transaction ID mismatch");
        reply.hash(node.submit(tx));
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
    default:
        throw Error("Unknown local RPC operation");
    }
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
    check_timeout(timeout);
    impl_ = std::make_unique<Impl>(directory, params, timeout);
}

LocalRpcServer::~LocalRpcServer() = default;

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
        const auto request = read_frame(peer.get(), MAX_LOCAL_RPC_REQUEST, deadline);
        Reader reader(request);
        if (reader.integer<Byte>() != version) throw Error("Unsupported local RPC version");
        const auto operation = reader.integer<Byte>();
        Writer reply;
        reply.integer(version);
        reply.integer(operation);
        reply.integer(ok);
        try {
            dispatch(impl.node, operation, reader, reply);
        } catch (const Error&) {
            // Do not return paths, provider details or other internal state.
            reply.data = {version, operation, rejected};
        }
        send_frame(peer.get(), reply.data, MAX_LOCAL_RPC_REPLY, deadline);
    } catch (const Error&) {
        // Authentication, framing and transport errors affect this peer only.
    }
    // Fatal storage failures must stop the service, not be hidden by a
    // per-request error. This throws if the node needs reopening.
    (void)impl.node.chain();
    return true;
}

LocalRpcClient::LocalRpcClient(std::filesystem::path directory, Milliseconds timeout)
    : directory_(std::move(directory)), timeout_(timeout) { check_timeout(timeout_); }

Bytes LocalRpcClient::exchange(Byte operation, std::span<const Byte> body) const {
    if (body.size() > MAX_LOCAL_RPC_REQUEST - 2) throw Error("Local RPC request exceeds limit");
    const auto deadline = Clock::now() + timeout_;
    const Directory directory(directory_, false);
    const auto fd = connect_peer(directory, deadline);
    Writer request;
    request.data = {version, operation};
    request.append(body);
    send_frame(fd.get(), request.data, MAX_LOCAL_RPC_REQUEST, deadline);
    if (::shutdown(fd.get(), SHUT_WR) != 0) throw Error("Cannot finish local RPC request");
    auto reply = read_frame(fd.get(), MAX_LOCAL_RPC_REPLY, deadline);
    Reader reader(reply);
    if (reader.integer<Byte>() != version || reader.integer<Byte>() != operation)
        throw Error("Local RPC reply version or operation mismatch");
    const auto status = reader.integer<Byte>();
    if (status == rejected) {
        reader.finish();
        throw Error("Local RPC request rejected by node");
    }
    if (status != ok) throw Error("Invalid local RPC reply status");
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

PaymentRequest LocalRpcClient::prepare_payment(const Hash& owner, const Hash& recipient,
                                                Amount amount, Amount fee) const {
    Writer writer;
    writer.hash(owner);
    writer.hash(recipient);
    writer.integer(amount);
    writer.integer(fee);
    const auto response = exchange(Operation::prepare, writer.data);
    auto request = decode_payment_request(response);
    const auto intent = inspect_payment_request(request).intent;
    if (intent.owner != owner || intent.recipient != recipient || intent.amount != amount || intent.fee != fee)
        throw Error("Local RPC payment preparation intent mismatch");
    return request;
}

Hash LocalRpcClient::submit(const Transaction& tx, const Hash& expected_txid) const {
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
} // namespace cupid
