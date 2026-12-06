// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "cupid/network.hpp"
#include "network_wire.hpp"
#include <cassert>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace cupid::transport {
using Clock = std::chrono::steady_clock;
inline constexpr std::size_t PEER_HEADER_BYTES = 2 * wire::FRAME_HEADER_BYTES;
inline constexpr std::size_t IO_ATTEMPTS_PER_ROUND = 16;
inline constexpr std::size_t OUTBOUND_SLOT_BYTES = PEER_HEADER_BYTES + MAX_BLOCK_BYTES +
    4 + wire::MAX_LOCATORS * wire::HASH_BYTES;

void set_tcp_nodelay(int fd) noexcept;

struct NoBufferCredit {};
class PeerClosed : public Error {
public:
    using Error::Error;
};

/** Only the owner consumes wake bytes; other threads and handlers only write. */
class StopSignal {
public:
    virtual ~StopSignal() = default;
    virtual bool requested() noexcept = 0;
    virtual int fd() const noexcept = 0;
};

class Socket {
public:
    explicit Socket(int fd = -1) noexcept : fd_(fd) {}
    ~Socket();
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket& operator=(Socket&& other) noexcept;
    int get() const noexcept { return fd_; }
    void reset() noexcept;
private:
    int fd_;
};

Clock::duration checked_duration(std::chrono::milliseconds duration, const char* operation);
Clock::time_point deadline_after(Clock::time_point now, Clock::duration duration,
                                 const char* operation);
int poll_timeout(Clock::time_point deadline);
void validate_service_limits(const ServeLimits& limits);
Socket listen_socket(const PeerEndpoint& endpoint);

/** A fixed-size ring of accept-attempt expiry times. The owner charges a slot
 * before calling accept, so transient failures cannot bypass the rate bound. */
class AcceptRate {
public:
    explicit AcceptRate(std::size_t limit) : expiries_(limit, Clock::time_point::min()) {
        assert(limit != 0);
    }
    Clock::time_point ready_at() const noexcept { return expiries_[next_]; }
    bool consume(Clock::time_point now) {
        if (now < ready_at()) return false;
        expiries_[next_] = deadline_after(now, std::chrono::seconds(1), "serve accept");
        next_ = (next_ + 1) % expiries_.size();
        return true;
    }
private:
    std::vector<Clock::time_point> expiries_;
    std::size_t next_ = 0;
};

struct AcceptedSocket {
    Socket socket;
    std::optional<PeerEndpoint> remote;
    bool would_block = false;
};
/** One accept attempt. An accepted but inadmissible socket still has an owned fd. */
AcceptedSocket accept_socket(int listener, const PeerEndpoint& endpoint);

class BufferBudget {
public:
    explicit BufferBudget(std::size_t limit) : limit_(limit) {}
    bool available(std::size_t bytes) const noexcept { return bytes <= limit_ - used_; }
    bool acquire(std::size_t bytes) noexcept {
        if (!available(bytes)) return false;
        used_ += bytes;
        return true;
    }
    void release(std::size_t bytes) noexcept { assert(bytes <= used_); used_ -= bytes; }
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
    bool ensure(std::size_t bytes) noexcept {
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
    std::size_t size() const noexcept { return bytes_; }
private:
    BufferBudget& budget_;
    std::size_t bytes_ = 0;
};

/** Exact-sized retained payloads; encoding vectors stay within one dispatch. */
class Payload {
public:
    explicit Payload(BufferBudget& budget) : credit_(budget) {}
    void reserve(std::size_t bytes) { if (!credit_.ensure(bytes)) throw NoBufferCredit{}; }
    void allocate(std::size_t bytes) {
        assert(!data_ && size_ == 0 && bytes <= credit_.size());
        if (bytes != 0) data_.reset(new Byte[bytes]);
        size_ = bytes;
        credit_.reduce(bytes);
    }
    void assign(std::span<const Byte> bytes);
    void clear() noexcept { data_.reset(); size_ = 0; credit_.clear(); }
    std::span<Byte> bytes() noexcept { return {data_.get(), size_}; }
    std::span<const Byte> bytes() const noexcept { return {data_.get(), size_}; }
    std::size_t size() const noexcept { return size_; }
private:
    Reservation credit_;
    std::unique_ptr<Byte[]> data_;
    std::size_t size_ = 0;
};

/** The optional operation allowance outlives every frame using it. */
class OperationBudget {
public:
    virtual ~OperationBudget() = default;
    virtual void check_time() const = 0;
    virtual void charge(std::size_t bytes) = 0;
    virtual Clock::time_point deadline() const noexcept = 0;
};

/** One connection's incremental framing. No method polls or calls Node. */
class FrameIO {
public:
    FrameIO(Socket socket, PeerEndpoint endpoint, BufferBudget& budget,
            std::uint32_t network, Clock::duration idle, Clock::duration lifetime,
            OperationBudget* operation = nullptr, bool transfer_idle = false);
    int fd() const noexcept { return socket_.get(); }
    const PeerEndpoint& endpoint() const noexcept { return endpoint_; }
    bool has_output() const noexcept { return has_output_; }
    bool complete() const noexcept { return message_ && incoming_size_ == message_->payload_size; }
    Clock::time_point deadline() const noexcept;
    void check_deadline() const;
    void start_receive();
    void receive(std::initializer_list<Byte> allowed, std::size_t& bytes_left,
                 std::size_t& attempts_left);
    void send(std::size_t& bytes_left, std::size_t& attempts_left);
    void queue(Byte type, std::span<const Byte> payload);
    void verify() const;
    void reset_input() noexcept;
    void reset_output() noexcept;
    void clear() noexcept { reset_input(); reset_output(); }
    Payload& incoming() noexcept { return incoming_; }
    const Payload& incoming() const noexcept { return incoming_; }
    Payload& outgoing() noexcept { return outgoing_; }
    Byte message_type() const { assert(message_); return message_->type; }
private:
    void charge(std::size_t bytes);
    void progress() noexcept;
    void begin_transfer() noexcept;
    [[noreturn]] void error(const char* message) const;
    Socket socket_;
    PeerEndpoint endpoint_;
    Reservation headers_;
    Payload incoming_;
    Payload outgoing_;
    std::uint32_t network_;
    Clock::duration idle_;
    Clock::time_point lifetime_;
    Clock::time_point idle_deadline_;
    OperationBudget* operation_;
    bool transfer_idle_;
    wire::EncodedHeader incoming_header_{};
    wire::EncodedHeader outgoing_header_{};
    std::size_t incoming_header_size_ = 0;
    std::size_t incoming_size_ = 0;
    std::optional<wire::MessageHeader> message_;
    bool header_charged_ = false;
    std::size_t outgoing_offset_ = 0;
    bool has_output_ = false;
    std::size_t stream_bytes_ = 0;
};
} // namespace cupid::transport
