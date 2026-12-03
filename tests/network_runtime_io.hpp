// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_runtime_support.hpp"
#include <sys/stat.h>

// Link wrappers observe only the runtime owner thread. Raw scripted peers use
// the real syscalls and share no Node, SQL connection or borrowed state with it.
namespace runtime_io {
using namespace runtime_test;
struct Record {
    int fd = -1;
    int family = AF_UNSPEC;
    std::optional<PeerEndpoint> destination;
    bool listener = false, inbound = false, outbound = false, closed = false, large_body = false, partial_page = false;
    std::uint64_t sent = 0, received = 0, turn_bytes = 0, turn_calls = 0, turn_frames = 0, attempts = 0;
    std::array<Byte, FRAME_BYTES> header{};
    std::size_t header_bytes = 0, payload_left = 0;
};
struct Probe {
    sqlite3* database = nullptr;
    std::array<Record, 512> records{};
    std::size_t used = 0, inbound_cap = 16, active_inbound = 0;
    std::size_t socket_calls = 0, connect_calls = 0, bind_calls = 0, accepted = 0, closed = 0, reused = 0;
    std::size_t active_sockets = 0, max_active_sockets = 0, turn_accepts = 0, turn_connects = 0;
    std::size_t max_accepts = 0, max_connects = 0, max_bytes = 0, max_calls = 0, max_frames = 0;
    std::size_t polls = 0, full_polls = 0, polled_full_listener = 0, sql_at_wait = 0, statement_at_wait = 0;
    std::size_t short_sends = 0, short_reads = 0, again = 0, interrupted = 0, hangup_with_input = 0;
    std::size_t max_send_request = 0, max_receive_request = 0, send_chunk = 0, receive_chunk = 0;
    std::size_t largest_allocation = 0, maximum_body_allocations = 0;
    bool inject_errors = false, inject_hangup = false, fail_v6only = false, v6only_failed = false;
    bool overflow = false, stop_before_poll = false, stop_on_connect = false;
    int stopped_connect_result = -2, stopped_connect_errno = 0;
    RunControl* control = nullptr;
    const std::size_t* completed_sql_failures = nullptr;
    std::size_t stop_after_error_reads = 0;
    bool closed_at_error_stop = false;
    dev_t wake_device{};
    ino_t wake_inode{};
    std::atomic<std::size_t> published_polls{0}, published_accepts{0}, published_connects{0};
    std::atomic<std::size_t> admitted_maximum_bodies{0};
    std::atomic<std::size_t> admitted_partial_pages{0};
    std::optional<PeerEndpoint> blocked_output;
    std::function<void()> after_receive;
    void finish_turn() {
        max_accepts = std::max(max_accepts, turn_accepts);
        max_connects = std::max(max_connects, turn_connects);
        turn_accepts = turn_connects = 0;
        for (std::size_t i = 0; i < used; ++i) {
            auto& record = records[i];
            max_bytes = std::max(max_bytes, static_cast<std::size_t>(record.turn_bytes));
            max_calls = std::max(max_calls, static_cast<std::size_t>(record.turn_calls));
            max_frames = std::max(max_frames, static_cast<std::size_t>(record.turn_frames));
            record.turn_bytes = record.turn_calls = record.turn_frames = 0;
        }
    }
    Record* find(int fd) {
        for (std::size_t i = used; i != 0; --i)
            if (records[i - 1].fd == fd && !records[i - 1].closed) return &records[i - 1];
        return nullptr;
    }
    Record* add(int fd, int family) {
        if (used == records.size()) { overflow = true; return nullptr; }
        for (std::size_t i = 0; i < used; ++i) if (records[i].fd == fd) { ++reused; break; }
        auto& record = records[used++];
        record.fd = fd;
        record.family = family;
        max_active_sockets = std::max(max_active_sockets, ++active_sockets);
        return &record;
    }
    void check_closed() {
        finish_turn();
        require(!overflow && active_sockets == 0, "runtime closes every observed socket without losing descriptor ownership");
        require(sql_at_wait == 0 && statement_at_wait == 0,
                "runtime scheduling waits retain no SQLite transaction, view or prepared statement");
    }
};
inline thread_local Probe* active = nullptr;
inline void allocation(std::size_t size) noexcept {
    if (active) {
        active->largest_allocation = std::max(active->largest_allocation, size);
        if (size == MAX_BLOCK_BYTES) ++active->maximum_body_allocations;
    }
}
class Scope {
public:
    explicit Scope(Probe& probe) : previous_(active) { active = &probe; }
    ~Scope() { active = previous_; }
private:
    Probe* previous_;
};
inline std::optional<PeerEndpoint> destination(const sockaddr* address, socklen_t size) {
    if (address && address->sa_family == AF_INET && size >= sizeof(sockaddr_in)) {
        sockaddr_in value{};
        std::memcpy(&value, address, sizeof(value));
        return PeerEndpoint::from_bytes(PeerEndpoint::Family::ipv4,
            {reinterpret_cast<const Byte*>(&value.sin_addr), sizeof(value.sin_addr)}, ntohs(value.sin_port));
    }
    if (address && address->sa_family == AF_INET6 && size >= sizeof(sockaddr_in6)) {
        sockaddr_in6 value{};
        std::memcpy(&value, address, sizeof(value));
        return PeerEndpoint::from_bytes(PeerEndpoint::Family::ipv6,
            {reinterpret_cast<const Byte*>(&value.sin6_addr), sizeof(value.sin6_addr)}, ntohs(value.sin6_port));
    }
    return std::nullopt;
}
inline void received_frames(Record& record, std::span<const Byte> bytes) {
    while (!bytes.empty()) {
        if (record.header_bytes != FRAME_BYTES) {
            const auto count = std::min(bytes.size(), FRAME_BYTES - record.header_bytes);
            std::copy_n(bytes.begin(), count, record.header.begin() + static_cast<std::ptrdiff_t>(record.header_bytes));
            record.header_bytes += count;
            bytes = bytes.subspan(count);
            if (record.header_bytes != FRAME_BYTES) continue;
            record.payload_left = get32(std::span<const Byte>(record.header).subspan(9, 4));
        }
        const auto count = std::min(bytes.size(), record.payload_left);
        if (count != 0 && !record.large_body && record.header[8] == BLOCK &&
            get32(std::span<const Byte>(record.header).subspan(9, 4)) == MAX_BLOCK_BYTES) {
            record.large_body = true;
            if (active) active->admitted_maximum_bodies.fetch_add(1);
        }
        if (count != 0 && count < record.payload_left && !record.partial_page && record.header[8] == HEADERS) {
            record.partial_page = true;
            if (active) active->admitted_partial_pages.fetch_add(1);
        }
        bytes = bytes.subspan(count);
        record.payload_left -= count;
        if (record.payload_left == 0) {
            ++record.turn_frames;
            record.header_bytes = 0;
        }
    }
}
} // namespace runtime_io

