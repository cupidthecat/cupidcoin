// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#ifndef CUPID_TEST_OLD_SERVER
#include "../src/network_io.hpp"
#endif

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <limits>
#include <new>
#include <poll.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

// Only the child server enables these link wrappers. Shared lock-free counters
// observe real socket work without adding an interface to the production node.
namespace test_io {
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
constexpr std::size_t RECORDS = 128;
struct PeerRecord {
    std::atomic<int> fd{-1};
    std::atomic<std::uint64_t> accepted_ns{0};
    std::atomic<std::uint64_t> received{0}, sent{0}, closed{0};
};
struct Counters {
    std::atomic<std::uint64_t> accepted{0}, closed{0}, active{0}, peak_active{0}, reused{0};
    std::atomic<std::uint64_t> polls_at_cap{0}, listener_at_cap{0}, first_received_at_poll{0};
    std::atomic<std::uint64_t> max_accept_calls{0}, max_io_bytes{0}, max_io_calls{0};
    std::atomic<std::uint64_t> max_send_request{0}, max_recv_request{0};
    std::atomic<std::uint64_t> short_sends{0}, short_reads{0}, injected_again{0}, real_again{0};
    std::atomic<std::uint64_t> block_first_output{0}, instrumentation_error{0};
    std::atomic<std::uint64_t> accept_attempts{0}, first_attempt_ns{0}, inject_accept_failure{0}, polls{0};
    std::array<PeerRecord, RECORDS> peers;
};
struct LocalPeer {
    int fd = -1;
    std::size_t record = 0;
    std::uint64_t bytes = 0, calls = 0, send_calls = 0;
};
Counters* counters = nullptr;
std::array<LocalPeer, RECORDS> peers;
std::size_t peer_limit = 0, send_chunk = 0, recv_chunk = 0;
std::uint64_t accept_calls = 0;
int listener = -1;
int first_send_buffer = 0;
bool synthetic_again = false;
void maximum(std::atomic<std::uint64_t>& value, std::uint64_t candidate) {
    if (candidate > value.load()) value.store(candidate);
}
LocalPeer* find(int fd) {
    if (!counters || fd < 0) return nullptr;
    const auto found = std::find_if(peers.begin(), peers.end(), [&](const auto& peer) { return peer.fd == fd; });
    return found == peers.end() ? nullptr : &*found;
}
void finish_round() {
    if (!counters) return;
    maximum(counters->max_accept_calls, accept_calls);
    accept_calls = 0;
    for (auto& peer : peers) {
        maximum(counters->max_io_bytes, peer.bytes);
        maximum(counters->max_io_calls, peer.calls);
        peer.bytes = 0;
        peer.calls = 0;
    }
}
void begin(Counters& shared, std::size_t cap, std::size_t writes = 0, std::size_t reads = 0,
           bool again = false, int send_buffer = 0) {
    counters = &shared;
    peer_limit = cap;
    send_chunk = writes;
    recv_chunk = reads;
    synthetic_again = again;
    first_send_buffer = send_buffer;
    peers.fill(LocalPeer{});
    listener = -1;
    accept_calls = 0;
}
void account(LocalPeer& peer, ssize_t result, bool send) {
    if (result > 0) {
        peer.bytes += static_cast<std::uint64_t>(result);
        auto& record = counters->peers[peer.record];
        if (send) record.sent.fetch_add(static_cast<std::uint64_t>(result));
        else record.received.fetch_add(static_cast<std::uint64_t>(result));
    } else if (result < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        counters->real_again.fetch_add(1);
    }
}
}

extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" ssize_t __real_send(int, const void*, std::size_t, int);
extern "C" ssize_t __real_recv(int, void*, std::size_t, int);
extern "C" int __real_close(int);
extern "C" int __real_poll(pollfd*, nfds_t, int);

