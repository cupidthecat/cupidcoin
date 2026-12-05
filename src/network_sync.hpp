// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#pragma once
#include "network_downloads.hpp"
#include "network_io.hpp"
#include <array>

namespace cupid::transport {
struct LimitReached { SyncStop reason; };
Clock::time_point sync_deadline(const SyncLimits& limits);

class SyncBudget final : public OperationBudget {
public:
    explicit SyncBudget(SyncLimits limits) : limits_(limits), deadline_(sync_deadline(limits)) {}
    void check_time() const override;
    void begin_page() const;
    void begin_block();
    void charge(std::size_t bytes) override;
    Clock::time_point deadline() const noexcept override { return deadline_; }
    std::size_t charged_bytes() const noexcept { return bytes_; }
private:
    SyncLimits limits_;
    Clock::time_point deadline_;
    std::size_t blocks_ = 0;
    std::size_t bytes_ = 0;
};

struct HeaderPage {
    Hash anchor{};
    bool more = false;
    std::vector<BlockHeader> headers;
};

inline constexpr std::size_t STAGED_SYNC_BLOCKS = 8;
inline constexpr std::size_t STAGED_SYNC_BYTES = 256 * 1024;
inline constexpr auto STAGED_SYNC_DWELL = std::chrono::milliseconds(500);
static_assert(STAGED_SYNC_BLOCKS <= MAX_STAGED_FORK_BLOCKS);
static_assert(STAGED_SYNC_BYTES <= MAX_STAGED_FORK_BYTES);

/** One bounded pass. It never polls, sleeps, retains a SQL view or calls a callback.
 * Dial and maintain may replace descriptors, so the driver calls them only after
 * consuming its entire readiness snapshot. service retains completed sockets.
 */
class SyncSession {
public:
    SyncSession(Node& node, PeerEndpoint endpoint, SyncLimits limits, ServeLimits service,
                std::optional<Hash> cursor = {}, bool repeated = false, StopSignal* stop = nullptr,
                BlockDownloads* downloads = nullptr);
    void maintain();
    bool dial_ready() const noexcept;
    void dial();
    void service(short events);
    void poll_failure(int error);
    int fd() const noexcept;
    short events() const noexcept;
    Clock::time_point deadline() const noexcept;
    bool finished() const noexcept { return finished_; }
    const SyncResult& result() const noexcept { return result_; }
    std::exception_ptr failure() const noexcept { return failure_; }
    std::exception_ptr node_failure() const noexcept { return node_failure_; }
    const std::optional<Hash>& missing_body() const noexcept { return missing_body_; }
    const std::optional<BranchRecoveryRequest>& missing_branch() const noexcept { return missing_branch_; }
    const std::optional<Hash>& cursor() const noexcept { return cursor_; }
    /** The claimed tip of a completed, validated final page. */
    const std::optional<Hash>& peer_tip() const noexcept { return peer_tip_; }
    const PeerEndpoint& endpoint() const noexcept { return endpoint_; }
private:
    enum class Phase { waiting, connecting, send_hello, hello, send_locator, page,
                       body_wait, send_request, block, send_done, next_page };
    void initialize(std::optional<Hash> cursor);
    void new_connection();
    void connected();
    void connect_failure(int failure);
    void check_deadlines();
    void sent();
    void dispatch();
    void next_body();
    bool stage_body(const Block& block);
    void accept_single(const Block& block, const Hash& id);
    void flush_staged();
    void clear_staged() noexcept;
    void flush_due();
    void stop_at_limit(SyncStop reason);
    void finish(SyncStop reason) noexcept;
    void fail();
    Node& node_;
    PeerEndpoint endpoint_;
    ServeLimits service_;
    bool repeated_;
    StopSignal* stop_;
    SyncBudget budget_;
    BlockDownloadLease download_;
    bool stage_losing_;
    BufferBudget memory_;
    std::array<std::optional<Payload>, STAGED_SYNC_BLOCKS> staged_;
    std::array<Hash, STAGED_SYNC_BLOCKS> staged_ids_{};
    std::size_t staged_count_ = 0;
    std::size_t staged_bytes_ = 0;
    Work staged_work_{};
    Clock::time_point staged_deadline_ = Clock::time_point::max();
    Clock::duration idle_;
    Clock::duration lifetime_;
    std::uint32_t network_ = 0;
    Hash genesis_{};
    std::vector<Hash> locator_;
    HeaderPage page_;
    std::size_t body_index_ = 0;
    Hash requested_{};
    std::optional<Hash> cursor_;
    std::optional<Hash> peer_tip_;
    Socket connecting_;
    std::unique_ptr<FrameIO> io_;
    Clock::time_point connect_deadline_{};
    Clock::time_point next_dial_{};
    bool refused_ = false;
    bool retire_connecting_ = false;
    Phase phase_ = Phase::waiting;
    SyncResult result_;
    std::exception_ptr failure_;
    std::exception_ptr node_failure_;
    std::optional<Hash> missing_body_;
    std::optional<BranchRecoveryRequest> missing_branch_;
    bool node_call_ = false;
    bool finished_ = false;
};
} // namespace cupid::transport
