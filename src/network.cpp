// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <limits>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace cupid {
namespace {
constexpr std::array<Byte, 8> MAGIC{'C','P','R','P','2','P','0','1'};
constexpr std::uint32_t WIRE_VERSION = 2;
constexpr Byte HELLO = 1, GETHEADERS = 2, BLOCK = 3, DONE = 4, TX = 5, ACK = 6;
constexpr Byte HEADERS = 7, GETBLOCK = 8, FAILURE = 255;
constexpr std::size_t MAX_STREAM_BYTES = 134'217'728;
constexpr std::size_t MAX_LOCATORS = 80;
// Even a full page of maximum-size block bodies fits in the stream budget.
constexpr std::size_t PAGE_HEADERS = 16;
constexpr std::size_t HASH_BYTES = Hash{}.size();
constexpr std::size_t PAGE_PREFIX_BYTES = HASH_BYTES + 1 + 4;
constexpr std::size_t FRAME_HEADER_BYTES = 29;
using Clock = std::chrono::steady_clock;

struct LimitReached {
    SyncStop reason;
};

class SyncBudget {
public:
    explicit SyncBudget(SyncLimits limits) : limits_(limits) {
        if (limits.max_duration < std::chrono::milliseconds::zero() ||
            limits.max_duration > std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max()))
            throw Error("sync duration is outside the supported range");
        const auto duration = std::chrono::duration_cast<Clock::duration>(limits.max_duration);
        const auto started = Clock::now();
        if (started > Clock::time_point::max() - duration)
            throw Error("sync deadline is outside the supported range");
        deadline_ = started + duration;
    }

    void check_time() const {
        if (Clock::now() >= deadline_) throw LimitReached{SyncStop::time_limit};
    }
    void begin_page() const {
        check_time();
        if (blocks_ == limits_.max_blocks) throw LimitReached{SyncStop::block_limit};
        if (bytes_ == limits_.max_bytes) throw LimitReached{SyncStop::byte_limit};
    }
    void begin_block() {
        check_time();
        if (blocks_ == limits_.max_blocks) throw LimitReached{SyncStop::block_limit};
        ++blocks_;
    }
    void charge(std::size_t bytes) {
        check_time();
        if (bytes > limits_.max_bytes - bytes_) throw LimitReached{SyncStop::byte_limit};
        bytes_ += bytes;
    }
    std::size_t charged_bytes() const { return bytes_; }
    Clock::time_point deadline() const { return deadline_; }
private:
    SyncLimits limits_;
    std::size_t blocks_ = 0;
    std::size_t bytes_ = 0;
    Clock::time_point deadline_;
};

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

sockaddr_in endpoint(std::uint16_t port) {
    sockaddr_in result{};
    result.sin_family = AF_INET;
    result.sin_port = htons(port);
    result.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return result;
}

Socket connect_local(std::uint16_t port, const SyncBudget* budget = nullptr) {
    if (port == 0) throw Error("peer port must be nonzero");
    const auto target = endpoint(port);
    const auto local_deadline = Clock::now() + std::chrono::seconds(5);
    const auto deadline = budget ? std::min(local_deadline, budget->deadline()) : local_deadline;
    do {
        if (budget) budget->check_time();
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
                    if (budget) budget->check_time();
                    const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
                    if (left <= 0) {
                        if (budget) budget->check_time();
                        throw Error("peer connection timed out");
                    }
                    pollfd event{socket.get(), POLLOUT, 0};
                    const int ready = ::poll(&event, 1, static_cast<int>(std::min<std::int64_t>(left, 5000)));
                    if (ready < 0 && errno == EINTR) continue;
                    if (ready < 0) socket_error("poll peer connection");
                    if (ready == 0) continue;
                    socklen_t size = sizeof(failure);
                    if (::getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, &failure, &size) != 0)
                        socket_error("check peer connection");
                    break;
                }
            }
        }
        if (failure == 0) {
            if (budget) budget->check_time();
            if (::fcntl(socket.get(), F_SETFL, flags) != 0) socket_error("restore blocking socket");
            return socket;
        }
        // A short-lived local server can be starting concurrently with its client.
        if (failure != ECONNREFUSED) { errno = failure; socket_error("connect peer"); }
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + std::chrono::milliseconds(10)));
    } while (Clock::now() < deadline);
    if (budget) budget->check_time();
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

void put_hash(Bytes& bytes, const Hash& hash) {
    bytes.insert(bytes.end(), hash.begin(), hash.end());
}

