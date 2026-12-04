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

// Standalone exchanges use a synchronous socket driver. The continuously
// running owner never calls this connection loop.
Socket connect_one_shot(const PeerEndpoint& endpoint, OperationBudget* budget = nullptr) {
    endpoint.require_peer();
    const auto target = native_endpoint(endpoint);
    auto deadline = deadline_after(Clock::now(), std::chrono::seconds(5), "peer");
    if (budget) deadline = std::min(deadline, budget->deadline());
    do {
        if (budget) budget->check_time();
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
                    if (budget) budget->check_time();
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
    if (budget) budget->check_time();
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

HistoricalBodyResult fetch_historical_body(const Node& node, const PeerEndpoint& endpoint,
                                           const Hash& id, SyncLimits limits) {
    endpoint.require_peer();
    SyncBudget budget(limits);
    HistoricalBodyResult result;
    try {
        budget.begin_page();
        const auto& chain = node.chain();
        if (!chain.contains(id)) throw Error("unknown historical block ID");
        const auto expected = chain.entry(id).body_hash;
        const auto network = chain.params().network;
        const auto hello = greeting(network, chain.genesis_id());
        auto socket = connect_one_shot(endpoint, &budget);
        BufferBudget memory(OUTBOUND_SLOT_BYTES);
        FrameIO io(std::move(socket), endpoint, memory, network,
                   std::chrono::seconds(5), std::chrono::seconds(60), &budget, true);
        send_frame(io, endpoint, HELLO, hello);
        receive_frame(io, endpoint, {HELLO});
        check_greeting(io.message_type(), io.incoming().bytes(), hello);
        io.reset_input();
        budget.begin_block();
        io.incoming().reserve(MAX_BLOCK_BYTES);
        send_frame(io, endpoint, GET_BODY_BY_ID, id);
        receive_frame(io, endpoint, {BLOCK, BODY_UNAVAILABLE});
        const auto bytes = io.incoming().bytes();
        if (io.message_type() == BODY_UNAVAILABLE) {
            if (get_hash(bytes) != id) throw Error("peer reported a different block unavailable");
        } else {
            if (block_id(decode_header(bytes.first(BLOCK_HEADER_BYTES))) != id)
                throw Error("peer returned an unrequested historical block");
            // The validated index commits to the entire accepted canonical body,
            // independently of the checksum supplied in the peer's frame.
            if (block_body_checksum(bytes) != expected)
                throw Error("historical block body checksum differs from validated entry");
            result.body.emplace(bytes.begin(), bytes.end());
        }
    } catch (const LimitReached& reached) {
        result.stop = reached.reason;
    }
    result.charged_bytes = budget.charged_bytes();
    return result;
}

Hash relay_transaction(const Transaction& tx, const PeerEndpoint& endpoint,
                       const ConsensusParams& params) {
    if (tx.network != params.network) throw Error("transaction belongs to another network");
    auto socket = connect_one_shot(endpoint);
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