extern "C" int __wrap_accept4(int fd, sockaddr* address, socklen_t* size, int flags) {
    using namespace test_io;
    std::uint64_t attempt_ns = 0;
    if (counters) {
        listener = fd;
        ++accept_calls;
        attempt_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
        if (counters->accept_attempts.fetch_add(1) == 0) counters->first_attempt_ns.store(attempt_ns);
        if (counters->inject_accept_failure.exchange(0) != 0) {
            errno = ECONNABORTED;
            return -1;
        }
    }
    const auto accepted = __real_accept4(fd, address, size, flags);
    if (accepted < 0 || !counters) return accepted;
    const auto record = static_cast<std::size_t>(counters->accepted.load());
    const auto slot = std::find_if(peers.begin(), peers.end(), [](const auto& peer) { return peer.fd < 0; });
    if (record >= RECORDS || slot == peers.end()) {
        counters->instrumentation_error.fetch_add(1);
        return accepted;
    }
    for (std::size_t i = 0; i < record; ++i)
        if (counters->peers[i].fd.load() == accepted) { counters->reused.fetch_add(1); break; }
    *slot = LocalPeer{accepted, record, 0, 0, 0};
    counters->peers[record].fd.store(accepted);
    counters->peers[record].accepted_ns.store(attempt_ns);
    const auto active = counters->active.fetch_add(1) + 1;
    maximum(counters->peak_active, active);
    counters->accepted.store(record + 1);
    if (record == 0 && first_send_buffer != 0 &&
        ::setsockopt(accepted, SOL_SOCKET, SO_SNDBUF, &first_send_buffer, sizeof(first_send_buffer)) != 0)
        counters->instrumentation_error.fetch_add(1);
    return accepted;
}
extern "C" ssize_t __wrap_send(int fd, const void* bytes, std::size_t size, int flags) {
    using namespace test_io;
    auto* peer = find(fd);
    if (!peer) return __real_send(fd, bytes, size, flags);
    ++peer->calls;
    ++peer->send_calls;
    maximum(counters->max_send_request, size);
    if ((peer->record == 0 && counters->block_first_output.load() != 0) ||
        (synthetic_again && peer->send_calls % 3 == 2)) {
        counters->injected_again.fetch_add(1);
        errno = EAGAIN;
        return -1;
    }
    const auto requested = send_chunk == 0 ? size : std::min(size, send_chunk);
    const auto result = __real_send(fd, bytes, requested, flags);
    if (result > 0 && static_cast<std::size_t>(result) < size) counters->short_sends.fetch_add(1);
    account(*peer, result, true);
    return result;
}
extern "C" ssize_t __wrap_recv(int fd, void* bytes, std::size_t size, int flags) {
    using namespace test_io;
    auto* peer = find(fd);
    if (!peer) return __real_recv(fd, bytes, size, flags);
    ++peer->calls;
    maximum(counters->max_recv_request, size);
    const auto requested = recv_chunk == 0 ? size : std::min(size, recv_chunk);
    const auto result = __real_recv(fd, bytes, requested, flags);
    if (result > 0 && static_cast<std::size_t>(result) < size) counters->short_reads.fetch_add(1);
    account(*peer, result, false);
    return result;
}
extern "C" int __wrap_close(int fd) {
    using namespace test_io;
    auto* peer = find(fd);
    const auto result = __real_close(fd);
    if (peer && result == 0) {
        maximum(counters->max_io_bytes, peer->bytes);
        maximum(counters->max_io_calls, peer->calls);
        counters->peers[peer->record].closed.store(1);
        counters->closed.fetch_add(1);
        counters->active.fetch_sub(1);
        *peer = LocalPeer{};
    }
    return result;
}
extern "C" int __wrap_poll(pollfd* descriptors, nfds_t count, int timeout) {
    using namespace test_io;
    if (counters) {
        finish_round();
        counters->polls.fetch_add(1);
        counters->first_received_at_poll.store(counters->peers[0].received.load());
        if (counters->active.load() >= peer_limit) {
            counters->polls_at_cap.fetch_add(1);
            for (nfds_t i = 0; i < count; ++i)
                if (descriptors[i].fd == listener && (descriptors[i].events & POLLIN) != 0)
                    counters->listener_at_cap.fetch_add(1);
        }
    }
    return __real_poll(descriptors, count, timeout);
}

namespace {
using namespace cupid;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
constexpr std::array<Byte, 8> MAGIC{'C','P','R','P','2','P','0','1'};
constexpr Byte HELLO = 1, GETHEADERS = 2, BLOCK = 3, DONE = 4, TX = 5, ACK = 6;
constexpr Byte HEADERS = 7, GETBLOCK = 8, FAILURE = 255;
constexpr std::size_t FRAME_HEADER = 29, PEER_HEADERS = 58;
std::size_t checks = 0;
void require(bool condition, std::string_view label) {
    if (!condition) throw Error("test failed: " + std::string(label));
    ++checks;
}
class Directory {
public:
    Directory() {
        char name[] = "/tmp/cupidcoin-server-XXXXXX";
        const auto* path_name = ::mkdtemp(name);
        if (!path_name) throw Error("cannot create server test directory");
        path = path_name;
    }
    ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};
class SharedCounters {
public:
    SharedCounters() {
        storage_ = ::mmap(nullptr, sizeof(test_io::Counters), PROT_READ | PROT_WRITE,
                          MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (storage_ == MAP_FAILED) throw Error("cannot create shared server observations");
        value_ = new(storage_) test_io::Counters{};
    }
    ~SharedCounters() { value_->~Counters(); ::munmap(storage_, sizeof(test_io::Counters)); }
    test_io::Counters& get() { return *value_; }
private:
    void* storage_ = nullptr;
    test_io::Counters* value_ = nullptr;
};
class Fd {
public:
    explicit Fd(int fd = -1) : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (this != &other) { reset(); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    int get() const { return fd_; }
    void reset() noexcept { if (fd_ >= 0) ::close(std::exchange(fd_, -1)); }
private:
    int fd_;
};
class Child {
public:
    template<class Action> explicit Child(Action action) {
        pid_ = ::fork();
        if (pid_ < 0) throw Error("cannot fork server fixture");
        if (pid_ == 0) {
            try { action(); test_io::finish_round(); ::_exit(0); }
            catch (const std::exception& error) {
                std::cerr << "server child: " << error.what() << '\n';
                ::_exit(80);
            }
        }
    }
    ~Child() {
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
            int status = 0;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
        }
    }
    bool running() {
        int status = 0;
        const auto result = ::waitpid(pid_, &status, WNOHANG);
        if (result == 0) return true;
        if (result == pid_) { pid_ = -1; return false; }
        if (result < 0 && errno == EINTR) return true;
        throw Error("cannot inspect server child");
    }
    void finish() {
        const auto end = Clock::now() + 5s;
        while (Clock::now() < end) {
            int status = 0;
            const auto result = ::waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                pid_ = -1;
                require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "server child exits successfully after draining peers");
                return;
            }
            if (result < 0 && errno != EINTR) throw Error("cannot wait for server child");
            std::this_thread::sleep_for(5ms);
        }
        throw Error("server did not finish its finite accepted-connection count");
    }
private:
    pid_t pid_ = -1;
};
sockaddr_in endpoint(std::uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    return address;
}
std::uint16_t free_port() {
    Fd socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    auto address = endpoint(0);
    if (socket.get() < 0 || ::bind(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
        throw Error("cannot allocate test port");
    socklen_t size = sizeof(address);
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&address), &size) != 0)
        throw Error("cannot inspect test port");
    return ntohs(address.sin_port);
}
Fd connect_raw(std::uint16_t port, int receive_buffer = 0) {
    const auto address = endpoint(port);
    const auto end = Clock::now() + 5s;
    while (Clock::now() < end) {
        Fd socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket.get() < 0) throw Error("cannot create test peer");
        if (receive_buffer != 0 &&
            ::setsockopt(socket.get(), SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer)) != 0)
            throw Error("cannot constrain slow-reader receive buffer");
        if (::connect(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) return socket;
        if (errno != ECONNREFUSED && errno != EINTR) throw Error("cannot connect test peer");
        std::this_thread::sleep_for(5ms);
    }
    throw Error("server did not start listening");
}
void ready(int fd, short events, Clock::time_point end) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
        if (left <= 0) throw Error("test peer I/O deadline expired");
        pollfd descriptor{fd, events, 0};
        const auto result = ::poll(&descriptor, 1, static_cast<int>(std::min<std::int64_t>(left, 5000)));
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) throw Error("test peer poll failed");
        if (result > 0) return;
    }
}
void send_all(int fd, std::span<const Byte> bytes, Clock::time_point end = Clock::now() + 3s) {
    while (!bytes.empty()) {
        ready(fd, POLLOUT, end);
        const auto count = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) throw Error("test peer send failed");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}
