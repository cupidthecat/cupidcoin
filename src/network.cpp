// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include "network_endpoint.hpp"
#include "network_sync.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>

namespace cupid {
namespace {
using namespace wire;
using namespace transport;

// Standalone relay has no Node and may use a synchronous socket driver. The
// continuously running owner never calls this connection loop.
Socket connect_relay(const PeerEndpoint& endpoint) {
    endpoint.require_peer();
    const auto target = native_endpoint(endpoint);
    const auto deadline = deadline_after(Clock::now(), std::chrono::seconds(5), "peer");
    do {
        Socket socket(::socket(socket_family(endpoint), SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket.get() < 0) endpoint_error("create client socket for", endpoint, errno);
        const auto flags = ::fcntl(socket.get(), F_GETFL, 0);
        if (flags < 0 || ::fcntl(socket.get(), F_SETFL, flags | O_NONBLOCK) != 0)
            endpoint_error("set nonblocking connect for", endpoint, errno);
        int failure = 0;
        if (::connect(socket.get(), reinterpret_cast<const sockaddr*>(&target.address), target.size) != 0) {
            failure = errno;
            if (failure == EINPROGRESS) {
                for (;;) {
                    if (Clock::now() >= deadline)
                        throw Error("peer connection timed out: " + endpoint.to_string());
                    pollfd event{socket.get(), POLLOUT, 0};
                    const int ready = ::poll(&event, 1, poll_timeout(deadline));
                    if (ready < 0 && errno == EINTR) continue;
                    if (ready < 0) endpoint_error("poll peer connection to", endpoint, errno);
                    if (ready == 0) continue;
                    socklen_t size = sizeof(failure);
                    if (::getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, &failure, &size) != 0)
                        endpoint_error("check peer connection to", endpoint, errno);
                    break;
                }
            }
        }
        if (failure == 0) {
            if (::fcntl(socket.get(), F_SETFL, flags) != 0)
                endpoint_error("restore blocking socket for", endpoint, errno);
            return socket;
        }
        if (failure != ECONNREFUSED || !endpoint.is_loopback())
            endpoint_error("connect peer", endpoint, failure);
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + std::chrono::milliseconds(10)));
    } while (Clock::now() < deadline);
    throw Error("no CupidCoin peer is listening at " + endpoint.to_string());
}
void wait_frame(FrameIO& io, const PeerEndpoint& endpoint, short interest) {
    for (;;) {
        io.check_deadline();
        pollfd event{io.fd(), interest, 0};
        const int ready = ::poll(&event, 1, poll_timeout(io.deadline()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) endpoint_error("poll peer data from", endpoint, errno);
        if (ready == 0) continue;
        io.check_deadline();
        return;
    }
}
void send_frame(FrameIO& io, const PeerEndpoint& endpoint, Byte type, std::span<const Byte> payload) {
    io.queue(type, payload);
    while (io.has_output()) {
        wait_frame(io, endpoint, POLLOUT);
        std::size_t bytes = MAX_BLOCK_BYTES + FRAME_HEADER_BYTES;
        std::size_t attempts = IO_ATTEMPTS_PER_ROUND;
        io.send(bytes, attempts);
    }
}
void receive_frame(FrameIO& io, const PeerEndpoint& endpoint, std::initializer_list<Byte> allowed) {
    io.start_receive();
    while (!io.complete()) {
        wait_frame(io, endpoint, POLLIN);
        std::size_t bytes = MAX_BLOCK_BYTES + FRAME_HEADER_BYTES;
        std::size_t attempts = IO_ATTEMPTS_PER_ROUND;
        io.receive(allowed, bytes, attempts);
    }
    io.verify();
}
} // namespace

void validate_sync_limits(const SyncLimits& limits) { (void)transport::sync_deadline(limits); }

SyncResult sync_peer(Node& node, const PeerEndpoint& endpoint, SyncLimits limits) {
    endpoint.require_peer();
    transport::SyncSession session(node, endpoint, limits, {});
    while (!session.finished()) {
        session.maintain();
        if (session.finished()) break;
        if (session.dial_ready()) session.dial();
        if (session.finished()) break;
        pollfd event{session.fd(), session.events(), 0};
        const auto count = session.fd() >= 0 ? nfds_t{1} : nfds_t{0};
        const int ready = ::poll(count == 0 ? nullptr : &event, count,
                                 transport::poll_timeout(session.deadline()));
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) {
            session.poll_failure(errno);
            continue;
        }
        if (ready > 0) session.service(event.revents);
    }
    if (session.failure()) std::rethrow_exception(session.failure());
    return session.result();
}
SyncResult sync_peer(Node& node, std::uint16_t port, SyncLimits limits) {
    return sync_peer(node, PeerEndpoint::loopback(port), limits);
}

Hash relay_transaction(const Transaction& tx, const PeerEndpoint& endpoint,
                       const ConsensusParams& params) {
    if (tx.network != params.network) throw Error("transaction belongs to another network");
    auto socket = connect_relay(endpoint);
    BufferBudget memory(OUTBOUND_SLOT_BYTES);
    FrameIO io(std::move(socket), endpoint, memory, tx.network,
               std::chrono::seconds(5), std::chrono::seconds(60), nullptr, true);
    const auto hello = greeting(params.network, block_id(genesis_block(params).header));
    send_frame(io, endpoint, HELLO, hello);
    receive_frame(io, endpoint, {HELLO});
    check_greeting(io.message_type(), io.incoming().bytes(), hello);
    io.reset_input();
    send_frame(io, endpoint, TX, encode_transaction(tx));
    receive_frame(io, endpoint, {ACK});
    const auto expected = transaction_id(tx);
    if (io.message_type() != ACK ||
        !std::equal(io.incoming().bytes().begin(), io.incoming().bytes().end(), expected.begin(), expected.end()))
        throw Error("peer returned an invalid transaction acknowledgement");
    return expected;
}
Hash relay_transaction(const Transaction& tx, std::uint16_t port) {
    return relay_transaction(tx, PeerEndpoint::loopback(port));
}
} // namespace cupid