Hash get_hash(std::span<const Byte> bytes) {
    if (bytes.size() != HASH_BYTES) throw Error("invalid wire hash length");
    Hash hash{};
    std::copy(bytes.begin(), bytes.end(), hash.begin());
    return hash;
}

bool valid_message_size(Byte type, std::size_t size) {
    switch (type) {
    case HELLO: return size == 8 + HASH_BYTES;
    case GETHEADERS:
        return size >= 4 + HASH_BYTES && size <= 4 + MAX_LOCATORS * HASH_BYTES &&
               (size - 4) % HASH_BYTES == 0;
    case HEADERS:
        return size >= PAGE_PREFIX_BYTES &&
               size <= PAGE_PREFIX_BYTES + PAGE_HEADERS * BLOCK_HEADER_BYTES &&
               (size - PAGE_PREFIX_BYTES) % BLOCK_HEADER_BYTES == 0;
    case GETBLOCK:
    case ACK: return size == HASH_BYTES;
    case BLOCK: return size >= BLOCK_HEADER_BYTES + 4 && size <= MAX_BLOCK_BYTES;
    case TX: return size >= 41 && size <= MAX_TX_BYTES;
    case DONE:
    case FAILURE: return size == 0;
    default: return false;
    }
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
    Channel(int fd, std::uint32_t network, SyncBudget* sync = nullptr)
        : fd_(fd), network_(network), deadline_(Clock::now() + std::chrono::seconds(60)), sync_(sync) {}

    void send(Byte type, std::span<const Byte> payload) {
        if (!valid_message_size(type, payload.size())) throw Error("invalid wire message size");
        budget(FRAME_HEADER_BYTES + payload.size());
        const auto digest = checksum(network_, type, payload);
        Bytes header(MAGIC.begin(), MAGIC.end());
        header.push_back(type);
        put32(header, static_cast<std::uint32_t>(payload.size()));
        header.insert(header.end(), digest.begin(), digest.begin() + 16);
        send_bytes(header);
        send_bytes(payload);
    }

    Frame receive(std::initializer_list<Byte> allowed) {
        budget(FRAME_HEADER_BYTES);
        std::array<Byte, FRAME_HEADER_BYTES> header{};
        receive_bytes(header);
        if (!std::equal(MAGIC.begin(), MAGIC.end(), header.begin())) throw Error("wrong wire magic");
        Frame frame;
        frame.type = header[8];
        const auto size = get32(std::span<const Byte>(header).subspan(9, 4));
        if (!valid_message_size(frame.type, size)) throw Error("invalid wire message type or size");
        if (frame.type != FAILURE && std::find(allowed.begin(), allowed.end(), frame.type) == allowed.end())
            throw Error("unexpected wire message");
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
        if (sync_) sync_->charge(bytes);
        bytes_ += bytes;
    }
    void check_deadline() const {
        if (sync_) sync_->check_time();
        if (Clock::now() >= deadline_) throw Error("peer connection lifetime exceeded");
    }
    void wait_ready(short events, Clock::time_point idle_deadline) const {
        auto deadline = std::min(deadline_, idle_deadline);
        if (sync_) deadline = std::min(deadline, sync_->deadline());
        for (;;) {
            check_deadline();
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
            if (left <= 0) {
                check_deadline();
                throw Error("peer transfer timed out");
            }
            pollfd event{fd_, events, 0};
            const auto ready = ::poll(&event, 1, static_cast<int>(std::min<std::int64_t>(left, 5000)));
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) socket_error("poll peer data");
            if (ready == 0) continue;
            check_deadline();
            return;
        }
    }
    void send_bytes(std::span<const Byte> bytes) {
        auto idle_deadline = Clock::now() + std::chrono::seconds(5);
        while (!bytes.empty()) {
            wait_ready(POLLOUT, idle_deadline);
            const auto count = ::send(fd_, bytes.data(), bytes.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
            if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (count < 0) socket_error("send peer data");
            if (count == 0) throw Error("peer closed while sending");
            bytes = bytes.subspan(static_cast<std::size_t>(count));
            idle_deadline = Clock::now() + std::chrono::seconds(5);
        }
    }
    void receive_bytes(std::span<Byte> bytes) {
        auto idle_deadline = Clock::now() + std::chrono::seconds(5);
        while (!bytes.empty()) {
            wait_ready(POLLIN, idle_deadline);
            const auto count = ::recv(fd_, bytes.data(), bytes.size(), MSG_DONTWAIT);
            if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (count < 0) socket_error("receive peer data");
            if (count == 0) throw Error("truncated peer frame");
            bytes = bytes.subspan(static_cast<std::size_t>(count));
            idle_deadline = Clock::now() + std::chrono::seconds(5);
        }
    }
    int fd_;
    std::uint32_t network_;
    std::size_t bytes_ = 0;
    Clock::time_point deadline_;
    SyncBudget* sync_;
};

