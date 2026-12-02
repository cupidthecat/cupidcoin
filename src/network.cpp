// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace cupid {
namespace {
constexpr std::array<Byte, 8> MAGIC{'C','P','R','P','2','P','0','1'};
constexpr Byte HELLO = 1, GETBLOCKS = 2, BLOCK = 3, DONE = 4, TX = 5, ACK = 6, FAILURE = 255;
constexpr std::size_t MAX_STREAM_BYTES = 134'217'728;
constexpr std::size_t MAX_SYNC_BLOCKS = 10'000;
constexpr std::size_t FRAME_HEADER_BYTES = 29;
using Clock = std::chrono::steady_clock;

[[noreturn]] void socket_error(const char* operation) {
    throw Error(std::string(operation) + ": " + std::strerror(errno));
}

class Socket {
public:
    explicit Socket(int fd = -1) : fd_(fd) {}
    ~Socket() { if (fd_ >= 0) ::close(fd_); }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    int get() const { return fd_; }
private:
    int fd_;
};

void timeout(int fd) {
    timeval limit{};
    limit.tv_sec = 5;
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit)) != 0 ||
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit)) != 0)
        socket_error("set socket timeout");
}

sockaddr_in endpoint(std::uint16_t port) {
    sockaddr_in result{};
    result.sin_family = AF_INET;
    result.sin_port = htons(port);
    result.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return result;
}

Socket connect_local(std::uint16_t port) {
    if (port == 0) throw Error("peer port must be nonzero");
    const auto target = endpoint(port);
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    do {
        Socket socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (socket.get() < 0) socket_error("create client socket");
        const auto flags = ::fcntl(socket.get(), F_GETFL, 0);
        if (flags < 0 || ::fcntl(socket.get(), F_SETFL, flags | O_NONBLOCK) != 0)
            socket_error("set nonblocking connect");
        int failure = 0;
        if (::connect(socket.get(), reinterpret_cast<const sockaddr*>(&target), sizeof(target)) != 0) {
            failure = errno;
            if (failure == EINPROGRESS) {
                for (;;) {
                    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
                    if (left <= 0) throw Error("peer connection timed out");
                    pollfd event{socket.get(), POLLOUT, 0};
                    const int ready = ::poll(&event, 1, static_cast<int>(std::min<std::int64_t>(left, 5000)));
                    if (ready < 0 && errno == EINTR) continue;
                    if (ready < 0) socket_error("poll peer connection");
                    if (ready == 0) throw Error("peer connection timed out");
                    socklen_t size = sizeof(failure);
                    if (::getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, &failure, &size) != 0)
                        socket_error("check peer connection");
                    break;
                }
            }
        }
        if (failure == 0) {
            if (::fcntl(socket.get(), F_SETFL, flags) != 0) socket_error("restore blocking socket");
            timeout(socket.get());
            return socket;
        }
        // A short-lived local server can be starting concurrently with its client.
        if (failure != ECONNREFUSED) { errno = failure; socket_error("connect peer"); }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (Clock::now() < deadline);
    throw Error("no CupidCoin peer is listening on the requested localhost port");
}

void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i)
        bytes.push_back(static_cast<Byte>(value >> (8U * i)));
}

std::uint32_t get32(std::span<const Byte> bytes) {
    if (bytes.size() < 4) throw Error("truncated wire integer");
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i)
        result |= static_cast<std::uint32_t>(bytes[i]) << (8U * i);
    return result;
}

Hash checksum(std::uint32_t network, Byte type, std::span<const Byte> payload) {
    Bytes data;
    data.reserve(5 + payload.size());
    put32(data, network);
    data.push_back(type);
    data.insert(data.end(), payload.begin(), payload.end());
    return tagged_hash("CupidCoin/wire/v1", data);
}

struct Frame {
    Byte type{};
    Bytes payload;
};

class Channel {
public:
    Channel(int fd, std::uint32_t network)
        : fd_(fd), network_(network), deadline_(Clock::now() + std::chrono::seconds(60)) {}

    void send(Byte type, std::span<const Byte> payload) {
        if (payload.size() > MAX_BLOCK_BYTES) throw Error("wire payload exceeds limit");
        budget(FRAME_HEADER_BYTES + payload.size());
        const auto digest = checksum(network_, type, payload);
        Bytes header(MAGIC.begin(), MAGIC.end());
        header.push_back(type);
        put32(header, static_cast<std::uint32_t>(payload.size()));
        header.insert(header.end(), digest.begin(), digest.begin() + 16);
        send_bytes(header);
        send_bytes(payload);
    }

