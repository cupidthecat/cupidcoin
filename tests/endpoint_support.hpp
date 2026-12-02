// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/network.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <new>
#include <poll.h>
#include <string_view>
#include <thread>
#include <utility>
#include <arpa/inet.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace endpoint_test {
using namespace cupid;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
inline std::size_t checks = 0;
inline void require(bool condition, std::string_view message) {
    if (!condition) throw Error("test failed: " + std::string(message));
    ++checks;
}
template<class Action> void rejects(std::string_view message, Action action) {
    try { action(); } catch (const Error&) { ++checks; return; }
    throw Error("accepted invalid case: " + std::string(message));
}
class Directory {
public:
    Directory() {
        char pattern[] = "/tmp/cupid-endpoint-XXXXXX";
        const auto* result = ::mkdtemp(pattern);
        if (!result) throw Error("cannot create endpoint test directory");
        path = result;
    }
    ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};
class Fd {
public:
    explicit Fd(int value = -1) : value_(value) {}
    ~Fd() { if (value_ >= 0) ::close(value_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : value_(std::exchange(other.value_, -1)) {}
    int get() const { return value_; }
    void close() { if (value_ >= 0) ::close(std::exchange(value_, -1)); }
private:
    int value_;
};
class Child {
public:
    explicit Child(const std::function<void()>& action) {
        pid_ = ::fork();
        if (pid_ < 0) throw Error("cannot fork endpoint fixture");
        if (pid_ == 0) {
            try { action(); ::_exit(0); }
            catch (const std::exception& error) { std::cerr << "endpoint child: " << error.what() << '\n'; ::_exit(1); }
        }
    }
    ~Child() {
        if (pid_ > 0) { ::kill(pid_, SIGKILL); while (::waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {} }
    }
    void finish() {
        const auto end = Clock::now() + 5s;
        while (Clock::now() < end) {
            int status = 0;
            const auto result = ::waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                pid_ = -1;
                require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
                        "finite endpoint server drains and exits successfully");
                return;
            }
            if (result < 0 && errno != EINTR) throw Error("cannot inspect endpoint child");
            std::this_thread::sleep_for(1ms);
        }
        throw Error("endpoint child did not finish its admitted sessions");
    }
private:
    pid_t pid_ = -1;
};
struct Native {
    sockaddr_storage storage{};
    socklen_t length = 0;
    int family = AF_UNSPEC;
    const sockaddr* address() const { return reinterpret_cast<const sockaddr*>(&storage); }
};
inline Native native(std::string_view host, std::uint16_t port) {
    Native result;
    const std::string text(host);
    if (host.find(':') == std::string_view::npos) {
        sockaddr_in value{};
        value.sin_family = AF_INET;
        value.sin_port = htons(port);
        if (::inet_pton(AF_INET, text.c_str(), &value.sin_addr) != 1) throw Error("invalid raw IPv4 fixture");
        std::memcpy(&result.storage, &value, sizeof(value));
        result.length = sizeof(value);
        result.family = AF_INET;
    } else {
        sockaddr_in6 value{};
        value.sin6_family = AF_INET6;
        value.sin6_port = htons(port);
        if (::inet_pton(AF_INET6, text.c_str(), &value.sin6_addr) != 1) throw Error("invalid raw IPv6 fixture");
        std::memcpy(&result.storage, &value, sizeof(value));
        result.length = sizeof(value);
        result.family = AF_INET6;
    }
    return result;
}
inline PeerEndpoint named(std::string_view host, std::uint16_t port) {
    const auto address = host.find(':') == std::string_view::npos ? std::string(host) : "[" + std::string(host) + "]";
    return PeerEndpoint::parse(address + ":" + std::to_string(port));
}
inline std::uint16_t free_port(std::string_view host) {
    auto target = native(host, 0);
    Fd socket(::socket(target.family, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (socket.get() < 0) throw Error("cannot create endpoint port probe");
    const int one = 1;
    if (target.family == AF_INET6 &&
        ::setsockopt(socket.get(), IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) != 0)
        throw Error("cannot set IPv6-only port probe");
    if (::bind(socket.get(), target.address(), target.length) != 0) throw Error("cannot bind endpoint port probe");
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&target.storage), &target.length) != 0)
        throw Error("cannot inspect endpoint port probe");
    if (target.family == AF_INET) {
        sockaddr_in value{};
        std::memcpy(&value, &target.storage, sizeof(value));
        return ntohs(value.sin_port);
    }
    sockaddr_in6 value{};
    std::memcpy(&value, &target.storage, sizeof(value));
    return ntohs(value.sin6_port);
}
inline Fd connect_raw(std::string_view host, std::uint16_t port, std::string_view source = {}) {
    const auto target = native(host, port);
    const auto end = Clock::now() + 5s;
    while (Clock::now() < end) {
        Fd socket(::socket(target.family, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket.get() < 0) throw Error("cannot create raw endpoint peer");
        if (!source.empty()) {
            const auto local = native(source, 0);
            if (::bind(socket.get(), local.address(), local.length) != 0) throw Error("cannot bind raw peer source");
        }
        if (::connect(socket.get(), target.address(), target.length) == 0) return socket;
        if (errno != ECONNREFUSED && errno != EINTR) throw Error("raw endpoint connect failed");
        std::this_thread::sleep_for(1ms);
    }
    throw Error("endpoint fixture did not listen");
}
inline void ready(int fd, short events, Clock::time_point end) {
    for (;;) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
        if (left <= 0) throw Error("endpoint test I/O deadline expired");
        pollfd event{fd, events, 0};
        const auto count = ::poll(&event, 1, static_cast<int>(std::min<std::int64_t>(left, 5000)));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) throw Error("endpoint test poll failed");
        if (count > 0) return;
    }
}
inline void send_all(int fd, std::span<const Byte> bytes, Clock::time_point end = Clock::now() + 3s) {
    while (!bytes.empty()) {
        ready(fd, POLLOUT, end);
        const auto size = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (size < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (size <= 0) throw Error("endpoint test send failed");
        bytes = bytes.subspan(static_cast<std::size_t>(size));
    }
}
inline void receive_all(int fd, std::span<Byte> bytes, Clock::time_point end = Clock::now() + 3s) {
    while (!bytes.empty()) {
        ready(fd, POLLIN, end);
        const auto size = ::recv(fd, bytes.data(), bytes.size(), MSG_DONTWAIT);
        if (size < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (size <= 0) throw Error("truncated endpoint test response");
        bytes = bytes.subspan(static_cast<std::size_t>(size));
    }
}
inline void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned index = 0; index < 4; ++index) bytes.push_back(static_cast<Byte>(value >> (8 * index)));
}
inline std::uint32_t get32(std::span<const Byte> bytes) {
    std::uint32_t value = 0;
    for (unsigned index = 0; index < 4; ++index) value |= std::uint32_t{bytes[index]} << (8 * index);
    return value;
}
inline constexpr Byte HELLO = 1, GETHEADERS = 2, BLOCK = 3, DONE = 4, TX = 5, ACK = 6,
    HEADERS = 7, GETBLOCK = 8, FAILURE = 255;