Bytes greeting(std::uint32_t network, const Hash& genesis) {
    Bytes payload;
    put32(payload, WIRE_VERSION);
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
    check_greeting(channel.receive({HELLO}), hello);
}

Bytes node_greeting(const Node& node) {
    return greeting(node.chain().params().network, node.chain().genesis_id());
}

std::vector<Hash> make_locator(const Chain& chain) {
    std::vector<Hash> result;
    auto add = [&](const Hash& id) {
        if (std::find(result.begin(), result.end(), id) == result.end()) result.push_back(id);
    };
    add(chain.tip());
    // A previous interrupted sync may have left a fully validated side branch.
    // Offer its most recently accepted block before older active-chain ancestors.
    if (!chain.arrival_order().empty()) add(chain.arrival_order().back());
    auto height = chain.tip_header().height;
    std::uint64_t step = 1;
    while (height != 0) {
        height -= std::min(height, step);
        add(chain.active_id(height));
        if (result.size() >= 10 && step <= std::numeric_limits<std::uint64_t>::max() / 2)
            step *= 2;
    }
    if (result.size() > MAX_LOCATORS) throw Error("block locator exceeds limit");
    return result;
}

Bytes encode_locator(const std::vector<Hash>& locator) {
    if (locator.empty() || locator.size() > MAX_LOCATORS) throw Error("invalid block locator count");
    Bytes payload;
    put32(payload, static_cast<std::uint32_t>(locator.size()));
    for (const auto& id : locator) put_hash(payload, id);
    return payload;
}

std::vector<Hash> decode_locator(std::span<const Byte> payload) {
    if (!valid_message_size(GETHEADERS, payload.size())) throw Error("invalid block locator length");
    const auto count = get32(payload);
    payload = payload.subspan(4);
    if (count != payload.size() / HASH_BYTES) throw Error("invalid block locator count");
    std::vector<Hash> result;
    for (std::uint32_t i = 0; i < count; ++i) {
        const auto id = get_hash(payload.first(HASH_BYTES));
        if (std::find(result.begin(), result.end(), id) != result.end())
            throw Error("duplicate block locator");
        result.push_back(id);
        payload = payload.subspan(HASH_BYTES);
    }
    return result;
}

struct HeaderPage {
    Hash anchor{};
    bool more = false;
    std::vector<BlockHeader> headers;
};

HeaderPage decode_page(std::span<const Byte> payload) {
    if (!valid_message_size(HEADERS, payload.size())) throw Error("invalid header page length");
    HeaderPage page;
    page.anchor = get_hash(payload.first(HASH_BYTES));
    const Byte flag = payload[HASH_BYTES];
    if (flag > 1) throw Error("invalid header page continuation flag");
    page.more = flag == 1;
    const auto count = get32(payload.subspan(HASH_BYTES + 1));
    payload = payload.subspan(PAGE_PREFIX_BYTES);
    if (count != payload.size() / BLOCK_HEADER_BYTES || (page.more && count != PAGE_HEADERS))
        throw Error("invalid header page count");
    for (std::uint32_t i = 0; i < count; ++i) {
        page.headers.push_back(decode_header(payload.first(BLOCK_HEADER_BYTES)));
        payload = payload.subspan(BLOCK_HEADER_BYTES);
    }
    return page;
}

// Header admission is deliberately separate from the full block checks in Node.
// Only after every header in a page passes do we request any block body.
void check_page(const Chain& chain, const HeaderPage& page, const std::vector<Hash>& locator) {
    if (std::find(locator.begin(), locator.end(), page.anchor) == locator.end() ||
        !chain.contains(page.anchor))
        throw Error("header page anchor was not offered");
    auto ancestry = chain.validation_ancestry(page.anchor);
    const auto& params = chain.params();
    if (!params.no_retarget && params.retarget_interval >= 2) {
        const auto distance = params.retarget_interval -
                              ancestry.back().height % params.retarget_interval;
        if (distance <= page.headers.size()) {
            // A retarget later in this page can need older headers than the
            // next-block window. Keep only its missing history from the anchor.
            const auto needed = params.retarget_interval - (distance - 1);
            if (needed > ancestry.size()) {
                std::reverse(ancestry.begin(), ancestry.end());
                while (ancestry.size() < needed && ancestry.back().height != 0)
                    ancestry.push_back(chain.header(ancestry.back().previous));
                std::reverse(ancestry.begin(), ancestry.end());
            }
        }
    }
    const auto now = unix_time();
    for (const auto& header : page.headers) {
        validate_header(header, ancestry, params, now);
        ancestry.push_back(header);
    }
}