void receive_all(int fd, std::span<Byte> bytes, Clock::time_point end = Clock::now() + 3s) {
    while (!bytes.empty()) {
        ready(fd, POLLIN, end);
        const auto count = ::recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) throw Error("test peer received a truncated response");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}
void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<Byte>(value >> (8 * i)));
}
std::uint32_t get32(std::span<const Byte> bytes) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= std::uint32_t{bytes[i]} << (8 * i);
    return value;
}
Bytes frame(Byte type, std::span<const Byte> payload) {
    Bytes transcript;
    put32(transcript, REGTEST_NETWORK);
    transcript.push_back(type);
    transcript.insert(transcript.end(), payload.begin(), payload.end());
    const auto digest = tagged_hash("CupidCoin/wire/v1", transcript);
    Bytes result(MAGIC.begin(), MAGIC.end());
    result.push_back(type);
    put32(result, static_cast<std::uint32_t>(payload.size()));
    result.insert(result.end(), digest.begin(), digest.begin() + 16);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}
// These helpers are unused when only the old-library isolation control is built.
[[maybe_unused]] Bytes advertised(Byte type, std::uint32_t size) {
    auto result = frame(type, {});
    for (unsigned i = 0; i < 4; ++i) result[9 + i] = static_cast<Byte>(size >> (8 * i));
    return result;
}
Bytes hello(const ConsensusParams& params) {
    Bytes result;
    put32(result, 2);
    put32(result, params.network);
    const auto genesis = block_id(genesis_block(params).header);
    result.insert(result.end(), genesis.begin(), genesis.end());
    return result;
}
Bytes locator(const Hash& id) {
    Bytes result;
    put32(result, 1);
    result.insert(result.end(), id.begin(), id.end());
    return result;
}
Bytes headers(const Hash& anchor, std::span<const BlockHeader> values) {
    Bytes result(anchor.begin(), anchor.end());
    result.push_back(0);
    put32(result, static_cast<std::uint32_t>(values.size()));
    for (const auto& value : values) {
        const auto encoded = encode_header(value);
        result.insert(result.end(), encoded.begin(), encoded.end());
    }
    return result;
}
Bytes expect_frame(int fd, Byte type, Clock::time_point end = Clock::now() + 3s) {
    std::array<Byte, FRAME_HEADER> prefix{};
    receive_all(fd, prefix, end);
    const auto size = get32(std::span(prefix).subspan(9, 4));
    if (size > MAX_BLOCK_BYTES) throw Error("test peer response exceeds its bound");
    Bytes payload(size);
    receive_all(fd, payload, end);
    const auto expected = frame(type, payload);
    require(std::equal(prefix.begin(), prefix.end(), expected.begin()), "response type, size, magic and checksum agree");
    return payload;
}
void handshake(int fd, const ConsensusParams& params) {
    send_all(fd, frame(HELLO, hello(params)));
    require(expect_frame(fd, HELLO) == hello(params), "server acknowledges the admitted peer's greeting");
}
[[maybe_unused]] void expect_closed(int fd, Clock::time_point end = Clock::now() + 3s) {
    Byte value{};
    for (;;) {
        ready(fd, POLLIN, end);
        const auto count = ::recv(fd, &value, 1, MSG_DONTWAIT);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        require(count == 0 || (count < 0 && errno == ECONNRESET), "peer closes without extra or stale response bytes");
        return;
    }
}
template<class Predicate> void await_observation(Predicate predicate, std::string_view label) {
    const auto end = Clock::now() + 3s;
    while (!predicate() && Clock::now() < end) std::this_thread::sleep_for(1ms);
    require(predicate(), label);
}
[[maybe_unused]] void request_headers(int fd, const ConsensusParams& params, std::span<const BlockHeader> expected) {
    const auto genesis = block_id(genesis_block(params).header);
    send_all(fd, frame(GETHEADERS, locator(genesis)));
    require(expect_frame(fd, HEADERS) == headers(genesis, expected), "headers remain exact across scheduled peers");
}
void check_counts(const test_io::Counters& stats, std::size_t accepted, std::size_t cap) {
    require(stats.instrumentation_error.load() == 0, "test socket instrumentation retains every accepted descriptor");
    require(stats.accepted.load() == accepted && stats.closed.load() == accepted && stats.active.load() == 0,
            "finite service closes every accepted descriptor exactly once");
    require(stats.peak_active.load() <= cap, "service stays inside its live-peer cap");
}

