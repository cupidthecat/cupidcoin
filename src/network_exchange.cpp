// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_exchange.hpp"
#include "network_endpoint.hpp"
#include "peer_discovery.hpp"
#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>

namespace cupid::transport {
using namespace wire;

PeerExchange::PeerExchange(const PeerEndpoint& endpoint, std::uint32_t network,
                           const Hash& genesis, const ServeLimits& limits)
    : endpoint_(endpoint), genesis_(genesis), limits_(limits), network_(network),
      connect_deadline_(deadline_after(Clock::now(), std::chrono::seconds(5), "peer request")) {}

PeerExchange::PeerExchange(const PeerEndpoint& endpoint, const Transaction& tx, const Hash& id,
                           std::uint32_t network, const Hash& genesis, const ServeLimits& limits)
    : PeerExchange(endpoint, network, genesis, limits) {
    id_ = id;
    try {
        if (tx.network != network_) throw Error("transaction belongs to another relay network");
        const auto encoded = encode_transaction(tx);
        encoded_.reserve(encoded.size());
        encoded_.assign(encoded);
        connect();
    } catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
}

PeerExchange::PeerExchange(const PeerEndpoint& endpoint, std::uint16_t discovery_port,
                           std::uint32_t network, const Hash& genesis, const ServeLimits& limits)
    : PeerExchange(endpoint, network, genesis, limits) {
    discovery_port_ = discovery_port;
    try { connect(); }
    catch (const NoBufferCredit&) { finish(); }
    catch (const Error&) { finish(); }
}

PeerExchange::PeerExchange(const PeerEndpoint& endpoint, Node& node, const Hash& block,
                           const ServeLimits& limits)
    : PeerExchange(endpoint, node.chain().params().network, node.chain().genesis_id(), limits) {
    offered_block_ = block;
    block_source_ = &node;
    try {
        const auto encoded = encode_header(node.chain().header(block));
        encoded_.reserve(encoded.size());
        encoded_.assign(encoded);
        connect();
    } catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
}

void PeerExchange::connect() {
    connecting_ = Socket(::socket(socket_family(endpoint_), SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (connecting_.get() < 0) endpoint_error("create request socket for", endpoint_, errno);
    const auto target = native_endpoint(endpoint_);
    if (::connect(connecting_.get(), reinterpret_cast<const sockaddr*>(&target.address), target.size) == 0)
        connected();
    else if (errno != EINPROGRESS) endpoint_error("connect request peer", endpoint_, errno);
}

void PeerExchange::connected() {
    io_ = std::make_unique<FrameIO>(std::move(connecting_), endpoint_, memory_, network_,
        checked_duration(limits_.idle_timeout, "peer request"),
        checked_duration(limits_.max_lifetime, "peer request"));
    io_->queue(HELLO, greeting(network_, genesis_));
    phase_ = Phase::send_hello;
}

int PeerExchange::fd() const noexcept {
    return finished_ ? -1 : (io_ ? io_->fd() : connecting_.get());
}
short PeerExchange::events() const noexcept {
    return !io_ || io_->has_output() ? POLLOUT : POLLIN;
}
Clock::time_point PeerExchange::deadline() const noexcept {
    if (finished_) return Clock::time_point::max();
    if (!io_) return connect_deadline_;
    return id_ || offered_block_ ? io_->deadline() : std::min(io_->deadline(), connect_deadline_);
}
void PeerExchange::finish(bool succeeded) noexcept {
    finished_ = true;
    succeeded_ = succeeded;
    encoded_.clear();
    if (io_) io_->clear();
    // The owner retires the descriptors after consuming the readiness snapshot.
}
void PeerExchange::cancel() noexcept { cancelled_ = true; finish(); }
void PeerExchange::maintain() {
    if (!finished_ && Clock::now() >= deadline()) finish();
}

void PeerExchange::read_reply(std::size_t& bytes, std::size_t& attempts) {
    if (offered_block_ && phase_ == Phase::reply) io_->receive({ACK, GETBLOCK, DEFER_BLOCK}, bytes, attempts);
    else io_->receive({id_ || offered_block_ ? ACK : PEERS}, bytes, attempts);
    if (!io_->complete()) return;
    io_->verify();
    const auto response = io_->message_type();
    if (response == DEFER_BLOCK) { finish(); return; }
    if (offered_block_) {
        if (get_hash(io_->incoming().bytes()) != *offered_block_)
            throw Error("invalid response to offered block");
        if (response == GETBLOCK) {
            io_->reset_input();
            io_->outgoing().reserve(MAX_BLOCK_BYTES);
            io_->queue(BLOCK, encode_block(block_source_->block(*offered_block_)));
            phase_ = Phase::send_body;
            return;
        }
    } else if (id_) {
        if (get_hash(io_->incoming().bytes()) != *id_)
            throw Error("invalid relay transaction acknowledgement");
    } else peers_ = decode_peers(io_->incoming().bytes(), discovery_port_);
    finish(true);
}

void PeerExchange::service(short events) {
    maintain();
    if (finished_) return;
    try {
        if ((events & POLLNVAL) != 0) throw Error("invalid request descriptor");
        if (phase_ == Phase::connecting) {
            int failure = 0;
            socklen_t size = sizeof(failure);
            if (::getsockopt(connecting_.get(), SOL_SOCKET, SO_ERROR, &failure, &size) != 0 ||
                size != sizeof(failure) || failure != 0)
                throw Error("peer request connection failed");
            connected();
        }
        auto bytes = limits_.max_io_bytes_per_peer;
        auto attempts = IO_ATTEMPTS_PER_ROUND;
        if (io_->has_output()) {
            io_->send(bytes, attempts);
            if (io_->has_output()) return;
            if (phase_ == Phase::send_hello) phase_ = Phase::hello;
            else phase_ = phase_ == Phase::send_body ? Phase::body_ack : Phase::reply;
        }
        if (phase_ == Phase::hello) {
            io_->receive({HELLO}, bytes, attempts);
            if (!io_->complete()) return;
            io_->verify();
            check_greeting(io_->message_type(), io_->incoming().bytes(), greeting(network_, genesis_));
            io_->reset_input();
            const auto request = offered_block_ ? OFFER_BLOCK : (id_ ? TX : GETPEERS);
            io_->queue(request, encoded_.bytes());
            encoded_.clear();
            phase_ = Phase::send_request;
        } else if (phase_ == Phase::reply || phase_ == Phase::body_ack) read_reply(bytes, attempts);
        else throw Error("invalid peer request state");
    } catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
}
} // namespace cupid::transport