    Frame receive() {
        budget(FRAME_HEADER_BYTES);
        std::array<Byte, FRAME_HEADER_BYTES> header{};
        receive_bytes(header);
        if (!std::equal(MAGIC.begin(), MAGIC.end(), header.begin())) throw Error("wrong wire magic");
        Frame frame;
        frame.type = header[8];
        const auto size = get32(std::span<const Byte>(header).subspan(9, 4));
        if (size > MAX_BLOCK_BYTES) throw Error("wire payload exceeds limit");
        budget(size);
        frame.payload.resize(size);
        receive_bytes(frame.payload);
        const auto digest = checksum(network_, frame.type, frame.payload);
        if (!std::equal(digest.begin(), digest.begin() + 16, header.begin() + 13))
            throw Error("wire checksum mismatch");
        if (frame.type == FAILURE) throw Error("peer rejected the request");
        return frame;
    }

private:
    void budget(std::size_t bytes) {
        if (bytes > MAX_STREAM_BYTES - bytes_) throw Error("peer stream byte limit exceeded");
        bytes_ += bytes;
    }
    void check_deadline() const {
        if (Clock::now() >= deadline_) throw Error("peer connection lifetime exceeded");
    }
    void send_bytes(std::span<const Byte> bytes) {
        while (!bytes.empty()) {
            check_deadline();
            const auto count = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) socket_error("send peer data");
            if (count == 0) throw Error("peer closed while sending");
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
    }
    void receive_bytes(std::span<Byte> bytes) {
        while (!bytes.empty()) {
            check_deadline();
            const auto count = ::recv(fd_, bytes.data(), bytes.size(), 0);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) socket_error("receive peer data");
            if (count == 0) throw Error("truncated peer frame");
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
    }
    int fd_;
    std::uint32_t network_;
    std::size_t bytes_ = 0;
    Clock::time_point deadline_;
};

Bytes greeting(std::uint32_t network, const Hash& genesis) {
    Bytes payload;
    put32(payload, 1);
    put32(payload, network);
    payload.insert(payload.end(), genesis.begin(), genesis.end());
    return payload;
}

void check_greeting(const Frame& frame, std::span<const Byte> expected) {
    if (frame.type != HELLO || !std::equal(frame.payload.begin(), frame.payload.end(), expected.begin(), expected.end()))
        throw Error("peer protocol version, network or genesis does not match");
}

void client_handshake(Channel& channel, std::span<const Byte> hello) {
    channel.send(HELLO, hello);
    check_greeting(channel.receive(), hello);
}

Bytes node_greeting(const Node& node) {
    return greeting(node.chain().params().network,
                    node.chain().path(node.chain().tip()).front());
}

void respond(Node& node, Channel& channel) {
    const auto hello = node_greeting(node);
    check_greeting(channel.receive(), hello);
    channel.send(HELLO, hello);
    const auto request = channel.receive();
    if (request.type == GETBLOCKS && request.payload.empty()) {
        const auto& order = node.chain().arrival_order();
        if (order.size() > MAX_SYNC_BLOCKS) throw Error("chain exceeds development sync block limit");
        for (const auto& id : order) channel.send(BLOCK, encode_block(node.chain().block(id)));
        channel.send(DONE, {});
    } else if (request.type == TX) {
        const auto id = node.submit(decode_transaction(request.payload));
        channel.send(ACK, id);
    } else {
        throw Error("unsupported peer request");
    }
}
} // namespace

void serve(Node& node, std::uint16_t port, std::size_t max_connections) {
    if (port == 0) throw Error("listen port must be nonzero");
    Socket listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (listener.get() < 0) socket_error("create listen socket");
    const int enabled = 1;
    if (::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0)
        socket_error("set address reuse");
    const auto local = endpoint(port);
    if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
        socket_error("bind localhost peer socket");
    if (::listen(listener.get(), 16) != 0) socket_error("listen for peers");
    std::size_t accepted = 0;
    while (max_connections == 0 || accepted < max_connections) {
        sockaddr_in peer{};
        socklen_t size = sizeof(peer);
        const int fd = ::accept4(listener.get(), reinterpret_cast<sockaddr*>(&peer), &size, SOCK_CLOEXEC);
        if (fd < 0 && errno == EINTR) continue;
        if (fd < 0) socket_error("accept peer");
        Socket socket(fd);
        ++accepted;
        if (peer.sin_family != AF_INET || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) continue;
        timeout(socket.get());
        Channel channel(socket.get(), node.chain().params().network);
        try {
            respond(node, channel);
        } catch (const Error&) {
            // Rejection details stay local; an invalid request affects this connection.
            try { channel.send(FAILURE, {}); } catch (const Error&) {}
        }
    }
}

std::size_t sync_peer(Node& node, std::uint16_t port) {
    auto socket = connect_local(port);
    Channel channel(socket.get(), node.chain().params().network);
    client_handshake(channel, node_greeting(node));
    channel.send(GETBLOCKS, {});
    std::size_t received = 0, accepted = 0;
    for (;;) {
        const auto frame = channel.receive();
        if (frame.type == DONE && frame.payload.empty()) return accepted;
        if (frame.type != BLOCK || received == MAX_SYNC_BLOCKS)
            throw Error("invalid or excessive block sync response");
        ++received;
        if (node.accept_block(decode_block(frame.payload)).added) ++accepted;
    }
}

Hash relay_transaction(const Transaction& tx, std::uint16_t port) {
    auto socket = connect_local(port);
    Channel channel(socket.get(), tx.network);
    ConsensusParams params;
    params.network = tx.network;
    const auto hello = greeting(tx.network, block_id(genesis_block(params).header));
    client_handshake(channel, hello);
    channel.send(TX, encode_transaction(tx));
    const auto response = channel.receive();
    const auto expected = transaction_id(tx);
    if (response.type != ACK || !std::equal(response.payload.begin(), response.payload.end(), expected.begin(), expected.end()))
        throw Error("peer returned an invalid transaction acknowledgement");
    return expected;
}
} // namespace cupid
