// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include "network_endpoint.hpp"
#include "network_wire.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>

namespace cupid {
namespace {
using namespace wire;
using Clock = std::chrono::steady_clock;
constexpr std::size_t MAX_PEERS = 1024;
constexpr std::size_t IO_ATTEMPTS_PER_ROUND = 16;
constexpr std::size_t PEER_HEADER_BYTES = 2 * FRAME_HEADER_BYTES;

struct NoBufferCredit {};
struct Disconnected {};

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

bool retryable_accept_error(int error) {
    // Linux can report a pending connection's network failure through accept4.
    // Each retry still consumes one attempt from the bounded accept round.
    return error == EINTR || error == ECONNABORTED || error == ENETDOWN || error == EPROTO ||
           error == ENOPROTOOPT || error == EHOSTDOWN || error == ENONET ||
           error == EHOSTUNREACH || error == EOPNOTSUPP || error == ENETUNREACH;
}

Clock::duration checked_duration(std::chrono::milliseconds duration) {
    if (duration <= std::chrono::milliseconds::zero() ||
        duration > std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max()))
        throw Error("serve duration is outside the supported range");
    return std::chrono::duration_cast<Clock::duration>(duration);
}

Clock::time_point deadline_after(Clock::time_point now, Clock::duration duration) {
    if (now > Clock::time_point::max() - duration)
        throw Error("serve deadline is outside the supported range");
    return now + duration;
}

void validate_limits(const ServeLimits& limits) {
    if (limits.max_peers == 0 || limits.max_peers > MAX_PEERS ||
        limits.max_accepts_per_round == 0 || limits.max_accepts_per_round > MAX_PEERS)
        throw Error("serve peer and accept limits must be in 1..1024");
    if (limits.max_buffer_bytes < PEER_HEADER_BYTES)
        throw Error("serve buffer limit cannot hold one peer's frame headers");
    if (limits.max_io_bytes_per_peer == 0 ||
        limits.max_io_bytes_per_peer > MAX_BLOCK_BYTES + FRAME_HEADER_BYTES)
        throw Error("serve I/O quantum is outside the supported range");
    (void)checked_duration(limits.idle_timeout);
    (void)deadline_after(Clock::now(), checked_duration(limits.max_lifetime));
}

/** Reservation arithmetic never depends on vector growth or actual socket progress. */
class BufferBudget {
public:
    explicit BufferBudget(std::size_t limit) : limit_(limit) {}
    bool available(std::size_t bytes) const { return bytes <= limit_ - used_; }
    bool acquire(std::size_t bytes) {
        if (!available(bytes)) return false;
        used_ += bytes;
        return true;
    }
    void release(std::size_t bytes) noexcept {
        assert(bytes <= used_);
        used_ -= bytes;
    }
private:
    std::size_t limit_;
    std::size_t used_ = 0;
};

class Reservation {
public:
    explicit Reservation(BufferBudget& budget) : budget_(budget) {}
    ~Reservation() { clear(); }
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    bool ensure(std::size_t bytes) {
        if (bytes <= bytes_) return true;
        if (!budget_.acquire(bytes - bytes_)) return false;
        bytes_ = bytes;
        return true;
    }
    void reduce(std::size_t bytes) noexcept {
        assert(bytes <= bytes_);
        budget_.release(bytes_ - bytes);
        bytes_ = bytes;
    }
    void clear() noexcept { reduce(0); }
    std::size_t size() const { return bytes_; }
private:
    BufferBudget& budget_;
    std::size_t bytes_ = 0;
};

/** Retained payload arrays have exactly the requested allocation size. Encoding
 * vectors remain dispatch-local, so spare vector capacity cannot escape its turn.
 */
class Payload {
public:
    explicit Payload(BufferBudget& budget) : credit_(budget) {}
    void reserve(std::size_t bytes) {
        if (!credit_.ensure(bytes)) throw NoBufferCredit{};
    }
    void allocate(std::size_t bytes) {
        assert(!data_ && size_ == 0 && bytes <= credit_.size());
        if (bytes != 0) data_.reset(new Byte[bytes]);
        size_ = bytes;
        credit_.reduce(bytes);
    }
    void assign(std::span<const Byte> bytes) {
        allocate(bytes.size());
        if (!bytes.empty()) std::copy(bytes.begin(), bytes.end(), data_.get());
    }
    void clear() noexcept {
        data_.reset();
        size_ = 0;
        credit_.clear();
    }
    std::span<Byte> bytes() { return {data_.get(), size_}; }
    std::span<const Byte> bytes() const { return {data_.get(), size_}; }
    std::size_t size() const { return size_; }
private:
    Reservation credit_;
    std::unique_ptr<Byte[]> data_;
    std::size_t size_ = 0;
};

enum class Phase { hello, request, blocks, closing };

struct Peer {
    Peer(Socket connection, BufferBudget& budget, Clock::time_point expires,
         Clock::time_point idle)
        : socket(std::move(connection)), headers(budget), incoming(budget), outgoing(budget),
          lifetime(expires), idle_deadline(idle) {
        if (!headers.ensure(PEER_HEADER_BYTES)) throw NoBufferCredit{};
    }
    void charge(std::size_t bytes) {
        if (bytes > MAX_STREAM_BYTES - stream_bytes) throw Error("peer stream byte limit exceeded");
        stream_bytes += bytes;
    }
    void reset_input() noexcept {
        incoming.clear();
        incoming_header_size = 0;
        incoming_size = 0;
        message.reset();
        header_charged = false;
    }
    void reset_output() noexcept {
        outgoing.clear();
        outgoing_offset = 0;
        has_output = false;
    }
    void stop() noexcept {
        dead = true;
        reset_input();
        reset_output();
        // Keep the descriptor and header credit until the current poll result
        // has been consumed for every peer. Cleanup then permits descriptor reuse.
    }
    bool complete() const { return message && incoming_size == message->payload_size; }
    Clock::time_point deadline() const { return std::min(lifetime, idle_deadline); }
    Socket socket;
    Reservation headers;
    Payload incoming;
    Payload outgoing;
    EncodedHeader incoming_header{};
    EncodedHeader outgoing_header{};
    std::size_t incoming_header_size = 0;
    std::size_t incoming_size = 0;
    std::optional<MessageHeader> message;
    bool header_charged = false;
    std::size_t outgoing_offset = 0;
    bool has_output = false;
    std::size_t stream_bytes = 0;
    Phase phase = Phase::hello;
    std::array<Hash, PAGE_HEADERS> offered{};
    std::array<bool, PAGE_HEADERS> available{};
    Clock::time_point lifetime;
    Clock::time_point idle_deadline;
    bool dead = false;
};

class Server {
public:
    Server(Node& node, const PeerEndpoint& endpoint, ServeLimits limits, std::size_t max_connections)
        : node_(node), endpoint_(endpoint), limits_(limits), max_connections_(max_connections),
          family_(transport::socket_family(endpoint)), loopback_only_(endpoint.is_loopback()),
          budget_(limits.max_buffer_bytes), idle_(checked_duration(limits.idle_timeout)),
          lifetime_(checked_duration(limits.max_lifetime)),
          network_(node.chain().params().network), genesis_(node.chain().genesis_id()) {
        peers_.reserve(limits.max_peers);
        events_.reserve(limits.max_peers + 1);
    }

