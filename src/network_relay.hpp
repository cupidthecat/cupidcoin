// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_io.hpp"

namespace cupid::transport {
/** One nonblocking v2 HELLO/TX/ACK exchange. Owns its encoded transaction and
 * shares the same fixed slot entitlement as a sync session. Never touches Node.
 * The caller supplies network and genesis from its selected Node; transaction
 * bytes must not choose the connection's network.
 */
class RelaySession {
public:
    RelaySession(const PeerEndpoint& endpoint, const Transaction& tx, const Hash& id,
                 std::uint32_t network, const Hash& genesis, const ServeLimits& limits);
    int fd() const noexcept;
    short events() const noexcept;
    Clock::time_point deadline() const noexcept;
    void maintain();
    void service(short events);
    void cancel() noexcept;
    bool finished() const noexcept { return finished_; }
    bool acknowledged() const noexcept { return acknowledged_; }
    bool cancelled() const noexcept { return cancelled_; }
    const Hash& id() const noexcept { return id_; }
private:
    enum class Phase { connecting, send_hello, hello, send_tx, ack };
    void connected();
    void finish(bool acknowledged = false) noexcept;
    PeerEndpoint endpoint_;
    Hash id_;
    Hash genesis_;
    ServeLimits limits_;
    std::uint32_t network_;
    BufferBudget memory_{OUTBOUND_SLOT_BYTES};
    Payload encoded_{memory_};
    Socket connecting_;
    std::unique_ptr<FrameIO> io_;
    Clock::time_point connect_deadline_;
    Phase phase_ = Phase::connecting;
    bool finished_ = false;
    bool acknowledged_ = false;
    bool cancelled_ = false;
};
} // namespace cupid::transport