void admitted_peer_isolation(const std::filesystem::path& base, const KeyPair& key) {
    ConsensusParams params;
    Hash tip{};
    const auto source_path = base / "source";
    {
        Node source(source_path, params);
        source.mine(key.owner());
        tip = source.chain().tip();
    }
    SharedCounters shared;
    auto& stats = shared.get();
    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        test_io::begin(stats, 16);
        serve(source, port, 2);
    });
    auto stalled = connect_raw(port);
    handshake(stalled.get(), params); // This response proves server-side admission.
    const auto request = frame(GETHEADERS, locator(block_id(genesis_block(params).header)));
    send_all(stalled.get(), std::span(request).first(10));
    Node healthy(base / "healthy", params);
    SyncLimits limits;
    limits.max_duration = 2500ms;
    const auto result = sync_peer(healthy, port, limits);
    require(result.stop == SyncStop::complete && result.new_blocks == 1 && healthy.chain().tip() == tip,
            "healthy peer completes while an admitted peer holds an incomplete request");
    require(stats.peers[0].closed.load() == 0 && server.running(),
            "finite accept limit drains the still-admitted peer after another peer completes");
    stalled.reset();
    server.finish();
    check_counts(stats, 2, 16);
}

#ifndef CUPID_TEST_OLD_SERVER
// ServeLimits-specific tests are excluded only when compiling the identical
// admission-barrier control against the previous library and its public header.
Block seed(const std::filesystem::path& directory, const KeyPair& key, const ConsensusParams& params = {}) {
    Node node(directory, params);
    return node.mine(key.owner());
}
void append(Bytes& left, std::span<const Byte> right) { left.insert(left.end(), right.begin(), right.end()); }
void close_page(int fd) { send_all(fd, frame(DONE, {})); expect_closed(fd); }
void check_quanta(const test_io::Counters& stats, const ServeLimits& limits) {
    require(stats.max_accept_calls.load() <= limits.max_accepts_per_round,
            "listener work stays within its per-round accept quantum");
    require(stats.max_io_bytes.load() <= limits.max_io_bytes_per_peer &&
                stats.max_send_request.load() <= limits.max_io_bytes_per_peer &&
                stats.max_recv_request.load() <= limits.max_io_bytes_per_peer,
            "combined receive/send progress and syscall requests respect the peer byte quantum");
    require(stats.max_io_calls.load() <= 16, "short transfers and EAGAIN respect the peer syscall-attempt quantum");
}

void accept_rate_window() {
    transport::AcceptRate rate(2);
    const auto start = Clock::time_point{};
    require(rate.consume(start) && rate.consume(start + 250ms), "accept window permits its configured burst");
    require(!rate.consume(start + 999ms) && rate.ready_at() == start + 1s,
            "no third attempt fits inside the rolling second");
    require(rate.consume(start + 1s) && !rate.consume(start + 1249ms) &&
                rate.ready_at() == start + 1250ms,
            "each slot returns at its own deadline, not a fixed-window reset");
    require(rate.consume(start + 1250ms) && !rate.consume(start + 1999ms),
            "the ring wraps without losing the rolling bound");
    require(rate.consume(start + 10s) && rate.consume(start + 10s) && !rate.consume(start + 10s),
            "idle time restores the full allowance but does not accumulate additional credit");
}

void accept_rate_service(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 2;
    limits.max_accepts_per_round = 1;
    limits.max_accepts_per_second = 1;
    stats.inject_accept_failure.store(1);
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 2, limits);
    });
    auto first = connect_raw(port);
    handshake(first.get(), params);
    auto waiting = connect_raw(port);
    send_all(waiting.get(), frame(HELLO, hello(params)));
    request_headers(first.get(), params, offered);
    close_page(first.get());
    require(expect_frame(waiting.get(), HELLO) == hello(params), "queued connection resumes after rate expiry");
    request_headers(waiting.get(), params, offered);
    close_page(waiting.get());
    server.finish();
    const auto initial = stats.first_attempt_ns.load();
    const auto accepted = stats.peers[0].accepted_ns.load();
    const auto next = stats.peers[1].accepted_ns.load();
    // The exact boundary is exercised in accept_rate_window. Allow scheduling
    // between the production clock read and the instrumented syscall here.
    require(stats.accept_attempts.load() == 3 && initial != 0 && accepted >= initial && next >= accepted &&
                accepted - initial >= 900'000'000 && next - accepted >= 900'000'000,
            "a transient failure and each successful accept consume the same rate allowance");
    require(stats.polls.load() < 1000, "a rate-limited pending listener does not busy-poll");
    check_counts(stats, 2, limits.max_peers);
    check_quanta(stats, limits);
}