extern "C" int __real_socket(int, int, int);
extern "C" int __real_bind(int, const sockaddr*, socklen_t);
extern "C" int __real_connect(int, const sockaddr*, socklen_t);
extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __real_setsockopt(int, int, int, const void*, socklen_t);
extern "C" ssize_t __real_send(int, const void*, std::size_t, int);
extern "C" ssize_t __real_recv(int, void*, std::size_t, int);
extern "C" ssize_t __real_read(int, void*, std::size_t);
extern "C" int __real_close(int);
extern "C" int __real_poll(pollfd*, nfds_t, int);

extern "C" int __wrap_socket(int family, int type, int protocol) {
    const auto fd = __real_socket(family, type, protocol);
    if (runtime_io::active) {
        ++runtime_io::active->socket_calls;
        if (fd >= 0) runtime_io::active->add(fd, family);
    }
    return fd;
}
extern "C" int __wrap_bind(int fd, const sockaddr* address, socklen_t size) {
    if (auto* probe = runtime_io::active) {
        ++probe->bind_calls;
        if (auto* record = probe->find(fd)) record->listener = true;
    }
    return __real_bind(fd, address, size);
}
extern "C" int __wrap_connect(int fd, const sockaddr* address, socklen_t size) {
    if (auto* probe = runtime_io::active) {
        ++probe->connect_calls;
        ++probe->turn_connects;
        probe->published_connects.store(probe->connect_calls);
        if (auto* record = probe->find(fd)) {
            record->outbound = true;
            record->destination = runtime_io::destination(address, size);
        }
    }
    const auto result = __real_connect(fd, address, size);
    const int saved_errno = errno;
    if (auto* probe = runtime_io::active; probe && probe->stop_on_connect && probe->control) {
        probe->stopped_connect_result = result;
        probe->stopped_connect_errno = result < 0 ? saved_errno : 0;
        probe->stop_on_connect = false;
        probe->control->request_stop();
    }
    errno = saved_errno;
    return result;
}
extern "C" int __wrap_accept4(int fd, sockaddr* address, socklen_t* size, int flags) {
    auto* probe = runtime_io::active;
    if (probe) ++probe->turn_accepts;
    const auto accepted = __real_accept4(fd, address, size, flags);
    if (accepted >= 0 && probe) {
        const auto* parent = probe->find(fd);
        if (auto* record = probe->add(accepted, parent ? parent->family : AF_UNSPEC)) record->inbound = true;
        ++probe->active_inbound;
        ++probe->accepted;
        probe->published_accepts.store(probe->accepted);
    }
    return accepted;
}
extern "C" int __wrap_setsockopt(int fd, int level, int name, const void* value, socklen_t size) {
    if (auto* probe = runtime_io::active; probe && probe->fail_v6only && level == IPPROTO_IPV6 && name == IPV6_V6ONLY) {
        probe->v6only_failed = true;
        errno = EIO;
        return -1;
    }
    return __real_setsockopt(fd, level, name, value, size);
}
extern "C" ssize_t __wrap_send(int fd, const void* bytes, std::size_t size, int flags) {
    auto* probe = runtime_io::active;
    auto* record = probe ? probe->find(fd) : nullptr;
    if (!record || record->listener) return __real_send(fd, bytes, size, flags);
    ++record->turn_calls;
    ++record->attempts;
    probe->max_send_request = std::max(probe->max_send_request, size);
    if ((probe->blocked_output && record->destination == probe->blocked_output) ||
        (probe->inject_errors && record->attempts % 5 == 2)) {
        ++probe->again; errno = EAGAIN; return -1;
    }
    if (probe->inject_errors && record->attempts % 7 == 3) { ++probe->interrupted; errno = EINTR; return -1; }
    const auto limit = probe->send_chunk == 0 ? size : std::min(size, probe->send_chunk);
    const auto result = __real_send(fd, bytes, limit, flags);
    if (result > 0) {
        record->sent += static_cast<std::uint64_t>(result);
        record->turn_bytes += static_cast<std::uint64_t>(result);
        if (static_cast<std::size_t>(result) < size) ++probe->short_sends;
    }
    return result;
}
extern "C" ssize_t __wrap_recv(int fd, void* bytes, std::size_t size, int flags) {
    auto* probe = runtime_io::active;
    auto* record = probe ? probe->find(fd) : nullptr;
    if (!record || record->listener) return __real_recv(fd, bytes, size, flags);
    ++record->turn_calls;
    ++record->attempts;
    probe->max_receive_request = std::max(probe->max_receive_request, size);
    if (probe->inject_errors && record->attempts % 5 == 2) { ++probe->again; errno = EAGAIN; return -1; }
    if (probe->inject_errors && record->attempts % 7 == 3) { ++probe->interrupted; errno = EINTR; return -1; }
    const auto limit = probe->receive_chunk == 0 ? size : std::min(size, probe->receive_chunk);
    const auto result = __real_recv(fd, bytes, limit, flags);
    if (result > 0) {
        record->received += static_cast<std::uint64_t>(result);
        record->turn_bytes += static_cast<std::uint64_t>(result);
        runtime_io::received_frames(*record, {static_cast<const runtime_test::Byte*>(bytes), static_cast<std::size_t>(result)});
        if (static_cast<std::size_t>(result) < size) ++probe->short_reads;
        if (probe->after_receive) probe->after_receive();
    }
    return result;
}
extern "C" ssize_t __wrap_read(int fd, void* bytes, std::size_t size) {
    auto* probe = runtime_io::active;
    if (probe && probe->control && probe->completed_sql_failures && *probe->completed_sql_failures != 0 &&
        probe->stop_after_error_reads == 0) {
        struct stat description{};
        if (::fstat(fd, &description) == 0 && S_ISFIFO(description.st_mode) &&
            description.st_dev == probe->wake_device && description.st_ino == probe->wake_inode) {
            // This is the owner's wake read after the failed Node call unwound,
            // not a SQLite notification hook or a read of the database file.
            ++probe->stop_after_error_reads;
            probe->closed_at_error_stop = probe->database && sqlite3_get_autocommit(probe->database) != 0 &&
                sqlite3_txn_state(probe->database, nullptr) == SQLITE_TXN_NONE &&
                sqlite3_next_stmt(probe->database, nullptr) == nullptr;
            probe->control->request_stop();
        }
    }
    return __real_read(fd, bytes, size);
}
extern "C" int __wrap_close(int fd) {
    auto* probe = runtime_io::active;
    auto* record = probe ? probe->find(fd) : nullptr;
    const auto result = __real_close(fd);
    if (record && result == 0) {
        record->closed = true;
        --probe->active_sockets;
        if (record->inbound) --probe->active_inbound;
        ++probe->closed;
    }
    return result;
}
extern "C" int __wrap_poll(pollfd* descriptors, nfds_t count, int timeout) {
    auto* probe = runtime_io::active;
    if (probe) {
        probe->finish_turn();
        ++probe->polls;
        probe->published_polls.store(probe->polls);
        if (probe->database) {
            if (sqlite3_get_autocommit(probe->database) == 0 ||
                sqlite3_txn_state(probe->database, nullptr) != SQLITE_TXN_NONE) ++probe->sql_at_wait;
            if (sqlite3_next_stmt(probe->database, nullptr)) ++probe->statement_at_wait;
        }
        if (probe->active_inbound >= probe->inbound_cap) {
            ++probe->full_polls;
            for (nfds_t i = 0; i < count; ++i) {
                const auto* record = probe->find(descriptors[i].fd);
                if (record && record->listener && (descriptors[i].events & POLLIN) != 0) ++probe->polled_full_listener;
            }
        }
        // Request stop after the owner's last check but before its actual wait.
        if (probe->stop_before_poll && probe->control) {
            probe->stop_before_poll = false;
            probe->control->request_stop();
        }
    }
    const auto result = __real_poll(descriptors, count, timeout);
    if (probe && result > 0 && probe->inject_hangup) {
        for (nfds_t i = 0; i < count; ++i) {
            const auto* record = probe->find(descriptors[i].fd);
            if (record && !record->listener && (descriptors[i].revents & POLLIN) != 0) {
                descriptors[i].revents |= POLLHUP;
                ++probe->hangup_with_input;
                probe->inject_hangup = false;
                break;
            }
        }
    }
    return result;
}
