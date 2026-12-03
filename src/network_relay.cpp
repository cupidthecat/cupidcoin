// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_relay.hpp"
#include "network_endpoint.hpp"
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>

namespace cupid::transport {
using namespace wire;

RelaySession::RelaySession(const PeerEndpoint& endpoint, const Transaction& tx, const Hash& id,
                           std::uint32_t network, const Hash& genesis, const ServeLimits& limits)
    : endpoint_(endpoint), id_(id), genesis_(genesis), limits_(limits), network_(network),
      connect_deadline_(deadline_after(Clock::now(), std::chrono::seconds(5), "relay")) {
    try {
        if (tx.network != network_) throw Error("transaction belongs to another relay network");
        const auto encoded = encode_transaction(tx);
        encoded_.reserve(encoded.size());
        encoded_.assign(encoded);
        connecting_ = Socket(::socket(socket_family(endpoint_), SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
        if (connecting_.get() < 0) endpoint_error("create relay socket for", endpoint_, errno);
        const auto target = native_endpoint(endpoint_);
        if (::connect(connecting_.get(), reinterpret_cast<const sockaddr*>(&target.address), target.size) == 0)
            connected();
        else if (errno != EINPROGRESS) endpoint_error("connect relay peer", endpoint_, errno);
    } catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
}

void RelaySession::connected() {
    io_ = std::make_unique<FrameIO>(std::move(connecting_), endpoint_, memory_, network_,
        checked_duration(limits_.idle_timeout, "relay"), checked_duration(limits_.max_lifetime, "relay"));
    io_->queue(HELLO, greeting(network_, genesis_));
    phase_ = Phase::send_hello;
}

int RelaySession::fd() const noexcept {
    return finished_ ? -1 : (io_ ? io_->fd() : connecting_.get());
}
short RelaySession::events() const noexcept {
    return !io_ || io_->has_output() ? POLLOUT : POLLIN;
}
Clock::time_point RelaySession::deadline() const noexcept {
    return finished_ ? Clock::time_point::max() : (io_ ? io_->deadline() : connect_deadline_);
}
void RelaySession::finish(bool acknowledged) noexcept {
    finished_ = true;
    acknowledged_ = acknowledged;
    encoded_.clear();
    if (io_) io_->clear();
    // The owner retires the descriptors after consuming the readiness snapshot.
}
void RelaySession::cancel() noexcept { cancelled_ = true; finish(); }
void RelaySession::maintain() {
    if (!finished_ && Clock::now() >= deadline()) finish();
}

void RelaySession::service(short events) {
    maintain();
    if (finished_) return;
    try {
        if ((events & POLLNVAL) != 0) throw Error("invalid relay descriptor");
        if (phase_ == Phase::connecting) {
            int failure = 0;
            socklen_t size = sizeof(failure);
            if (::getsockopt(connecting_.get(), SOL_SOCKET, SO_ERROR, &failure, &size) != 0 ||
                size != sizeof(failure) || failure != 0)
                throw Error("relay peer connection failed");
            connected();
        }
        auto bytes = limits_.max_io_bytes_per_peer;
        auto attempts = IO_ATTEMPTS_PER_ROUND;
        if (io_->has_output()) {
            io_->send(bytes, attempts);
            if (io_->has_output()) return;
            phase_ = phase_ == Phase::send_hello ? Phase::hello : Phase::ack;
        }
        if (phase_ == Phase::hello) {
            io_->receive({HELLO}, bytes, attempts);
            if (!io_->complete()) return;
            io_->verify();
            check_greeting(io_->message_type(), io_->incoming().bytes(), greeting(network_, genesis_));
            io_->reset_input();
            io_->queue(TX, encoded_.bytes());
            encoded_.clear();
            phase_ = Phase::send_tx;
        } else if (phase_ == Phase::ack) {
            io_->receive({ACK}, bytes, attempts);
            if (!io_->complete()) return;
            io_->verify();
            if (io_->message_type() != ACK || get_hash(io_->incoming().bytes()) != id_)
                throw Error("invalid relay transaction acknowledgement");
            finish(true);
        } else throw Error("invalid relay state");
    } catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
}
} // namespace cupid::transport
