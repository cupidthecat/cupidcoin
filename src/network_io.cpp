// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_io.hpp"
#include "network_endpoint.hpp"
#include <algorithm>
#include <cerrno>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace cupid::transport {
using namespace wire;

void set_tcp_nodelay(int fd) noexcept {
    const int enabled = 1;
    (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
}

Socket::~Socket() { reset(); }
void Socket::reset() noexcept { if (fd_ >= 0) ::close(std::exchange(fd_, -1)); }
Socket& Socket::operator=(Socket&& other) noexcept {
    if (this != &other) { reset(); fd_ = std::exchange(other.fd_, -1); }
    return *this;
}

Clock::duration checked_duration(std::chrono::milliseconds duration, const char* operation) {
    if (duration <= std::chrono::milliseconds::zero() ||
        duration > std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max()))
        throw Error(std::string(operation) + " duration is outside the supported range");
    return std::chrono::duration_cast<Clock::duration>(duration);
}
Clock::time_point deadline_after(Clock::time_point now, Clock::duration duration,
                                 const char* operation) {
    if (now > Clock::time_point::max() - duration)
        throw Error(std::string(operation) + " deadline is outside the supported range");
    return now + duration;
}
int poll_timeout(Clock::time_point deadline) {
    if (deadline == Clock::time_point::max()) return -1;
    const auto now = Clock::now();
    if (now >= deadline) return 0;
    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
    return static_cast<int>(std::min<std::int64_t>(left, 5000));
}
void validate_service_limits(const ServeLimits& limits) {
    if (limits.max_peers == 0 || limits.max_peers > 1024 ||
        limits.max_accepts_per_round == 0 || limits.max_accepts_per_round > 1024 ||
        limits.max_accepts_per_second == 0 || limits.max_accepts_per_second > 1024)
        throw Error("serve peer and accept limits must be in 1..1024");
    if (limits.max_buffer_bytes < PEER_HEADER_BYTES)
        throw Error("serve buffer limit cannot hold one peer's frame headers");
    if (limits.max_io_bytes_per_peer == 0 ||
        limits.max_io_bytes_per_peer > MAX_BLOCK_BYTES + FRAME_HEADER_BYTES)
        throw Error("serve I/O quantum is outside the supported range");
    (void)checked_duration(limits.idle_timeout, "serve");
    (void)deadline_after(Clock::now(), checked_duration(limits.max_lifetime, "serve"), "serve");
}

Socket listen_socket(const PeerEndpoint& endpoint) {
    Socket listener(::socket(socket_family(endpoint), SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (listener.get() < 0) endpoint_error("create listen socket for", endpoint, errno);
    const int enabled = 1;
    if (endpoint.family() == PeerEndpoint::Family::ipv6 &&
        ::setsockopt(listener.get(), IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled)) != 0)
        endpoint_error("set IPv6-only listener for", endpoint, errno);
    if (::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0)
        endpoint_error("set address reuse for", endpoint, errno);
    const auto local = native_endpoint(endpoint);
    if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&local.address), local.size) != 0)
        endpoint_error("bind peer listener at", endpoint, errno);
    if (::listen(listener.get(), 16) != 0) endpoint_error("listen for peers at", endpoint, errno);
    return listener;
}
AcceptedSocket accept_socket(int listener, const PeerEndpoint& endpoint) {
    sockaddr_storage address{};
    socklen_t length = sizeof(address);
    const int fd = ::accept4(listener, reinterpret_cast<sockaddr*>(&address), &length,
                             SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) {
        const int failure = errno;
        if (failure == EAGAIN || failure == EWOULDBLOCK) return {Socket{}, {}, true};
        // Pending Linux connection failures consume one bounded accept attempt.
        if (failure == EINTR || failure == ECONNABORTED || failure == ENETDOWN || failure == EPROTO ||
            failure == ENOPROTOOPT || failure == EHOSTDOWN || failure == ENONET ||
            failure == EHOSTUNREACH || failure == EOPNOTSUPP || failure == ENETUNREACH)
            return {Socket{}, {}, false};
        endpoint_error("accept peer at", endpoint, failure);
    }
    AcceptedSocket result{Socket(fd), accepted_endpoint(address, length), false};
    const auto family = socket_family(endpoint);
    if (!result.remote || address.ss_family != family || socket_family(*result.remote) != family ||
        result.remote->is_unspecified() || (endpoint.is_loopback() && !result.remote->is_loopback()))
        result.remote.reset();
    return result;
}