void fragmented_pipeline(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const auto genesis = block_id(genesis_block(params).header);
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 2;
    limits.max_accepts_per_round = 1;
    limits.max_io_bytes_per_peer = 11;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers, 3, 2, true);
        serve(node, port, 1, limits);
    });
    auto peer = connect_raw(port);
    auto pipeline = frame(HELLO, hello(params));
    append(pipeline, frame(GETHEADERS, locator(genesis)));
    append(pipeline, frame(GETBLOCK, block_id(block.header)));
    append(pipeline, frame(DONE, {}));
    send_all(peer.get(), pipeline);
    require(expect_frame(peer.get(), HELLO) == hello(params), "coalesced requests preserve the greeting response");
    const std::array<BlockHeader, 1> offered{block.header};
    require(expect_frame(peer.get(), HEADERS) == headers(genesis, offered),
            "coalesced requests preserve the header-page response");
    require(expect_frame(peer.get(), BLOCK) == encode_block(block),
            "short reads, short writes and EAGAIN preserve the complete requested body");
    expect_closed(peer.get());
    server.finish();
    require(stats.short_reads.load() != 0 && stats.short_sends.load() != 0 && stats.injected_again.load() != 0,
            "fragmentation fixture reaches all forced transfer boundaries");
    check_counts(stats, 1, limits.max_peers);
    check_quanta(stats, limits);
}

void unwritable_peer_fairness(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 2;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 2, limits);
    });
    auto first = connect_raw(port);
    handshake(first.get(), params);
    stats.block_first_output.store(1);
    send_all(first.get(), frame(GETHEADERS, locator(block_id(genesis_block(params).header))));
    await_observation([&] { return stats.injected_again.load() != 0; }, "first peer reaches forced output EAGAIN");
    auto second = connect_raw(port);
    handshake(second.get(), params);
    request_headers(second.get(), params, offered);
    close_page(second.get());
    require(stats.peers[0].closed.load() == 0 && server.running(),
            "EAGAIN on one admitted output does not prevent another peer from completing");
    stats.block_first_output.store(0);
    require(expect_frame(first.get(), HEADERS) == headers(block_id(genesis_block(params).header), offered),
            "queued response resumes exactly after output becomes writable");
    close_page(first.get());
    server.finish();
    check_counts(stats, 2, limits.max_peers);
    check_quanta(stats, limits);
}

void eagain_idle_deadline(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 1;
    limits.idle_timeout = 500ms;
    limits.max_lifetime = 5s;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 2, limits);
    });
    auto held = connect_raw(port);
    handshake(held.get(), params);
    stats.block_first_output.store(1);
    send_all(held.get(), frame(GETHEADERS, locator(block_id(genesis_block(params).header))));
    const auto started = Clock::now();
    await_observation([&] { return stats.injected_again.load() != 0; }, "idle fixture reaches repeated output EAGAIN");
    expect_closed(held.get(), started + 3s);
    await_observation([&] { return stats.peers[0].closed.load() != 0; }, "child publishes its observed socket closure");
    require(Clock::now() - started >= 300ms,
            "socket readiness and EAGAIN retries cannot refresh the idle deadline");
    stats.block_first_output.store(0);
    auto recovered = connect_raw(port);
    handshake(recovered.get(), params);
    request_headers(recovered.get(), params, offered);
    close_page(recovered.get());
    server.finish();
    check_counts(stats, 2, limits.max_peers);
    check_quanta(stats, limits);
}

void active_cap_and_reuse(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    const auto genesis = block_id(genesis_block(params).header);
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 1;
    limits.max_accepts_per_round = 1;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 3, limits);
    });
    auto first = connect_raw(port);
    handshake(first.get(), params);
    auto waiting = connect_raw(port);
    send_all(waiting.get(), frame(HELLO, hello(params)));
    await_observation([&] { return stats.polls_at_cap.load() != 0; }, "server reaches its full-capacity poll state");
    pollfd response{waiting.get(), POLLIN, 0};
    require(::poll(&response, 1, 100) == 0 && stats.accepted.load() == 1,
            "a queued connection remains unaccepted while the live-peer cap is full");
    request_headers(first.get(), params, offered);
    close_page(first.get());
    require(expect_frame(waiting.get(), HELLO) == hello(params), "freed peer slot admits the queued connection");
    auto request = frame(GETHEADERS, locator(genesis));
    append(request, frame(DONE, {}));
    send_all(waiting.get(), request);
    require(expect_frame(waiting.get(), HEADERS) == headers(genesis, offered), "replacement descriptor serves its own request");
    expect_closed(waiting.get());
    auto last = connect_raw(port);
    auto malformed = frame(HELLO, hello(params));
    malformed.front() ^= 1;
    send_all(last.get(), malformed);
    require(expect_frame(last.get(), FAILURE).empty(), "malformed final connection receives its rejection");
    expect_closed(last.get());
    server.finish();
    check_counts(stats, 3, limits.max_peers);
    require(stats.listener_at_cap.load() == 0 && stats.reused.load() != 0,
            "full peer cap disables listener polling and released descriptors are safely reused");
    check_quanta(stats, limits);
}

void fixed_header_credit(const std::filesystem::path& directory) {
    ConsensusParams params;
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 4;
    limits.max_buffer_bytes = PEER_HEADERS + 2 * hello(params).size();
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 3, limits);
    });
    auto held = connect_raw(port);
    handshake(held.get(), params);
    auto denied = connect_raw(port);
    send_all(denied.get(), frame(HELLO, hello(params)));
    expect_closed(denied.get());
    require(stats.peers[1].received.load() == FRAME_HEADER,
            "another peer's fixed headers prevent unreserved greeting payload allocation");
    held.reset();
    await_observation([&] { return stats.closed.load() == 2; }, "fixed-header and greeting reservations are released");
    auto recovered = connect_raw(port);
    handshake(recovered.get(), params);
    request_headers(recovered.get(), params, {});
    close_page(recovered.get());
    server.finish();
    check_counts(stats, 3, limits.max_peers);
    check_quanta(stats, limits);
}

