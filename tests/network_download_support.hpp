// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_runtime_support.hpp"
#include "network_sync.hpp"
#include <fcntl.h>

namespace download_test {
using namespace runtime_test;

struct Connection {
    int fd = -1;
    std::uint16_t port = 0;
    bool closed = false;
    bool headers_received = false;
    std::array<Byte, FRAME_BYTES> header{};
    std::size_t header_bytes = 0;
    std::size_t payload_left = 0;
    void received(std::span<const Byte> bytes) {
        while (!bytes.empty()) {
            if (header_bytes < FRAME_BYTES) {
                const auto count = std::min(bytes.size(), FRAME_BYTES - header_bytes);
                std::copy_n(bytes.begin(), count, header.begin() + static_cast<std::ptrdiff_t>(header_bytes));
                bytes = bytes.subspan(count);
                header_bytes += count;
                if (header_bytes < FRAME_BYTES) continue;
                payload_left = get32(std::span<const Byte>(header).subspan(9, 4));
            }
            const auto count = std::min(bytes.size(), payload_left);
            bytes = bytes.subspan(count);
            payload_left -= count;
            if (payload_left == 0) {
                if (header[8] == HEADERS) headers_received = true;
                header_bytes = 0;
            }
        }
    }
};

/** Observe only the runtime owner. A poll after receiving the complete header
 * page follows its synchronous validation and the shared-body decision.
 */
struct Probe {
    std::array<Connection, 16> connections{};
    std::size_t used = 0;
    std::uint16_t waiter_port = 0;
    Event waiting;
    bool observed_wait = false;
    bool waiter_omitted = false;
    int wait_timeout = -1;
    std::size_t polls = 0;
    Connection* find(int fd) {
        for (std::size_t i = used; i != 0; --i)
            if (connections[i - 1].fd == fd && !connections[i - 1].closed) return &connections[i - 1];
        return nullptr;
    }
    void connected(int fd, const sockaddr* address, socklen_t size) {
        require(used < connections.size(), "download observer retains a bounded connection list");
        std::uint16_t remote = 0;
        if (address && address->sa_family == AF_INET && size >= sizeof(sockaddr_in)) {
            sockaddr_in value{}; std::memcpy(&value, address, sizeof(value)); remote = ntohs(value.sin_port);
        } else if (address && address->sa_family == AF_INET6 && size >= sizeof(sockaddr_in6)) {
            sockaddr_in6 value{}; std::memcpy(&value, address, sizeof(value)); remote = ntohs(value.sin6_port);
        }
        connections[used++] = Connection{fd, remote};
    }
    void before_poll(const pollfd* descriptors, nfds_t count, int timeout) {
        ++polls;
        if (observed_wait || waiter_port == 0) return;
        for (std::size_t i = 0; i < used; ++i) {
            const auto& connection = connections[i];
            if (connection.closed || connection.port != waiter_port || !connection.headers_received) continue;
            waiter_omitted = true;
            for (nfds_t j = 0; j < count; ++j)
                if (descriptors[j].fd == connection.fd) waiter_omitted = false;
            wait_timeout = timeout;
            observed_wait = true;
            waiting.set();
            return;
        }
    }
    void check_wait() const {
        require(observed_wait && waiter_omitted,
                "a peer waiting for a claimed block is omitted from socket polling");
        require(wait_timeout > 0,
                "a claimed block retains a future deadline instead of forcing a busy poll");
    }
    void check_closed() const {
        for (std::size_t i = 0; i < used; ++i)
            require(connections[i].closed, "download completion releases every observed outbound socket");
    }
};
inline thread_local Probe* observing = nullptr;
class Scope {
public:
    explicit Scope(Probe& probe) : previous_(observing) { observing = &probe; }
    ~Scope() { observing = previous_; }
private:
    Probe* previous_;
};

class Stop final : public cupid::transport::StopSignal {
public:
    Stop() {
        if (::pipe2(pipe_.data(), O_CLOEXEC | O_NONBLOCK) != 0) throw Error("cannot create download test wake pipe");
    }
    ~Stop() { for (const auto fd : pipe_) ::close(fd); }
    void request() noexcept {
        stopped_.store(true);
        const Byte value = 1;
        while (::write(pipe_[1], &value, 1) < 0 && errno == EINTR) {}
    }
    bool requested() noexcept override { return stopped_.load(); }
    int fd() const noexcept override { return pipe_[0]; }
private:
    std::array<int, 2> pipe_{};
    std::atomic<bool> stopped_{false};
};
} // namespace download_test

extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" ssize_t __real_recv(int, void*, std::size_t, int);
extern "C" int __real_poll(pollfd*, nfds_t, int);
#ifdef __GLIBC__
extern "C" int __real___poll_chk(pollfd*, nfds_t, int, std::size_t);
#endif
extern "C" int __real_close(int);

extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t size) {
    if (download_test::observing) download_test::observing->connected(fd, address, size);
    return __real_connect(fd, address, size);
}
extern "C" ssize_t __wrap_recv(int fd, void* bytes, std::size_t size, int flags) {
    const auto result = __real_recv(fd, bytes, size, flags);
    if (result > 0 && download_test::observing) {
        if (auto* connection = download_test::observing->find(fd))
            connection->received({static_cast<const cupid::Byte*>(bytes), static_cast<std::size_t>(result)});
    }
    return result;
}
extern "C" int __wrap_poll(pollfd* descriptors, nfds_t count, int timeout) {
    if (download_test::observing) download_test::observing->before_poll(descriptors, count, timeout);
    return __real_poll(descriptors, count, timeout);
}
// GCC's fortified call for the fixed driver array uses this entry point.
#ifdef __GLIBC__
extern "C" int __wrap___poll_chk(pollfd* descriptors, nfds_t count, int timeout, std::size_t bytes) {
    if (download_test::observing) download_test::observing->before_poll(descriptors, count, timeout);
    return __real___poll_chk(descriptors, count, timeout, bytes);
}
#endif
extern "C" int __wrap_close(int fd) {
    auto* connection = download_test::observing ? download_test::observing->find(fd) : nullptr;
    const auto result = __real_close(fd);
    if (result == 0 && connection) connection->closed = true;
    return result;
}