void Payload::assign(std::span<const Byte> bytes) {
    allocate(bytes.size());
    if (!bytes.empty()) std::copy(bytes.begin(), bytes.end(), data_.get());
}
FrameIO::FrameIO(Socket socket, PeerEndpoint endpoint, BufferBudget& budget,
                 std::uint32_t network, Clock::duration idle, Clock::duration lifetime,
                 OperationBudget* operation, bool transfer_idle)
    : socket_(std::move(socket)), endpoint_(endpoint), headers_(budget), incoming_(budget),
      outgoing_(budget), network_(network), idle_(idle),
      lifetime_(deadline_after(Clock::now(), lifetime, "peer")), idle_deadline_(lifetime_),
      operation_(operation), transfer_idle_(transfer_idle) {
    if (!headers_.ensure(PEER_HEADER_BYTES)) throw NoBufferCredit{};
    progress();
}
[[noreturn]] void FrameIO::error(const char* message) const {
    throw Error(std::string(message) + ": " + endpoint_.to_string());
}
Clock::time_point FrameIO::deadline() const noexcept {
    auto value = std::min(lifetime_, idle_deadline_);
    if (operation_) value = std::min(value, operation_->deadline());
    return value;
}
void FrameIO::check_deadline() const {
    if (operation_) operation_->check_time();
    const auto now = Clock::now();
    if (now >= lifetime_) error("peer connection lifetime exceeded");
    if (now >= idle_deadline_) error("peer transfer timed out");
}
void FrameIO::progress() noexcept {
    const auto now = Clock::now();
    idle_deadline_ = now >= lifetime_ || idle_ >= lifetime_ - now ? lifetime_ : now + idle_;
}
void FrameIO::begin_transfer() noexcept {
    // The legacy client starts an idle allowance for each logical transfer.
    // Continuous runtime sessions refresh idle time only after positive I/O.
    if (transfer_idle_) progress();
}
void FrameIO::charge(std::size_t bytes) {
    if (bytes > MAX_STREAM_BYTES - stream_bytes_) error("peer stream byte limit exceeded");
    if (operation_) operation_->charge(bytes);
    stream_bytes_ += bytes;
}
void FrameIO::start_receive() {
    if (!header_charged_) {
        charge(FRAME_HEADER_BYTES);
        header_charged_ = true;
        begin_transfer();
    }
}
void FrameIO::receive(std::initializer_list<Byte> allowed, std::size_t& bytes_left,
                      std::size_t& attempts_left) {
    start_receive();
    while (bytes_left != 0 && attempts_left != 0 && !complete()) {
        check_deadline();
        auto target = message_ ? incoming_.bytes().subspan(incoming_size_) :
                                std::span<Byte>(incoming_header_).subspan(incoming_header_size_);
        target = target.first(std::min(target.size(), bytes_left));
        --attempts_left;
        const auto count = ::recv(fd(), target.data(), target.size(), MSG_DONTWAIT);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (count < 0) endpoint_error("receive peer data from", endpoint_, errno);
        if (count == 0) {
            if (incoming_header_size_ == 0)
                throw PeerClosed("truncated peer frame: " + endpoint_.to_string());
            error("truncated peer frame");
        }
        const auto consumed = static_cast<std::size_t>(count);
        bytes_left -= consumed;
        progress();
        if (message_) incoming_size_ += consumed;
        else {
            incoming_header_size_ += consumed;
            if (incoming_header_size_ == FRAME_HEADER_BYTES) {
                message_ = decode_frame_header(incoming_header_, allowed);
                charge(message_->payload_size);
                incoming_.reserve(message_->payload_size);
                incoming_.allocate(message_->payload_size);
            }
        }
    }
}
void FrameIO::send(std::size_t& bytes_left, std::size_t& attempts_left) {
    while (has_output_ && bytes_left != 0 && attempts_left != 0) {
        check_deadline();
        const auto data = outgoing_offset_ < FRAME_HEADER_BYTES ?
            std::span<const Byte>(outgoing_header_).subspan(outgoing_offset_) :
            std::span<const Byte>(outgoing_.bytes()).subspan(outgoing_offset_ - FRAME_HEADER_BYTES);
        const auto length = std::min(data.size(), bytes_left);
        --attempts_left;
        const auto count = ::send(fd(), data.data(), length, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (count < 0) endpoint_error("send peer data to", endpoint_, errno);
        if (count == 0) error("peer closed while sending");
        const auto consumed = static_cast<std::size_t>(count);
        bytes_left -= consumed;
        outgoing_offset_ += consumed;
        progress();
        if (outgoing_offset_ == FRAME_HEADER_BYTES + outgoing_.size()) reset_output();
    }
}
void FrameIO::queue(Byte type, std::span<const Byte> payload) {
    assert(!has_output_);
    if (!valid_message_size(type, payload.size())) error("invalid wire message size");
    charge(FRAME_HEADER_BYTES + payload.size());
    outgoing_.reserve(payload.size());
    outgoing_.assign(payload);
    outgoing_header_ = encode_frame_header(network_, type, payload);
    outgoing_offset_ = 0;
    has_output_ = true;
    begin_transfer();
}
void FrameIO::verify() const {
    assert(complete());
    check_frame_payload(network_, *message_, incoming_.bytes());
}
void FrameIO::reset_input() noexcept {
    incoming_.clear(); incoming_header_size_ = 0; incoming_size_ = 0;
    message_.reset(); header_charged_ = false;
}
void FrameIO::reset_output() noexcept {
    outgoing_.clear(); outgoing_offset_ = 0; has_output_ = false;
}
} // namespace cupid::transport