void input_credit_and_header_precedence(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 4;
    limits.max_buffer_bytes = MAX_TX_BYTES + 3 * PEER_HEADERS;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 4, limits);
    });
    auto held = connect_raw(port);
    handshake(held.get(), params);
    auto denied = connect_raw(port);
    handshake(denied.get(), params);
    auto malformed = connect_raw(port);
    handshake(malformed.get(), params);
    send_all(held.get(), advertised(TX, static_cast<std::uint32_t>(MAX_TX_BYTES)));
    await_observation([&] { return stats.first_received_at_poll.load() >= 85 + FRAME_HEADER; },
                      "maximum transaction header is admitted before competing payload credit");
    send_all(denied.get(), frame(GETHEADERS, locator(block_id(genesis_block(params).header))));
    expect_closed(denied.get());
    require(stats.peers[1].received.load() == 85 + FRAME_HEADER,
            "resource rejection occurs before reading the unreserved request payload");
    send_all(malformed.get(), advertised(TX, static_cast<std::uint32_t>(MAX_TX_BYTES + 1)));
    require(expect_frame(malformed.get(), FAILURE).empty(),
            "invalid advertised length is a protocol rejection before competing payload credit");
    expect_closed(malformed.get());
    held.reset();
    await_observation([&] { return stats.closed.load() == 3; }, "all refused or interrupted input reservations are released");
    auto recovered = connect_raw(port);
    handshake(recovered.get(), params);
    request_headers(recovered.get(), params, offered);
    close_page(recovered.get());
    server.finish();
    check_counts(stats, 4, limits.max_peers);
    check_quanta(stats, limits);
}

void output_credit_reuse(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 2;
    limits.max_buffer_bytes = MAX_BLOCK_BYTES + 2 * PEER_HEADERS + Hash{}.size();
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 3, limits);
    });
    auto held = connect_raw(port);
    handshake(held.get(), params);
    auto denied = connect_raw(port);
    handshake(denied.get(), params);
    send_all(held.get(), advertised(TX, static_cast<std::uint32_t>(MAX_TX_BYTES)));
    await_observation([&] { return stats.first_received_at_poll.load() >= 85 + FRAME_HEADER; },
                      "incomplete transaction retains its input reservation");
    request_headers(denied.get(), params, offered);
    send_all(denied.get(), frame(GETBLOCK, block_id(block.header)));
    expect_closed(denied.get());
    held.reset();
    await_observation([&] { return stats.closed.load() == 2; }, "input and output admission failures release their credits");
    auto recovered = connect_raw(port);
    handshake(recovered.get(), params);
    request_headers(recovered.get(), params, offered);
    send_all(recovered.get(), frame(GETBLOCK, block_id(block.header)));
    require(expect_frame(recovered.get(), BLOCK) == encode_block(block),
            "released credit permits the conservative maximum-body reservation and exact response");
    close_page(recovered.get());
    server.finish();
    check_counts(stats, 3, limits.max_peers);
    check_quanta(stats, limits);
}

void ack_credit_before_submission(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    Transaction payment;
    Bytes previous_file;
    {
        Node source(directory, params);
        source.mine(alice.owner());
        payment = source.payment(alice, bob.owner(), COIN, 1000);
        previous_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
    }
    const auto id = transaction_id(payment);
    const auto encoded = encode_transaction(payment);
    for (const bool sufficient : {false, true}) {
        SharedCounters shared;
        auto& stats = shared.get();
        ServeLimits limits;
        limits.max_peers = 1;
        limits.max_buffer_bytes = PEER_HEADERS + encoded.size() + id.size() - (sufficient ? 0 : 1);
        const auto port = free_port();
        Child server([&] {
            Node node(directory, params);
            test_io::begin(stats, limits.max_peers);
            serve(node, port, 1, limits);
            if (node.pending().size() != (sufficient ? 1U : 0U))
                throw Error("ACK credit admission occurred after pending-state mutation");
        });
        auto peer = connect_raw(port);
        handshake(peer.get(), params);
        send_all(peer.get(), frame(TX, encoded));
        if (sufficient)
            require(expect_frame(peer.get(), ACK) == Bytes(id.begin(), id.end()),
                    "exact input-plus-ACK credit allows a signed relay retry");
        expect_closed(peer.get());
        server.finish();
        check_counts(stats, 1, limits.max_peers);
        check_quanta(stats, limits);
        Node reopened(directory, params);
        if (sufficient) {
            require(reopened.pending().size() == 1 && transaction_id(reopened.pending().front()) == id,
                    "relay with admitted ACK storage is persisted");
        } else {
            require(reopened.pending().empty() && read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == previous_file,
                    "insufficient ACK credit preserves pending memory and file before submission");
        }
    }
}

