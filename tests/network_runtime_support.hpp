// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/network.hpp"
#include "persistent_tip_support.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <thread>
#include <utility>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

namespace runtime_test {
using namespace cupid;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
inline std::atomic<std::size_t> checks{0};
inline void require(bool value, std::string_view reason) {
    if (!value) throw Error("test failed: " + std::string(reason));
    checks.fetch_add(1, std::memory_order_relaxed);
}
template<class Predicate> bool until(Predicate predicate, Clock::time_point end = Clock::now() + 5s) {
    while (!predicate()) {
        if (Clock::now() >= end) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}
template<class Action> void rejects(Action action, std::string_view reason = {}) {
    try { action(); }
    catch (const Error& error) {
        require(reason.empty() || std::string_view(error.what()).find(reason) != std::string_view::npos,
                "runtime failure preserves its expected reason");
        return;
    }
    throw Error("test failed: runtime accepted an invalid operation");
}
class Event {
public:
    void set() {
        { std::lock_guard lock(mutex_); value_ = true; }
        ready_.notify_all();
    }
    bool wait(Clock::time_point end = Clock::now() + 5s) {
        std::unique_lock lock(mutex_);
        return ready_.wait_until(lock, end, [&] { return value_; });
    }
    bool is_set() const { std::lock_guard lock(mutex_); return value_; }
private:
    mutable std::mutex mutex_;
    std::condition_variable ready_;
    bool value_ = false;
};
class Threads {
public:
    explicit Threads(std::function<void()> interrupt) : interrupt_(std::move(interrupt)) {}
    ~Threads() { for (auto& thread : threads_) if (thread.joinable()) thread.join(); }
    template<class Action> void add(Action action) {
        threads_.emplace_back([this, action = std::move(action)]() mutable {
            try { action(); }
            catch (...) {
                { std::lock_guard lock(mutex_); if (!failure_) failure_ = std::current_exception(); }
                interrupt_();
            }
        });
    }
    void finish() {
        for (auto& thread : threads_) if (thread.joinable()) thread.join();
        if (failure_) std::rethrow_exception(failure_);
    }
    void cancel() { interrupt_(); }
private:
    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::exception_ptr failure_;
    std::function<void()> interrupt_;
};
class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket() { reset(); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) { reset(); fd_ = std::exchange(other.fd_, -1); }
        return *this;
    }
    int get() const { return fd_; }
    void reset() noexcept { if (fd_ >= 0) ::close(std::exchange(fd_, -1)); }
private:
    int fd_;
};
struct Native {
    sockaddr_storage bytes{};
    socklen_t size = 0;
    int family = AF_UNSPEC;
    const sockaddr* address() const { return reinterpret_cast<const sockaddr*>(&bytes); }
};
inline Native native(std::string_view host, std::uint16_t port) {
    Native result;
    const std::string text(host);
    if (host.find(':') == std::string_view::npos) {
        sockaddr_in value{};
        value.sin_family = AF_INET;
        value.sin_port = htons(port);
        if (::inet_pton(AF_INET, text.c_str(), &value.sin_addr) != 1) throw Error("invalid runtime IPv4 fixture");
        std::memcpy(&result.bytes, &value, sizeof(value));
        result.size = sizeof(value);
        result.family = AF_INET;
    } else {
        sockaddr_in6 value{};
        value.sin6_family = AF_INET6;
        value.sin6_port = htons(port);
        if (::inet_pton(AF_INET6, text.c_str(), &value.sin6_addr) != 1) throw Error("invalid runtime IPv6 fixture");
        std::memcpy(&result.bytes, &value, sizeof(value));
        result.size = sizeof(value);
        result.family = AF_INET6;
    }
    return result;
}
inline PeerEndpoint endpoint(std::string_view host, std::uint16_t port) {
    const auto address = host.find(':') == std::string_view::npos ? std::string(host) : "[" + std::string(host) + "]";
    return PeerEndpoint::parse(address + ":" + std::to_string(port));
}
inline void ready(int fd, short events, Clock::time_point end) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
        if (left <= 0) throw Error("runtime fixture I/O deadline expired");
        pollfd descriptor{fd, events, 0};
        const auto result = ::poll(&descriptor, 1, static_cast<int>(std::min<std::int64_t>(left, 5000)));
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) throw Error("runtime fixture poll failed");
        if (result > 0) return;
    }
}
class Listener {
public:
    explicit Listener(std::string host, std::uint16_t port = 0) : host_(std::move(host)) {
        auto address = native(host_, port);
        socket_ = Socket(::socket(address.family, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket_.get() < 0) throw Error("cannot create runtime fixture listener");
        const int one = 1;
        if (address.family == AF_INET6 &&
            ::setsockopt(socket_.get(), IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) != 0)
            throw Error("cannot isolate runtime fixture IPv6 listener");
        if (::bind(socket_.get(), address.address(), address.size) != 0 || ::listen(socket_.get(), 16) != 0)
            throw Error("cannot bind runtime fixture listener");
        if (::getsockname(socket_.get(), reinterpret_cast<sockaddr*>(&address.bytes), &address.size) != 0)
            throw Error("cannot inspect runtime fixture listener");
        if (address.family == AF_INET) {
            sockaddr_in value{}; std::memcpy(&value, &address.bytes, sizeof(value)); port_ = ntohs(value.sin_port);
        } else {
            sockaddr_in6 value{}; std::memcpy(&value, &address.bytes, sizeof(value)); port_ = ntohs(value.sin6_port);
        }
    }
    Socket accept(Clock::time_point end = Clock::now() + 5s) const {
        ready(socket_.get(), POLLIN, end);
        const auto result = ::accept4(socket_.get(), nullptr, nullptr, SOCK_CLOEXEC);
        if (result < 0) throw Error("cannot accept runtime fixture connection");
        return Socket(result);
    }
    PeerEndpoint named() const { return endpoint(host_, port_); }
    std::uint16_t port() const { return port_; }
    int get() const { return socket_.get(); }
    void close() { socket_.reset(); }
private:
    std::string host_;
    std::uint16_t port_ = 0;
    Socket socket_;
};
inline PeerEndpoint free_endpoint(std::string_view host) {
    Listener temporary{std::string(host)};
    return temporary.named();
}
inline Socket connect(const PeerEndpoint& target, Clock::time_point end = Clock::now() + 5s,
                      std::string_view source = {}) {
    const auto text = target.to_string();
    const auto host = target.family() == PeerEndpoint::Family::ipv4 ? text.substr(0, text.find(':')) :
        text.substr(1, text.find(']') - 1);
    const auto address = native(host, target.port());
    for (;;) {
        Socket socket(::socket(address.family, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket.get() < 0) throw Error("cannot create runtime fixture client");
        if (!source.empty()) {
            const auto local = native(source, 0);
            if (::bind(socket.get(), local.address(), local.size) != 0)
                throw Error("cannot bind runtime fixture client source");
        }
        if (::connect(socket.get(), address.address(), address.size) == 0) return socket;
        if ((errno != ECONNREFUSED && errno != EINTR) || Clock::now() >= end)
            throw Error("runtime fixture connect failed");
        std::this_thread::sleep_for(1ms);
    }
}
inline void send_all(int fd, std::span<const Byte> bytes, Clock::time_point end = Clock::now() + 5s) {
    while (!bytes.empty()) {
        ready(fd, POLLOUT, end);
        const auto count = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) throw Error("runtime fixture send failed");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}
inline void receive_all(int fd, std::span<Byte> bytes, Clock::time_point end = Clock::now() + 5s) {
    while (!bytes.empty()) {
        ready(fd, POLLIN, end);
        const auto count = ::recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count <= 0) throw Error("runtime fixture response was truncated");
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
}
inline constexpr Byte HELLO = 1, GETHEADERS = 2, BLOCK = 3, DONE = 4, TX = 5, ACK = 6,
    HEADERS = 7, GETBLOCK = 8, FAILURE = 255;
inline constexpr std::size_t FRAME_BYTES = 29, HASH_BYTES = 48, PAGE_COUNT = 16;
inline constexpr std::size_t SLOT_BYTES = 2 * FRAME_BYTES + MAX_BLOCK_BYTES + 4 + 80 * HASH_BYTES;
inline void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<Byte>(value >> (i * 8)));
}
inline std::uint32_t get32(std::span<const Byte> bytes) {
    if (bytes.size() < 4) throw Error("short runtime fixture integer");
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i) result |= std::uint32_t{bytes[i]} << (i * 8);
    return result;
}
inline void put_hash(Bytes& bytes, const Hash& id) { bytes.insert(bytes.end(), id.begin(), id.end()); }
inline Hash get_hash(std::span<const Byte> bytes) {
    if (bytes.size() != HASH_BYTES) throw Error("wrong runtime fixture hash length");
    Hash result{}; std::copy(bytes.begin(), bytes.end(), result.begin()); return result;
}
inline Bytes frame(Byte type, std::span<const Byte> payload, std::uint32_t network = REGTEST_NETWORK) {
    Bytes transcript;
    put32(transcript, network);
    transcript.push_back(type);
    transcript.insert(transcript.end(), payload.begin(), payload.end());
    const auto digest = tagged_hash("CupidCoin/wire/v1", transcript);
    Bytes bytes{'C', 'P', 'R', 'P', '2', 'P', '0', '1', type};
    put32(bytes, static_cast<std::uint32_t>(payload.size()));
    bytes.insert(bytes.end(), digest.begin(), digest.begin() + 16);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}
