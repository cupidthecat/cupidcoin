// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_downloads.hpp"
#include "network_io.hpp"
#include <utility>

namespace cupid::transport {
using AdvertisePeers = std::function<Bytes()>;

/** Shared responder for both finite serve calls and the continuous runtime. */
class InboundSession {
public:
    InboundSession(Node& node, Socket socket, PeerEndpoint endpoint, BufferBudget& budget,
                   ServeLimits limits, BlockDownloads& downloads, StopSignal* stop = nullptr,
                   const AdvertisePeers* advertise = nullptr);
    int fd() const noexcept { return io_.fd(); }
    const PeerEndpoint& remote() const noexcept { return io_.endpoint(); }
    short events() const noexcept;
    Clock::time_point deadline() const noexcept { return io_.deadline(); }
    bool stopped() const noexcept { return stopped_; }
    std::exception_ptr node_failure() const noexcept { return node_failure_; }
    std::vector<Hash> take_missing_bodies() noexcept { return std::exchange(missing_bodies_, {}); }
    std::optional<BranchRecoveryRequest> take_missing_branch() noexcept {
        return std::exchange(missing_branch_, std::nullopt);
    }
    void stop() noexcept { stopped_ = true; download_.release(); io_.clear(); }
    void service(short events);
private:
    enum class Phase { hello, request, blocks, offered_body, history, closing };
    void receive(std::size_t& bytes_left, std::size_t& attempts_left);
    void send(std::size_t& bytes_left, std::size_t& attempts_left);
    void offer_page();
    void check_offer();
    void accept_offered_body();
    void dispatch();
    void reject();
    Node& node_;
    ServeLimits limits_;
    StopSignal* stop_;
    const AdvertisePeers* advertise_;
    std::uint32_t network_;
    Hash genesis_;
    FrameIO io_;
    BlockDownloadLease download_;
    Hash requested_{};
    std::size_t history_requests_ = 0;
    Phase phase_ = Phase::hello;
    std::array<Hash, wire::PAGE_HEADERS> offered_{};
    std::array<bool, wire::PAGE_HEADERS> available_{};
    std::exception_ptr node_failure_;
    std::vector<Hash> missing_bodies_;
    std::optional<BranchRecoveryRequest> missing_branch_;
    bool node_call_ = false;
    bool stopped_ = false;
};

/** All Node calls and callbacks stay on this synchronous owner. */
void run_runtime(Node& node, RunOptions options, StopSignal* stop, RunCallbacks callbacks,
                 std::size_t max_connections = 0);
} // namespace cupid::transport