struct LargeFixture {
    std::array<Block, 2> blocks;
    Transaction payment;
};
LargeFixture large_fixture(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob,
                           const ConsensusParams& params) {
    Node source(directory, params);
    Block funding;
    funding.header.network = params.network;
    funding.header.previous = source.chain().tip();
    funding.header.height = 1;
    funding.header.timestamp = unix_time();
    funding.header.bits = required_bits(source.chain().validation_ancestry(source.chain().tip()), params);
    Transaction reward;
    reward.network = params.network;
    reward.coinbase = true;
    reward.coinbase_height = 1;
    reward.outputs.assign(128, TxOutput{subsidy(1, params) / 128, ML_DSA_65, alice.owner()});
    funding.transactions.push_back(reward);
    funding.header.merkle = merkle_root(funding.transactions);
    mine_header(funding.header, params);
    source.accept_block(funding);
    Transaction large;
    std::vector<TxOutput> prevouts;
    const auto id = transaction_id(reward);
    Amount total = 0;
    for (std::size_t i = 0; i < reward.outputs.size(); ++i) {
        large.inputs.push_back({OutPoint{id, static_cast<std::uint32_t>(i)}, 0xffffffffU, alice.public_key(), {}});
        prevouts.push_back(reward.outputs[i]);
        total += reward.outputs[i].amount;
    }
    large.outputs = {{total - 1000, ML_DSA_65, alice.owner()}};
    for (std::size_t i = 0; i < large.inputs.size(); ++i)
        large.inputs[i].signature = alice.sign(signing_message(large, i, prevouts));
    source.submit(large);
    const auto body = source.mine(alice.owner(), funding.header.timestamp + 1);
    require(encode_block(body).size() > 512 * 1024, "slow-reader fixture contains a real large signed block");
    return {{funding, body}, source.payment(alice, bob.owner(), COIN, 2000)};
}

void real_slow_reader(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto fixture = large_fixture(directory, alice, bob, params);
    const auto encoded = encode_block(fixture.blocks.back());
    const auto payment_id = transaction_id(fixture.payment);
    const std::array<BlockHeader, 2> offered{fixture.blocks[0].header, fixture.blocks[1].header};
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 2;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers, 0, 0, false, 4096);
        serve(node, port, 2, limits);
        if (node.pending().size() != 1 || transaction_id(node.pending().front()) != transaction_id(fixture.payment))
            throw Error("healthy relay was not persisted while serving a slow reader");
    });
    auto slow = connect_raw(port, 4096);
    handshake(slow.get(), params);
    request_headers(slow.get(), params, offered);
    send_all(slow.get(), frame(GETBLOCK, block_id(fixture.blocks.back().header)));
    std::array<Byte, FRAME_HEADER> prefix{};
    receive_all(slow.get(), prefix);
    const auto expected = frame(BLOCK, encoded);
    require(std::equal(prefix.begin(), prefix.end(), expected.begin()),
            "slow-reader response has started with the exact block frame header");
    auto healthy = connect_raw(port);
    handshake(healthy.get(), params);
    send_all(healthy.get(), frame(TX, encode_transaction(fixture.payment)));
    require(expect_frame(healthy.get(), ACK) == Bytes(payment_id.begin(), payment_id.end()),
            "healthy transaction relay completes while another peer leaves a large response unread");
    expect_closed(healthy.get());
    const auto complete_bytes = frame(HELLO, hello(params)).size() +
        frame(HEADERS, headers(block_id(genesis_block(params).header), offered)).size() + expected.size();
    require(stats.peers[0].closed.load() == 0 && stats.peers[0].sent.load() < complete_bytes,
            "healthy relay finishes while real socket backpressure still leaves block bytes unsent");
    const int larger_buffer = 65536;
    require(::setsockopt(slow.get(), SOL_SOCKET, SO_RCVBUF, &larger_buffer, sizeof(larger_buffer)) == 0,
            "slow reader can resume ordinary receiving");
    Bytes body(encoded.size());
    receive_all(slow.get(), body, Clock::now() + 10s);
    require(body == encoded, "real partial body transfer resumes without omission or duplication");
    close_page(slow.get());
    server.finish();
    check_counts(stats, 2, limits.max_peers);
    check_quanta(stats, limits);
    Node reopened(directory, params);
    require(reopened.pending().size() == 1 && transaction_id(reopened.pending().front()) == transaction_id(fixture.payment),
            "concurrent relay persists after the server drains and restarts");
}

void descriptor_churn(const std::filesystem::path& directory, const KeyPair& key) {
    ConsensusParams params;
    const auto block = seed(directory, key);
    const std::array<BlockHeader, 1> offered{block.header};
    const auto genesis = block_id(genesis_block(params).header);
    SharedCounters shared;
    auto& stats = shared.get();
    ServeLimits limits;
    limits.max_peers = 2;
    limits.max_accepts_per_round = 1;
    limits.max_io_bytes_per_peer = 31;
    const auto port = free_port();
    Child server([&] {
        Node node(directory, params);
        test_io::begin(stats, limits.max_peers);
        serve(node, port, 24, limits);
    });
    for (unsigned round = 0; round < 8; ++round) {
        auto first = connect_raw(port);
        handshake(first.get(), params);
        auto second = connect_raw(port);
        handshake(second.get(), params);
        auto pipelined = frame(GETHEADERS, locator(genesis));
        append(pipelined, frame(DONE, {}));
        send_all(first.get(), pipelined);
        send_all(second.get(), frame(GETBLOCK, block_id(block.header)));
        auto replacement = connect_raw(port);
        send_all(replacement.get(), frame(HELLO, hello(params)));
        require(expect_frame(first.get(), HEADERS) == headers(genesis, offered),
                "ready valid request is not confused with another peer's rejection");
        require(expect_frame(second.get(), FAILURE).empty(), "unoffered body request rejects only its own connection");
        expect_closed(first.get());
        expect_closed(second.get());
        require(expect_frame(replacement.get(), HELLO) == hello(params),
                "replacement descriptor starts a fresh greeting phase");
        request_headers(replacement.get(), params, offered);
        close_page(replacement.get());
    }
    server.finish();
    check_counts(stats, 24, limits.max_peers);
    require(stats.reused.load() != 0 && stats.listener_at_cap.load() == 0,
            "descriptor churn reaches reuse without retaining stale readiness or polling a full listener");
    check_quanta(stats, limits);
}

