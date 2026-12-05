// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_exchange.hpp"
#include "network_endpoint.hpp"
#include "peer_discovery.hpp"
#include <algorithm>
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <utility>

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

PeerExchange::PeerExchange(const PeerEndpoint& endpoint, OmittedBodyIdentity body, std::uint32_t network,
                           const Hash& genesis, const ServeLimits& limits, const SyncLimits& sync,
                           BlockDownloads& downloads, bool reuse)
    : PeerExchange(endpoint, network, genesis, limits) {
    recovery_.emplace(body, sync, downloads, reuse);
    try {
        recovery_->budget.begin_page();
        if (recovery_->download.try_acquire(body.id)) connect();
        else finish();
    } catch (const LimitReached&) { finish(); }
      catch (const NoBufferCredit&) { finish(); }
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
        checked_duration(limits_.max_lifetime, "peer request"),
        recovery_ ? &recovery_->budget : nullptr, recovery_.has_value());
    if (recovery_ && recovery_->reuse) set_tcp_nodelay(io_->fd());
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
    if (!io_) return recovery_ ? std::min(connect_deadline_, recovery_->budget.deadline()) : connect_deadline_;
    return id_ || offered_block_ || recovery_ ? io_->deadline() : std::min(io_->deadline(), connect_deadline_);
}
void PeerExchange::finish(bool succeeded) noexcept {
    finished_ = true;
    succeeded_ = succeeded;
    encoded_.clear();
    // A verified historical reply remains charged until the owner consumes
    // it. The lease outlives the write that restores those bytes.
    if (io_ && (!recovery_ || !succeeded)) io_->clear();
    // The owner retires the descriptors after consuming the readiness snapshot.
}
void PeerExchange::cancel() noexcept { cancelled_ = true; finish(); }
void PeerExchange::maintain() {
    const auto now = Clock::now();
    if (!finished_ && now >= deadline()) {
        if (recovery_ && recovery_->requested > 1 && now >= recovery_->budget.deadline())
            recovery_->budget_exhausted = true;
        finish();
    }
}

std::span<const Byte> PeerExchange::recovered_body() const noexcept {
    if (!recovery_ || !succeeded_) return {};
    return std::as_const(*io_).incoming().bytes();
}

bool PeerExchange::history_probe_failed() const noexcept {
    return recovery_ && recovery_->reuse && recovery_->requested == 1 &&
           phase_ == Phase::reply && !recovery_->valid_reply;
}

bool PeerExchange::can_continue_history() const noexcept {
    return finished_ && recovery_ && recovery_->reuse && recovery_->valid_reply &&
           recovery_->requested < MAX_BODY_SESSION_REQUESTS && Clock::now() < io_->deadline();
}

bool PeerExchange::continue_history(OmittedBodyIdentity body) {
    if (!can_continue_history()) return false;
    // The runtime has already committed the verified reply or handled absence.
    // Release its bytes and lease before reserving space for the next body.
    io_->reset_input();
    recovery_->download.release();
    try {
        recovery_->budget.begin_page();
        if (!recovery_->download.try_acquire(body.id)) return false;
        recovery_->budget.begin_block();
        io_->incoming().reserve(MAX_BLOCK_BYTES);
        io_->queue(GET_BODY_BY_ID, body.id);
        recovery_->body = body;
        recovery_->valid_reply = false;
        ++recovery_->requested;
        phase_ = Phase::send_request;
        finished_ = false;
        succeeded_ = false;
        return true;
    } catch (const LimitReached&) { finish(); }
      catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
    return false;
}

void PeerExchange::read_reply(std::size_t& bytes, std::size_t& attempts) {
    if (recovery_) io_->receive({BLOCK, BODY_UNAVAILABLE}, bytes, attempts);
    else if (offered_block_ && phase_ == Phase::reply) io_->receive({ACK, GETBLOCK, DEFER_BLOCK}, bytes, attempts);
    else io_->receive({id_ || offered_block_ ? ACK : PEERS}, bytes, attempts);
    if (!io_->complete()) return;
    io_->verify();
    const auto response = io_->message_type();
    if (recovery_) {
        const bool found = check_historical_reply(response, io_->incoming().bytes(),
                                                 recovery_->body.id, recovery_->body.body_hash);
        recovery_->valid_reply = true;
        finish(found);
        return;
    }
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
            if (recovery_) {
                recovery_->budget.begin_block();
                io_->incoming().reserve(MAX_BLOCK_BYTES);
                io_->queue(recovery_->reuse ? GET_BODY_SESSION : GET_BODY_BY_ID, recovery_->body.id);
                ++recovery_->requested;
            } else {
                const auto request = offered_block_ ? OFFER_BLOCK : (id_ ? TX : GETPEERS);
                io_->queue(request, encoded_.bytes());
                encoded_.clear();
            }
            phase_ = Phase::send_request;
        } else if (phase_ == Phase::reply || phase_ == Phase::body_ack) read_reply(bytes, attempts);
        else throw Error("invalid peer request state");
    } catch (const LimitReached&) {
        if (recovery_ && recovery_->requested > 1) recovery_->budget_exhausted = true;
        finish();
    }
      catch (const NoBufferCredit&) { finish(); }
      catch (const Error&) { finish(); }
}
} // namespace cupid::transport