struct Message { Byte type{}; Bytes payload; };
inline Message receive(int fd, Clock::time_point end = Clock::now() + 5s) {
    std::array<Byte, FRAME_BYTES> header{};
    receive_all(fd, header, end);
    const auto size = get32(std::span<const Byte>(header).subspan(9, 4));
    if (size > MAX_BLOCK_BYTES) throw Error("oversized runtime fixture response");
    Message message{header[8], Bytes(size)};
    receive_all(fd, message.payload, end);
    const auto expected = frame(message.type, message.payload);
    require(std::equal(header.begin(), header.end(), expected.begin()),
            "runtime frames preserve independent wire-v2 bytes and checksums");
    return message;
}
inline Bytes expect(int fd, Byte type, Clock::time_point end = Clock::now() + 5s) {
    auto message = receive(fd, end);
    require(message.type == type, "runtime uses the expected protocol phase");
    return std::move(message.payload);
}
inline std::optional<Message> receive_or_close(int fd) {
    for (;;) {
        ready(fd, POLLIN, Clock::now() + 5s);
        Byte byte{};
        const auto count = ::recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        if (count == 0 || (count < 0 && errno == ECONNRESET)) return std::nullopt;
        if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (count < 0) throw Error("runtime fixture peek failed");
        return receive(fd);
    }
}
inline Bytes hello(const ConsensusParams& params) {
    Bytes bytes; put32(bytes, 2); put32(bytes, params.network);
    put_hash(bytes, block_id(genesis_block(params).header)); return bytes;
}
inline void server_hello(int fd, const ConsensusParams& params) {
    require(expect(fd, HELLO) == hello(params), "outbound HELLO names the exact network and genesis");
    send_all(fd, frame(HELLO, hello(params)));
}
inline void client_hello(int fd, const ConsensusParams& params, Clock::time_point end = Clock::now() + 5s) {
    send_all(fd, frame(HELLO, hello(params)), end);
    require(expect(fd, HELLO, end) == hello(params), "inbound HELLO is admitted before further requests");
}
inline Bytes locator(std::span<const Hash> ids) {
    Bytes bytes; put32(bytes, static_cast<std::uint32_t>(ids.size()));
    for (const auto& id : ids) put_hash(bytes, id);
    return bytes;
}
inline std::vector<Hash> request_locator(int fd) {
    const auto bytes = expect(fd, GETHEADERS);
    const auto count = get32(bytes);
    require(count > 0 && count <= 80 && bytes.size() == 4 + count * HASH_BYTES,
            "runtime locator stays within its independent wire bound");
    std::vector<Hash> result;
    for (std::uint32_t i = 0; i < count; ++i)
        result.push_back(get_hash(std::span<const Byte>(bytes).subspan(4 + i * HASH_BYTES, HASH_BYTES)));
    require(std::set<Hash>(result.begin(), result.end()).size() == result.size(), "runtime locator has no duplicates");
    return result;
}
inline Bytes page(const Hash& anchor, std::span<const Block> blocks, bool more = false) {
    Bytes bytes; put_hash(bytes, anchor); bytes.push_back(more ? 1 : 0);
    put32(bytes, static_cast<std::uint32_t>(blocks.size()));
    for (const auto& block : blocks) {
        const auto header = encode_header(block.header); bytes.insert(bytes.end(), header.begin(), header.end());
    }
    return bytes;
}
inline Hash id(const Block& block) { return block_id(block.header); }
struct ServedPage {
    std::vector<Hash> locator, requested;
    Hash anchor{};
    bool more = false, done = false;
};
inline ServedPage serve_chain_page(int fd, const ConsensusParams& params, const std::vector<Block>& chain) {
    server_hello(fd, params);
    ServedPage result;
    result.locator = request_locator(fd);
    const auto genesis = block_id(genesis_block(params).header);
    std::size_t first = 0;
    bool found = false;
    for (const auto& offered : result.locator) {
        if (offered == genesis) { result.anchor = genesis; found = true; break; }
        for (std::size_t i = 0; i < chain.size(); ++i) {
            if (id(chain[i]) == offered) { result.anchor = offered; first = i + 1; found = true; break; }
        }
        if (found) break;
    }
    require(found, "runtime offers a known cursor or a usable active/genesis fallback");
    const auto count = std::min(PAGE_COUNT, chain.size() - first);
    result.more = first + count < chain.size();
    const auto offered = std::span<const Block>(chain).subspan(first, count);
    send_all(fd, frame(HEADERS, page(result.anchor, offered, result.more)));
    for (;;) {
        const auto message = receive_or_close(fd);
        if (!message) return result;
        if (message->type == DONE) {
            require(message->payload.empty(), "runtime DONE has an empty payload");
            result.done = true;
            return result;
        }
        require(message->type == GETBLOCK, "runtime requests bodies in the current offered page");
        const auto requested = get_hash(message->payload);
        const auto block = std::find_if(offered.begin(), offered.end(), [&](const Block& value) { return id(value) == requested; });
        require(block != offered.end() && std::find(result.requested.begin(), result.requested.end(), requested) == result.requested.end(),
                "runtime requests each offered unknown body at most once per connection");
        result.requested.push_back(requested);
        send_all(fd, frame(BLOCK, encode_block(*block)));
    }
}
inline Block block(const BlockHeader& parent, const Hash& owner, const ConsensusParams& params,
                   std::uint64_t tag, std::vector<Transaction> payments = {}, Amount fees = 0) {
    Block result;
    result.header.network = params.network;
    result.header.previous = block_id(parent);
    result.header.height = parent.height + 1;
    result.header.timestamp = parent.timestamp + 1;
    result.header.bits = params.pow_limit_bits;
    Transaction reward;
    reward.network = params.network;
    reward.coinbase = true;
    reward.coinbase_height = result.header.height;
    reward.coinbase_nonce = tag;
    reward.outputs = {{subsidy(result.header.height, params) + fees, ML_DSA_65, owner}};
    result.transactions.push_back(std::move(reward));
    for (auto& payment : payments) result.transactions.push_back(std::move(payment));
    result.header.merkle = merkle_root(result.transactions);
    mine_header(result.header, params);
    return result;
}
inline ConsensusParams parameters() { ConsensusParams params; params.coinbase_maturity = 1; return params; }
inline Transaction payment(const Block& funding, const KeyPair& key, const Hash& recipient, Amount fee = 1000) {
    const auto& reward = funding.transactions.front();
    Transaction result;
    result.inputs = {{{transaction_id(reward), 0}, 0xffffffffU, key.public_key(), {}}};
    result.outputs = {{reward.outputs.front().amount - fee, ML_DSA_65, recipient}};
    result.inputs.front().signature = key.sign(signing_message(result, 0, {reward.outputs.front()}));
    return result;
}
inline Transaction spend(const OutPoint& point, const TxOutput& previous, const KeyPair& key,
                         const Hash& recipient, Amount fee) {
    Transaction result;
    result.inputs = {{point, 0xffffffffU, key.public_key(), {}}};
    result.outputs = {{previous.amount - fee, ML_DSA_65, recipient}};
    result.inputs.front().signature = key.sign(signing_message(result, 0, {previous}));
    return result;
}
inline void expected_apply(Ledger& state, const Block& candidate) {
    for (const auto& transaction : candidate.transactions) {
        const auto identifier = transaction_id(transaction);
        for (const auto& input : transaction.inputs) require(state.coins.erase(input.previous) == 1, "fixture spend exists");
        for (std::uint32_t i = 0; i < transaction.outputs.size(); ++i)
            require(state.coins.emplace(OutPoint{identifier, i},
                    Coin{transaction.outputs[i], candidate.header.height, transaction.coinbase}).second,
                    "fixture output is introduced exactly once");
        require(state.transaction_ids.insert(identifier).second, "fixture history is unique on one branch");
    }
}
inline RunOptions options() {
    RunOptions result;
    result.sync.max_duration = 5s;
    result.refresh_interval = 30s;
    result.limit_interval = 10ms;
    result.retry_initial = 20ms;
    result.retry_max = 80ms;
    return result;
}
inline const SyncResult& result(const PeerSyncOutcome& outcome) {
    if (const auto* value = std::get_if<SyncResult>(&outcome.outcome)) return *value;
    std::rethrow_exception(std::get<std::exception_ptr>(outcome.outcome));
}
inline std::string error_text(const PeerSyncOutcome& outcome) {
    require(std::holds_alternative<std::exception_ptr>(outcome.outcome), "failed pass is not represented as a limit result");
    try { std::rethrow_exception(std::get<std::exception_ptr>(outcome.outcome)); }
    catch (const Error& error) { return error.what(); }
}
} // namespace runtime_test
