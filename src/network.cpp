// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include "network_endpoint.hpp"
#include "network_sync.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <utility>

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

std::optional<Bytes> request_historical_body(const PeerEndpoint& endpoint, std::uint32_t network,
                                            const Hash& genesis, const Hash& id, const Hash& expected,
                                            SyncBudget& budget) {
    const auto hello = greeting(network, genesis);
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
    if (!check_historical_reply(io.message_type(), bytes, id, expected)) return std::nullopt;
    return Bytes(bytes.begin(), bytes.end());
}

Bytes fetch_from_peers(std::span<const PeerEndpoint> peers, std::uint32_t network, const Hash& genesis,
                       const BlockBodyIdentity& record, SyncBudget& budget) {
    std::string failure;
    try {
        for (const auto& peer : peers) {
            budget.begin_page();
            try {
                if (auto body = request_historical_body(peer, network, genesis, record.id, record.body_hash, budget))
                    return std::move(*body);
                failure = peer.to_string() + " reports the body unavailable";
            } catch (const Error& error) {
                failure = peer.to_string() + ": " + error.what();
            }
        }
    } catch (const LimitReached& reached) {
        switch (reached.reason) {
            case SyncStop::block_limit: throw Error("peer recovery exhausted the block request allowance");
            case SyncStop::byte_limit: throw Error("peer recovery exhausted the wire byte allowance");
            case SyncStop::time_limit: throw Error("peer recovery exceeded its network time allowance");
            case SyncStop::complete: throw Error("unexpected peer recovery limit");
        }
        throw Error("unknown peer recovery limit");
    }
    throw Error("could not recover historical block " + hex(record.id) + ": " + failure);
}

void write_candidate(std::FILE* file, std::span<const Byte> body) {
    Bytes length;
    put32(length, static_cast<std::uint32_t>(body.size()));
    if (std::fwrite(length.data(), 1, length.size(), file) != length.size() ||
        std::fwrite(body.data(), 1, body.size(), file) != body.size())
        throw Error("cannot stage recovered block body");
}

Block read_candidate(std::FILE* file, const OmittedBodyIdentity& record) {
    std::array<Byte, 4> length{};
    if (std::fread(length.data(), 1, length.size(), file) != length.size())
        throw Error("cannot read recovered block length");
    const auto size = get32(length);
    if (size < BLOCK_HEADER_BYTES + 4 || size > MAX_BLOCK_BYTES)
        throw Error("staged block length is outside canonical limits");
    Bytes body(size);
    if (std::fread(body.data(), 1, body.size(), file) != body.size() || block_body_checksum(body) != record.body_hash)
        throw Error("staged block bytes differ from the expected body");
    auto block = decode_block(body);
    if (block_id(block.header) != record.id || encode_block(block) != body)
        throw Error("staged block identity or canonical encoding differs");
    return block;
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
        const auto checksum = chain.entry(id).body_hash;
        result.body = request_historical_body(endpoint, chain.params().network, chain.genesis_id(), id, checksum, budget);
    } catch (const LimitReached& reached) {
        result.stop = reached.reason;
    }
    result.charged_bytes = budget.charged_bytes();
    return result;
}

PeerBodyRecoveryReport restore_omissions_from_peers(const std::filesystem::path& directory,
    const ConsensusParams& params, std::span<const PeerEndpoint> peers, SyncLimits limits, HistoryRecoveryMode mode) {
    if (peers.empty()) throw Error("peer recovery requires at least one explicit endpoint");
    for (const auto& peer : peers) peer.require_peer();
    validate_sync_limits(limits);
    const auto omitted = Chainstate::omitted_bodies(directory, params, limits.max_blocks, mode);
    if (omitted.empty()) {
        return {Chainstate::restore_omitted_bodies(directory, params, [](const Chainstate::BodyConsumer&) {}, mode), 0};
    }
    const auto close_stage = [](std::FILE* file) { (void)std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(close_stage)> stage(std::tmpfile(), close_stage);
    if (!stage || ::fcntl(::fileno(stage.get()), F_SETFD, FD_CLOEXEC) != 0)
        throw Error("cannot open private peer recovery staging file");
    SyncBudget budget(limits);
    const auto genesis = block_id(genesis_block(params).header);
    for (const auto& record : omitted)
        write_candidate(stage.get(), fetch_from_peers(peers, params.network, genesis, record, budget));
    if (std::fflush(stage.get()) != 0 || std::fseek(stage.get(), 0, SEEK_SET) != 0)
        throw Error("cannot finish peer recovery staging");
    const auto count = Chainstate::restore_omitted_bodies(directory, params, [&](const Chainstate::BodyConsumer& consume) {
        for (const auto& record : omitted)
            consume(read_candidate(stage.get(), record), record.body_hash);
        if (std::fgetc(stage.get()) != EOF || std::ferror(stage.get()))
            throw Error("invalid end of peer recovery staging file");
    }, mode);
    return {count, budget.charged_bytes()};
}

PeerBranchRecoveryReport restore_branch_from_peers(const std::filesystem::path& directory,
    const ConsensusParams& params, const RestartAnchor& anchor, const Hash& ancestor, const Hash& target,
    std::span<const PeerEndpoint> peers, SyncLimits limits) {
    if (peers.empty()) throw Error("peer recovery requires at least one explicit endpoint");
    for (const auto& peer : peers) peer.require_peer();
    validate_sync_limits(limits);
    const auto genesis = block_id(genesis_block(params).header);
    PeerBranchRecoveryReport report;
    report.branch = Chainstate::restore_branch_nodes(directory, params, anchor, ancestor, target,
        [&](std::span<const BlockBodyIdentity> lineage, const Chainstate::BodyConsumer& consume) {
            if (lineage.size() > limits.max_blocks)
                throw Error("peer recovery exhausted the block request allowance");
            SyncBudget budget(limits);
            for (const auto& identity : lineage) {
                auto body = fetch_from_peers(peers, params.network, genesis, identity, budget);
                consume(decode_block(body), identity.body_hash);
            }
            report.charged_bytes = budget.charged_bytes();
        });
    return report;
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