void deadline_tests(const std::filesystem::path& base, const KeyPair& key) {
    ConsensusParams params;
    for (const bool trickle : {false, true}) {
        const auto directory = base / (trickle ? "lifetime" : "idle");
        const auto block = seed(directory, key);
        const std::array<BlockHeader, 1> offered{block.header};
        SharedCounters shared;
        auto& stats = shared.get();
        ServeLimits limits;
        limits.max_peers = 1;
        limits.idle_timeout = 500ms;
        limits.max_lifetime = trickle ? 1200ms : 5s;
        const auto port = free_port();
        Child server([&] {
            Node node(directory, params);
            test_io::begin(stats, limits.max_peers);
            serve(node, port, 2, limits);
        });
        auto held = connect_raw(port);
        handshake(held.get(), params);
        const auto started = Clock::now();
        if (trickle) send_all(held.get(), advertised(TX, static_cast<std::uint32_t>(MAX_TX_BYTES)));
        bool closed = false;
        std::size_t progress = 0;
        const auto end = started + 3s;
        while (Clock::now() < end && !closed) {
            pollfd descriptor{held.get(), POLLIN, 0};
            const auto status = ::poll(&descriptor, 1, trickle ? 75 : 25);
            if (status < 0 && errno == EINTR) continue;
            if (status < 0) throw Error("deadline probe poll failed");
            if (status > 0) { expect_closed(held.get(), end); closed = true; }
            else if (trickle) {
                const Byte next = 0;
                const auto count = ::send(held.get(), &next, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
                if (count == 1) ++progress;
                else if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
                else { expect_closed(held.get(), end); closed = true; }
            }
        }
        require(closed, "monotonic peer deadline closes the admitted connection");
        if (trickle) {
            require(progress >= 6 && stats.peers[0].received.load() >= 85 + FRAME_HEADER + 6 &&
                        Clock::now() - started >= 800ms,
                    "continued real input progress preserves idle allowance but cannot reset absolute lifetime");
        }
        auto recovered = connect_raw(port);
        handshake(recovered.get(), params);
        request_headers(recovered.get(), params, offered);
        close_page(recovered.get());
        server.finish();
        check_counts(stats, 2, limits.max_peers);
        check_quanta(stats, limits);
    }
}

void invalid_limits(const std::filesystem::path& directory) {
    Node node(directory);
    const auto port = free_port();
    std::vector<ServeLimits> cases;
    ServeLimits limits;
    limits.max_peers = 0; cases.push_back(limits);
    limits = {}; limits.max_peers = 1025; cases.push_back(limits);
    limits = {}; limits.max_accepts_per_round = 0; cases.push_back(limits);
    limits = {}; limits.max_accepts_per_round = 1025; cases.push_back(limits);
    limits = {}; limits.max_accepts_per_second = 0; cases.push_back(limits);
    limits = {}; limits.max_accepts_per_second = 1025; cases.push_back(limits);
    limits = {}; limits.max_buffer_bytes = PEER_HEADERS - 1; cases.push_back(limits);
    limits = {}; limits.max_io_bytes_per_peer = 0; cases.push_back(limits);
    limits = {}; limits.max_io_bytes_per_peer = MAX_BLOCK_BYTES + FRAME_HEADER + 1; cases.push_back(limits);
    limits = {}; limits.idle_timeout = 0ms; cases.push_back(limits);
    limits = {}; limits.idle_timeout = -1ms; cases.push_back(limits);
    limits = {}; limits.idle_timeout = std::chrono::milliseconds::max(); cases.push_back(limits);
    limits = {}; limits.max_lifetime = 0ms; cases.push_back(limits);
    limits = {}; limits.max_lifetime = -1ms; cases.push_back(limits);
    limits = {}; limits.max_lifetime = std::chrono::milliseconds::max(); cases.push_back(limits);
    for (const auto& invalid : cases) {
        bool rejected = false;
        try { serve(node, port, 1, invalid); }
        catch (const Error& error) { rejected = std::string_view(error.what()).starts_with("serve "); }
        require(rejected, "invalid scheduler limits fail configuration validation before listening");
    }
}
#endif
}

int main(int argc, char** argv) {
    try {
        const bool isolation_only = argc == 2 && std::string_view(argv[1]) == "--isolation-only";
        if (argc != 1 && !isolation_only) throw Error("usage: network_server_tests [--isolation-only]");
        require_crypto();
        Directory temporary;
        const auto alice = KeyPair::generate();
        admitted_peer_isolation(temporary.path / "isolation", alice);
#ifndef CUPID_TEST_OLD_SERVER
        if (!isolation_only) {
            const auto bob = KeyPair::generate();
            accept_rate_window();
            accept_rate_service(temporary.path / "accept-rate", alice);
            fragmented_pipeline(temporary.path / "fragmented", alice);
            unwritable_peer_fairness(temporary.path / "output-fairness", alice);
            eagain_idle_deadline(temporary.path / "eagain-idle", alice);
            active_cap_and_reuse(temporary.path / "active-cap", alice);
            fixed_header_credit(temporary.path / "fixed-headers");
            input_credit_and_header_precedence(temporary.path / "input-credit", alice);
            output_credit_reuse(temporary.path / "output-credit", alice);
            ack_credit_before_submission(temporary.path / "ack-credit", alice, bob);
            real_slow_reader(temporary.path / "slow-reader", alice, bob);
            descriptor_churn(temporary.path / "churn", alice);
            deadline_tests(temporary.path / "deadlines", alice);
            invalid_limits(temporary.path / "invalid-limits");
        }
#endif
        std::cout << "network_server: " << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
