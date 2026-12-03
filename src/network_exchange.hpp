// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_io.hpp"

namespace cupid::transport {
/** One nonblocking request after the v2 greeting, using a fixed outbound slot.
 * Transaction relay checks its ACK. Discovery returns only bounded decoded
 * candidates. The caller supplies network and genesis from its selected Node.
 */
class PeerExchange {
public:
    PeerExchange(const PeerEndpoint& endpoint, const Transaction& tx, const Hash& id,
                 std::uint32_t network, const Hash& genesis, const ServeLimits& limits);
    PeerExchange(const PeerEndpoint& endpoint, std::uint16_t discovery_port,
                 std::uint32_t network, const Hash& genesis, const ServeLimits& limits);
    int fd() const noexcept;
    short events() const noexcept;
    Clock::time_point deadline() const noexcept;
    void maintain();
    void service(short events);
    void cancel() noexcept;
    bool finished() const noexcept { return finished_; }
    bool acknowledged() const noexcept { return id_ && succeeded_; }
    bool cancelled() const noexcept { return cancelled_; }
    const std::optional<Hash>& id() const noexcept { return id_; }
    std::span<const PeerEndpoint> advertised_peers() const noexcept { return peers_; }
private:
    PeerExchange(const PeerEndpoint& endpoint, std::uint32_t network, const Hash& genesis,
                 const ServeLimits& limits);
    enum class Phase { connecting, send_hello, hello, send_request, reply };
    void connect();
    void connected();
    void finish(bool succeeded = false) noexcept;
    PeerEndpoint endpoint_;
    std::optional<Hash> id_;
    std::uint16_t discovery_port_ = 0;
    Hash genesis_;
    ServeLimits limits_;
    std::uint32_t network_;
    BufferBudget memory_{OUTBOUND_SLOT_BYTES};
    Payload encoded_{memory_};
    std::vector<PeerEndpoint> peers_;
    Socket connecting_;
    std::unique_ptr<FrameIO> io_;
    Clock::time_point connect_deadline_;
    Phase phase_ = Phase::connecting;
    bool finished_ = false;
    bool succeeded_ = false;
    bool cancelled_ = false;
};
} // namespace cupid::transport