    void run(int listener) {
        for (;;) {
            expire();
            cleanup();
            if (accept_limit_reached() && peers_.empty()) return;
            const bool watch_listener = can_accept();
            events_.clear();
            if (watch_listener) events_.push_back({listener, POLLIN, 0});
            for (const auto& peer : peers_)
                events_.push_back({peer->socket.get(), static_cast<short>(peer->has_output ? POLLOUT : POLLIN), 0});
            const int ready = ::poll(events_.data(), static_cast<nfds_t>(events_.size()), timeout());
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) transport::endpoint_error("poll inbound peers at", endpoint_, errno);

            const std::size_t offset = watch_listener ? 1 : 0;
            const auto count = peers_.size();
            for (std::size_t turn = 0; turn < count; ++turn) {
                const auto index = (first_peer_ + turn) % count;
                auto& peer = *peers_[index];
                if (Clock::now() >= peer.deadline()) peer.stop();
                else if (events_[offset + index].revents != 0)
                    service(peer, events_[offset + index].revents);
            }
            if (count != 0) first_peer_ = (first_peer_ + 1) % count;

            // No entry in events_ is used after this point. Close old descriptors
            // before accepting replacements; never match readiness by a reused fd.
            const auto listener_events = watch_listener ? events_.front().revents : 0;
            cleanup();
            if ((listener_events & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                throw Error("inbound listener failed: " + endpoint_.to_string());
            if ((listener_events & POLLIN) != 0) accept_ready(listener);
        }
    }

private:
    bool accept_limit_reached() const {
        return max_connections_ != 0 && accepted_ == max_connections_;
    }
    bool can_accept() const {
        return !accept_limit_reached() && peers_.size() < limits_.max_peers &&
               budget_.available(PEER_HEADER_BYTES);
    }
    Clock::time_point idle_deadline(Clock::time_point now, Clock::time_point expires) const {
        if (now >= expires || idle_ >= expires - now) return expires;
        return now + idle_;
    }
    void progress(Peer& peer) const {
        peer.idle_deadline = idle_deadline(Clock::now(), peer.lifetime);
    }
    void expire() {
        const auto now = Clock::now();
        for (auto& peer : peers_)
            if (now >= peer->deadline()) peer->stop();
    }
    void cleanup() {
        std::erase_if(peers_, [](const auto& peer) { return peer->dead; });
        if (peers_.empty()) first_peer_ = 0;
        else first_peer_ %= peers_.size();
    }
    int timeout() const {
        if (peers_.empty()) return -1;
        auto nearest = peers_.front()->deadline();
        for (const auto& peer : peers_) nearest = std::min(nearest, peer->deadline());
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(nearest - Clock::now()).count();
        if (left <= 0) return 0;
        return static_cast<int>(std::min<std::int64_t>(left, 5000));
    }
    void accept_ready(int listener) {
        for (std::size_t attempt = 0; attempt < limits_.max_accepts_per_round && can_accept(); ++attempt) {
            sockaddr_storage address{};
            socklen_t length = sizeof(address);
            const int fd = ::accept4(listener, reinterpret_cast<sockaddr*>(&address), &length,
                                     SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (fd < 0 && retryable_accept_error(errno)) continue;
            if (fd < 0) transport::endpoint_error("accept peer at", endpoint_, errno);
            Socket socket(fd);
            // Unlimited service needs no lifetime counter and cannot wrap one.
            if (max_connections_ != 0) ++accepted_;
            const auto remote = transport::accepted_endpoint(address, length);
            if (!remote || address.ss_family != family_ || transport::socket_family(*remote) != family_ ||
                remote->is_unspecified() || (loopback_only_ && !remote->is_loopback())) continue;
            const auto now = Clock::now();
            const auto expires = deadline_after(now, lifetime_);
            peers_.push_back(std::make_unique<Peer>(std::move(socket), budget_, expires,
                                                   idle_deadline(now, expires)));
        }
    }

    void admit_header(Peer& peer) {
        switch (peer.phase) {
        case Phase::hello: peer.message = decode_frame_header(peer.incoming_header, {HELLO}); break;
        case Phase::request: peer.message = decode_frame_header(peer.incoming_header, {GETHEADERS, TX}); break;
        case Phase::blocks: peer.message = decode_frame_header(peer.incoming_header, {GETBLOCK, DONE}); break;
        case Phase::closing: throw Error("request after completed peer session");
        }
        peer.charge(peer.message->payload_size);
        peer.incoming.reserve(peer.message->payload_size);
        peer.incoming.allocate(peer.message->payload_size);
    }

    void receive(Peer& peer, std::size_t& bytes_left, std::size_t& attempts_left) {
        if (!peer.header_charged) {
            peer.charge(FRAME_HEADER_BYTES);
            peer.header_charged = true;
        }
        while (bytes_left != 0 && attempts_left != 0 && !peer.complete()) {
            if (Clock::now() >= peer.deadline()) { peer.stop(); return; }
            auto target = peer.message ? peer.incoming.bytes().subspan(peer.incoming_size) :
                                         std::span<Byte>(peer.incoming_header).subspan(peer.incoming_header_size);
            target = target.first(std::min(target.size(), bytes_left));
            --attempts_left;
            const auto count = ::recv(peer.socket.get(), target.data(), target.size(), MSG_DONTWAIT);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (count < 0) throw Disconnected{};
            if (count == 0) throw Error("truncated peer frame");
            const auto consumed = static_cast<std::size_t>(count);
            bytes_left -= consumed;
            progress(peer);
            if (peer.message) peer.incoming_size += consumed;
            else {
                peer.incoming_header_size += consumed;
                if (peer.incoming_header_size == FRAME_HEADER_BYTES) admit_header(peer);
            }
        }
    }

    void send(Peer& peer, std::size_t& bytes_left, std::size_t& attempts_left) {
        while (peer.has_output && bytes_left != 0 && attempts_left != 0) {
            if (Clock::now() >= peer.deadline()) { peer.stop(); return; }
            const auto data = peer.outgoing_offset < FRAME_HEADER_BYTES ?
                std::span<const Byte>(peer.outgoing_header).subspan(peer.outgoing_offset) :
                std::span<const Byte>(peer.outgoing.bytes()).subspan(peer.outgoing_offset - FRAME_HEADER_BYTES);
            const auto length = std::min(data.size(), bytes_left);
            --attempts_left;
            const auto count = ::send(peer.socket.get(), data.data(), length, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            if (count <= 0) throw Disconnected{};
            const auto consumed = static_cast<std::size_t>(count);
            bytes_left -= consumed;
            peer.outgoing_offset += consumed;
            progress(peer);
            if (peer.outgoing_offset == FRAME_HEADER_BYTES + peer.outgoing.size()) {
                peer.reset_output();
                if (peer.phase == Phase::closing) peer.stop();
            }
        }
    }

    void reply(Peer& peer, Byte type, std::span<const Byte> payload) {
        if (!valid_message_size(type, payload.size())) throw Error("invalid wire message size");
        peer.outgoing.reserve(payload.size());
        peer.outgoing.assign(payload);
        peer.charge(FRAME_HEADER_BYTES + payload.size());
        peer.outgoing_header = encode_frame_header(network_, type, payload);
        peer.outgoing_offset = 0;
        peer.has_output = true;
    }

    void offer_page(Peer& peer) {
        const auto locator = decode_locator(peer.incoming.bytes());
        const auto& chain = node_.chain();
        const auto anchor = std::find_if(locator.begin(), locator.end(),
                                        [&](const Hash& id) { return chain.is_active(id); });
        if (anchor == locator.end()) throw Error("no common active-chain locator");
        const auto height = chain.header(*anchor).height;
        const auto available = chain.tip_header().height - height;
        const auto count = std::min<std::uint64_t>(available, PAGE_HEADERS);
        peer.outgoing.reserve(PAGE_PREFIX_BYTES + static_cast<std::size_t>(count) * BLOCK_HEADER_BYTES);
        Bytes payload;
        put_hash(payload, *anchor);
        payload.push_back(available > count ? 1 : 0);
        put32(payload, static_cast<std::uint32_t>(count));
        for (std::size_t i = 0; i < count; ++i) {
            const auto id = chain.active_id(height + i + 1);
            const auto header = encode_header(chain.header(id));
            payload.insert(payload.end(), header.begin(), header.end());
            peer.offered[i] = id;
            peer.available[i] = true;
        }
        reply(peer, HEADERS, payload);
        peer.phase = Phase::blocks;
    }

    void dispatch(Peer& peer) {
        check_frame_payload(network_, *peer.message, peer.incoming.bytes());
        const auto type = peer.message->type;
        if (peer.phase == Phase::hello) {
            const auto expected = greeting(network_, genesis_);
            check_greeting(type, peer.incoming.bytes(), expected);
            reply(peer, HELLO, expected);
            peer.phase = Phase::request;
        } else if (type == GETHEADERS) {
            offer_page(peer);
        } else if (type == TX) {
            // Admit the known response before decoding or mutating Node. The ACK
            // and its checksum are fully owned before submission can succeed.
            peer.outgoing.reserve(HASH_BYTES);
            const auto tx = decode_transaction(peer.incoming.bytes());
            const auto id = transaction_id(tx);
            reply(peer, ACK, id);
            if (node_.submit(tx) != id) throw Error("transaction acknowledgement identity changed");
            peer.phase = Phase::closing;
        } else if (type == DONE) {
            peer.stop();
        } else if (type == GETBLOCK) {
            const auto id = get_hash(peer.incoming.bytes());
            std::size_t index = 0;
            while (index < PAGE_HEADERS && (!peer.available[index] || peer.offered[index] != id)) ++index;
            if (index == PAGE_HEADERS) throw Error("block was not offered or was already requested");
            // The index has no body length. Admit its maximum before disk reads;
            // only the exact encoded payload array survives this dispatch.
            peer.outgoing.reserve(MAX_BLOCK_BYTES);
            const auto payload = encode_block(node_.block(id));
            reply(peer, BLOCK, payload);
            peer.available[index] = false;
        } else {
            throw Error("unsupported peer request");
        }
        peer.reset_input();
    }

    void reject(Peer& peer) {
        peer.reset_input();
        peer.reset_output();
        peer.phase = Phase::closing;
        try { reply(peer, FAILURE, {}); }
        catch (const Error&) { peer.stop(); }
    }

    void service(Peer& peer, short events) {
        if ((events & POLLNVAL) != 0) { peer.stop(); return; }
        std::size_t bytes_left = limits_.max_io_bytes_per_peer;
        std::size_t attempts_left = IO_ATTEMPTS_PER_ROUND;
        try {
            if (peer.has_output) send(peer, bytes_left, attempts_left);
            if (peer.dead || peer.has_output) return;
            // POLLHUP may accompany the last buffered bytes. recv determines
            // whether a complete request or an actual premature EOF was received.
            receive(peer, bytes_left, attempts_left);
            if (peer.dead) return;
            if (peer.complete()) {
                dispatch(peer);
                if (!peer.dead) send(peer, bytes_left, attempts_left);
            }
        } catch (const NoBufferCredit&) {
            peer.stop();
        } catch (const Disconnected&) {
            peer.stop();
        } catch (const Error&) {
            // A poisoned store stops the service. Other local/peer errors reject
            // this connection without assigning a misconduct score to its address.
            (void)node_.chain();
            reject(peer);
        }
    }

    Node& node_;
    const PeerEndpoint& endpoint_;
    ServeLimits limits_;
    std::size_t max_connections_;
    int family_;
    bool loopback_only_;
    std::size_t accepted_ = 0;
    BufferBudget budget_;
    Clock::duration idle_;
    Clock::duration lifetime_;
    std::uint32_t network_;
    Hash genesis_;
    std::vector<std::unique_ptr<Peer>> peers_;
    std::vector<pollfd> events_;
    std::size_t first_peer_ = 0;
};
} // namespace

void serve(Node& node, const PeerEndpoint& endpoint, std::size_t max_connections, ServeLimits limits) {
    validate_limits(limits);
    Server server(node, endpoint, limits, max_connections);
    Socket listener(::socket(transport::socket_family(endpoint), SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (listener.get() < 0) transport::endpoint_error("create listen socket for", endpoint, errno);
    const int enabled = 1;
    if (endpoint.family() == PeerEndpoint::Family::ipv6 &&
        ::setsockopt(listener.get(), IPPROTO_IPV6, IPV6_V6ONLY, &enabled, sizeof(enabled)) != 0)
        transport::endpoint_error("set IPv6-only listener for", endpoint, errno);
    if (::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) != 0)
        transport::endpoint_error("set address reuse for", endpoint, errno);
    const auto local = transport::native_endpoint(endpoint);
    if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&local.address), local.size) != 0)
        transport::endpoint_error("bind peer listener at", endpoint, errno);
    if (::listen(listener.get(), 16) != 0) transport::endpoint_error("listen for peers at", endpoint, errno);
    server.run(listener.get());
}

void serve(Node& node, std::uint16_t port, std::size_t max_connections, ServeLimits limits) {
    serve(node, PeerEndpoint::loopback(port), max_connections, limits);
}
} // namespace cupid