void serve_page(const Node& node, Channel& channel, std::span<const Byte> payload) {
    const auto& chain = node.chain();
    const auto locator = decode_locator(payload);
    const auto anchor = std::find_if(locator.begin(), locator.end(),
                                    [&](const Hash& id) { return chain.is_active(id); });
    if (anchor == locator.end()) throw Error("no common active-chain locator");
    const auto height = chain.header(*anchor).height;
    const auto available = chain.tip_header().height - height;
    const auto count = std::min<std::uint64_t>(available, PAGE_HEADERS);
    Bytes response;
    put_hash(response, *anchor);
    response.push_back(available > count ? 1 : 0);
    put32(response, static_cast<std::uint32_t>(count));
    std::set<Hash> offered;
    for (std::uint64_t i = 1; i <= count; ++i) {
        const auto id = chain.active_id(height + i);
        const auto bytes = encode_header(chain.header(id));
        response.insert(response.end(), bytes.begin(), bytes.end());
        offered.insert(id);
    }
    channel.send(HEADERS, response);
    for (;;) {
        const auto request = channel.receive({GETBLOCK, DONE});
        if (request.type == DONE) return;
        const auto id = get_hash(request.payload);
        if (offered.erase(id) != 1) throw Error("block was not offered or was already requested");
        channel.send(BLOCK, encode_block(node.block(id)));
    }
}

void respond(Node& node, Channel& channel) {
    const auto hello = node_greeting(node);
    check_greeting(channel.receive({HELLO}), hello);
    channel.send(HELLO, hello);
    const auto request = channel.receive({GETHEADERS, TX});
    if (request.type == GETHEADERS) {
        serve_page(node, channel, request.payload);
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
        Channel channel(socket.get(), node.chain().params().network);
        try {
            respond(node, channel);
        } catch (const Error&) {
            // Rejection details stay local; an invalid request affects this connection.
            try { channel.send(FAILURE, {}); } catch (const Error&) {}
        }
    }
}

SyncResult sync_peer(Node& node, std::uint16_t port, SyncLimits limits) {
    if (port == 0) throw Error("peer port must be nonzero");
    SyncBudget budget(limits);
    SyncResult result;
    try {
        budget.begin_page();
        auto locator = make_locator(node.chain());
        for (;;) {
            auto socket = connect_local(port, &budget);
            Channel channel(socket.get(), node.chain().params().network, &budget);
            client_handshake(channel, node_greeting(node));
            channel.send(GETHEADERS, encode_locator(locator));
            const auto page = decode_page(channel.receive({HEADERS}).payload);
            budget.check_time();
            check_page(node.chain(), page, locator);
            budget.check_time();
            for (const auto& header : page.headers) {
                const auto id = block_id(header);
                if (node.chain().contains(id)) continue;
                budget.begin_block();
                channel.send(GETBLOCK, id);
                const auto block = decode_block(channel.receive({BLOCK}).payload);
                if (block_id(block.header) != id) throw Error("peer returned an unrequested block");
                budget.check_time();
                if (node.accept_block(block).added) ++result.new_blocks;
                budget.check_time();
            }
            channel.send(DONE, {});
            if (!page.more) break;
            budget.begin_page();
            // Continue from this page even if the peer's branch has not yet become
            // the best chain. If it changed meanwhile, a later sync finds a new fork.
            locator.clear();
            locator.push_back(block_id(page.headers.back()));
        }
    } catch (const LimitReached& reached) {
        result.stop = reached.reason;
    }
    result.charged_bytes = budget.charged_bytes();
    return result;
}

Hash relay_transaction(const Transaction& tx, std::uint16_t port) {
    auto socket = connect_local(port);
    Channel channel(socket.get(), tx.network);
    ConsensusParams params;
    params.network = tx.network;
    const auto hello = greeting(tx.network, block_id(genesis_block(params).header));
    client_handshake(channel, hello);
    channel.send(TX, encode_transaction(tx));
    const auto response = channel.receive({ACK});
    const auto expected = transaction_id(tx);
    if (response.type != ACK || !std::equal(response.payload.begin(), response.payload.end(), expected.begin(), expected.end()))
        throw Error("peer returned an invalid transaction acknowledgement");
    return expected;
}
} // namespace cupid