inline Bytes frame(Byte type, std::span<const Byte> payload) {
    Bytes transcript;
    put32(transcript, REGTEST_NETWORK);
    transcript.push_back(type);
    transcript.insert(transcript.end(), payload.begin(), payload.end());
    const auto checksum = tagged_hash("CupidCoin/wire/v1", transcript);
    Bytes bytes{'C', 'P', 'R', 'P', '2', 'P', '0', '1', type};
    put32(bytes, static_cast<std::uint32_t>(payload.size()));
    bytes.insert(bytes.end(), checksum.begin(), checksum.begin() + 16);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}
inline Bytes greeting(const ConsensusParams& params) {
    Bytes bytes;
    put32(bytes, 2);
    put32(bytes, params.network);
    const auto genesis = block_id(genesis_block(params).header);
    bytes.insert(bytes.end(), genesis.begin(), genesis.end());
    return bytes;
}
inline Bytes locator(const Hash& id) {
    Bytes bytes;
    put32(bytes, 1);
    bytes.insert(bytes.end(), id.begin(), id.end());
    return bytes;
}
inline Bytes expect_frame(int fd, Byte type) {
    std::array<Byte, 29> header{};
    receive_all(fd, header);
    const auto size = get32(std::span<const Byte>(header).subspan(9, 4));
    if (size > MAX_BLOCK_BYTES) throw Error("oversized endpoint test reply");
    Bytes payload(size);
    receive_all(fd, payload);
    const auto expected = frame(type, payload);
    require(std::equal(header.begin(), header.end(), expected.begin()),
            "endpoint response preserves exact wire-v2 framing and checksum");
    return payload;
}
inline void handshake(int fd, const ConsensusParams& params) {
    send_all(fd, frame(HELLO, greeting(params)));
    require(expect_frame(fd, HELLO) == greeting(params), "endpoint peer is admitted with the correct genesis greeting");
}
inline void expect_closed(int fd) {
    const auto end = Clock::now() + 3s;
    for (;;) {
        ready(fd, POLLIN, end);
        Byte byte{};
        const auto size = ::recv(fd, &byte, 1, MSG_DONTWAIT);
        if (size < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        require(size == 0 || (size < 0 && errno == ECONNRESET), "rejected endpoint closes without a stale response");
        return;
    }
}
inline ConsensusParams test_params() {
    ConsensusParams params;
    params.coinbase_maturity = 1;
    return params;
}
inline Transaction payment(const Block& funding, const KeyPair& key, const Hash& recipient) {
    const auto& reward = funding.transactions.front();
    Transaction transaction;
    transaction.inputs = {{{transaction_id(reward), 0}, 0xffffffffU, key.public_key(), {}}};
    transaction.outputs = {{reward.outputs.front().amount - 1000, ML_DSA_65, recipient}};
    transaction.inputs.front().signature = key.sign(signing_message(transaction, 0, {reward.outputs.front()}));
    return transaction;
}
} // namespace endpoint_test
