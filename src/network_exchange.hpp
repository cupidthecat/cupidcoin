// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_sync.hpp"

namespace cupid::transport {
/** One nonblocking exchange after the v2 greeting, using a fixed outbound slot.
 * Block announcements read their bodies only after the receiver asks for them.
 */
class PeerExchange {
public:
    PeerExchange(const PeerEndpoint& endpoint, const Transaction& tx, const Hash& id,
                 std::uint32_t network, const Hash& genesis, const ServeLimits& limits);
    PeerExchange(const PeerEndpoint& endpoint, std::uint16_t discovery_port,
                 std::uint32_t network, const Hash& genesis, const ServeLimits& limits);
    PeerExchange(const PeerEndpoint& endpoint, Node& node, const Hash& block,
                 const ServeLimits& limits);
    PeerExchange(const PeerEndpoint& endpoint, OmittedBodyIdentity body, std::uint32_t network,
                 const Hash& genesis, const ServeLimits& limits, const SyncLimits& sync,
                 BlockDownloads& downloads, bool reuse);
    int fd() const noexcept;
    short events() const noexcept;
    Clock::time_point deadline() const noexcept;
    void maintain();
    void service(short events);
    void cancel() noexcept;
    bool finished() const noexcept { return finished_; }
    bool acknowledged() const noexcept { return succeeded_; }
    bool cancelled() const noexcept { return cancelled_; }
    const std::optional<Hash>& id() const noexcept { return id_; }
    const std::optional<Hash>& offered_block() const noexcept { return offered_block_; }
    const OmittedBodyIdentity* historical_request() const noexcept {
        return recovery_ ? &recovery_->body : nullptr;
    }
    std::span<const Byte> recovered_body() const noexcept;
    bool can_continue_history() const noexcept;
    bool continue_history(OmittedBodyIdentity body);
    bool history_probe_failed() const noexcept;
    bool history_budget_exhausted() const noexcept { return recovery_ && recovery_->budget_exhausted; }
    std::span<const PeerEndpoint> advertised_peers() const noexcept { return peers_; }
private:
    PeerExchange(const PeerEndpoint& endpoint, std::uint32_t network, const Hash& genesis,
                 const ServeLimits& limits);
    enum class Phase { connecting, send_hello, hello, send_request, reply, send_body, body_ack };
    void connect();
    void connected();
    void read_reply(std::size_t& bytes, std::size_t& attempts);
    void finish(bool succeeded = false) noexcept;
    struct Recovery {
        Recovery(OmittedBodyIdentity identity, const SyncLimits& limits, BlockDownloads& downloads, bool reuse)
            : body(identity), budget(limits), download(&downloads), reuse(reuse) {}
        OmittedBodyIdentity body;
        SyncBudget budget;
        BlockDownloadLease download;
        bool reuse;
        bool valid_reply = false;
        bool budget_exhausted = false;
        std::size_t requested = 0;
    };
    PeerEndpoint endpoint_;
    std::optional<Hash> id_;
    std::optional<Hash> offered_block_;
    std::optional<Recovery> recovery_;
    Node* block_source_ = nullptr;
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
