// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_runtime.hpp"
#include "network_sync.hpp"
#include "network_endpoint.hpp"
#include "local_rpc_runtime.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <unistd.h>

namespace cupid {
struct RunControl::Impl final : transport::StopSignal {
    Impl() {
        int descriptors[2];
        if (::pipe2(descriptors, O_CLOEXEC | O_NONBLOCK) != 0)
            throw Error(std::string("create runtime wake pipe: ") + std::strerror(errno));
        reader = transport::Socket(descriptors[0]);
        writer = transport::Socket(descriptors[1]);
    }
    bool requested() noexcept override {
        if (latched) return true;
        const int saved = errno;
        Byte byte = 0;
        ssize_t count;
        do { count = ::read(reader.get(), &byte, 1); } while (count < 0 && errno == EINTR);
        if (count >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) latched = true;
        errno = saved;
        return latched;
    }
    int fd() const noexcept override { return reader.get(); }
    transport::Socket reader;
    transport::Socket writer;
    bool latched = false; // Only the single run owner reads or writes this flag.
};
RunControl::RunControl() : impl_(std::make_unique<Impl>()) {}
RunControl::~RunControl() = default;
int RunControl::signal_write_fd() const noexcept { return impl_->writer.get(); }
void RunControl::request_stop() const noexcept {
    const int saved = errno;
    const Byte byte = 1;
    ssize_t count;
    do { count = ::write(impl_->writer.get(), &byte, 1); } while (count < 0 && errno == EINTR);
    errno = saved;
}

void validate_run_options(const RunOptions& options, bool allow_empty) {
    using namespace transport;
    validate_service_limits(options.service);
    if (!allow_empty && options.listen.empty() && options.connect.empty()) throw Error("run needs a listener or peer");
    if (options.listen.size() > 2) throw Error("run allows one listener per address family");
    if (options.listen.size() == 2 && options.listen[0].family() == options.listen[1].family())
        throw Error("run allows one listener per address family");
    if (options.connect.size() > 64) throw Error("run allows at most 64 configured peers");
    for (std::size_t i = 0; i < options.connect.size(); ++i) {
        options.connect[i].require_peer();
        if (std::find(options.connect.begin(), options.connect.begin() + static_cast<std::ptrdiff_t>(i),
                      options.connect[i]) != options.connect.begin() + static_cast<std::ptrdiff_t>(i))
            throw Error("run peer endpoints must be distinct");
    }
    if (options.max_outbound == 0 || options.max_outbound > 64)
        throw Error("run outbound limit must be in 1..64");
    if (options.sync.max_blocks == 0 || options.sync.max_bytes == 0 ||
        options.sync.max_duration <= std::chrono::milliseconds::zero())
        throw Error("run synchronization allowances must be positive");
    validate_sync_limits(options.sync);
    const auto now = Clock::now();
    for (auto interval : {options.refresh_interval, options.limit_interval,
                          options.retry_initial, options.retry_max})
        (void)deadline_after(now, checked_duration(interval, "run"), "run");
    if (options.retry_initial > options.retry_max) throw Error("run initial retry exceeds maximum retry");
    const auto slots = std::min(options.max_outbound, options.connect.size());
    if (slots > std::numeric_limits<std::size_t>::max() / OUTBOUND_SLOT_BYTES)
        throw Error("run outbound frame credit overflows");
    const auto reserved = slots * OUTBOUND_SLOT_BYTES;
    if (reserved > options.service.max_buffer_bytes ||
        (!options.listen.empty() && options.service.max_buffer_bytes - reserved < PEER_HEADER_BYTES))
        throw Error("run buffer allowance cannot hold outbound slots and inbound headers");
}
void run_peers(Node& node, RunOptions options, RunControl& control, RunCallbacks callbacks) {
    validate_run_options(options);
    if (options.local_rpc && node.chain().params().network != REGTEST_NETWORK)
        throw Error("local RPC is regtest only");
    if (control.impl_->requested()) return;
    transport::run_runtime(node, std::move(options), control.impl_.get(), std::move(callbacks));
}
} // namespace cupid

namespace cupid::transport {
namespace {
struct Listener {
    PeerEndpoint endpoint;
    Socket socket;
};
struct PeerState {
    PeerEndpoint endpoint;
    std::optional<Hash> cursor;
    Clock::time_point due;
    Clock::duration retry;
    bool active = false;
};
struct Outbound {
    std::size_t peer;
    std::unique_ptr<SyncSession> session;
};
struct ReadyPeer {
    InboundSession* inbound;
    SyncSession* outbound;
    std::size_t event;
};

class Runtime {
public:
    Runtime(Node& node, RunOptions options, StopSignal* stop, RunCallbacks callbacks,
            std::size_t max_connections)
        : node_(node), options_(std::move(options)), stop_(stop), callbacks_(std::move(callbacks)),
          slots_(std::min(options_.max_outbound, options_.connect.size())),
          inbound_budget_(options_.service.max_buffer_bytes - slots_ * OUTBOUND_SLOT_BYTES),
          downloads_(slots_),
          refresh_(checked_duration(options_.refresh_interval, "run")),
          limited_(checked_duration(options_.limit_interval, "run")),
          retry_initial_(checked_duration(options_.retry_initial, "run")),
          retry_max_(checked_duration(options_.retry_max, "run")), max_connections_(max_connections) {
        (void)node_.chain();
        listeners_.reserve(options_.listen.size());
        inbound_.reserve(options_.service.max_peers);
        outbound_.reserve(slots_);
        peers_.reserve(options_.connect.size());
        const auto now = Clock::now();
        for (const auto& endpoint : options_.connect)
            peers_.push_back({endpoint, {}, now, retry_initial_, false});
        events_.reserve(2 + options_.listen.size() + options_.service.max_peers + slots_);
        ready_.reserve(options_.service.max_peers + slots_);
    }
    void run() {
        loop();
        if (stopping()) finish_stop();
    }
private:
    void loop() {
        for (const auto& endpoint : options_.listen) {
            if (stopping()) return;
            listeners_.push_back({endpoint, listen_socket(endpoint)});
        }
        if (stopping()) return;
        if (options_.local_rpc) local_rpc_.emplace(node_.directory());
        if (stopping()) return;
        if (callbacks_.ready) callbacks_.ready();
        for (;;) {
            if (stopping()) return;
            maintain();
            cleanup();
            if (stopping()) return;
            if (accept_limit_reached() && inbound_.empty() && outbound_.empty()) return;
            admit_outbound();
            dial_one();
            cleanup();
            if (stopping()) return;
            build_events();
            const int count = ::poll(events_.data(), static_cast<nfds_t>(events_.size()), timeout());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) {
                if (listeners_.size() == 1)
                    endpoint_error("poll inbound peers at", listeners_.front().endpoint, errno);
                throw Error(std::string("poll peer runtime: ") + std::strerror(errno));
            }
            if (stopping()) return;
            const auto peers = ready_.size();
            for (std::size_t turn = 0; turn < peers; ++turn) {
                if (stopping()) return;
                auto& peer = ready_[(first_peer_ + turn) % peers];
                const auto event = events_[peer.event].revents;
                if (peer.inbound) {
                    if (Clock::now() >= peer.inbound->deadline()) peer.inbound->stop();
                    else if (event != 0) peer.inbound->service(event);
                } else if (event != 0 || Clock::now() >= peer.outbound->deadline())
                    peer.outbound->service(event);
            }
            if (peers != 0) first_peer_ = (first_peer_ + 1) % peers;
            if (stopping()) return;
            if (local_rpc_ && rpc_event_)
                local_rpc_->service(node_, events_[*rpc_event_].revents);
            if (stopping()) return;
            // Copy listener readiness only after every peer event was consumed.
            // Cleanup and new sockets below cannot redirect a stale peer event.
            std::array<bool, 2> accepting{};
            for (std::size_t i = 0; i < listeners_.size(); ++i) {
                if (!listener_events_[i]) continue;
                const auto event = events_[*listener_events_[i]].revents;
                if ((event & (POLLERR | POLLHUP | POLLNVAL)) != 0)
                    throw Error("inbound listener failed: " + listeners_[i].endpoint.to_string());
                accepting[i] = (event & POLLIN) != 0;
            }
            cleanup();
            if (stopping()) return;
            accept_ready(accepting);
        }
    }
    bool stopping() noexcept { return stop_ && stop_->requested(); }
    void finish_stop() {
        // A stop can arrive after a session stored its failure but before normal
        // cleanup dispatched it. Retain Node failures through this owner boundary
        // rather than relying on one earlier instantaneous stop observation.
        for (const auto& peer : inbound_)
            if (peer->node_failure()) std::rethrow_exception(peer->node_failure());
        for (const auto& peer : outbound_)
            if (peer.session->node_failure()) std::rethrow_exception(peer.session->node_failure());
        // Only genuinely completed passes have outcomes. Closing/dispatching
        // them performs no Node work, network I/O, or retry scheduling.
        cleanup(false);
    }
    bool accept_limit_reached() const noexcept {
        return max_connections_ != 0 && accepted_ == max_connections_;
    }
    bool can_accept() const noexcept {
        return !accept_limit_reached() && inbound_.size() < options_.service.max_peers &&
               inbound_budget_.available(PEER_HEADER_BYTES);
    }
    void maintain() {
        const auto now = Clock::now();
        for (auto& peer : inbound_) if (now >= peer->deadline()) peer->stop();
        for (auto& peer : outbound_) peer.session->maintain();
    }
    void cleanup(bool reschedule = true) {
        std::erase_if(inbound_, [](const auto& peer) { return peer->stopped(); });
        for (std::size_t i = 0; i < outbound_.size();) {
            auto& slot = outbound_[i];
            if (!slot.session->finished()) { ++i; continue; }
            auto& peer = peers_[slot.peer];
            peer.cursor = slot.session->cursor();
            peer.active = false;
            const auto failure = slot.session->failure();
            const auto result = slot.session->result();
            PeerSyncOutcome outcome{peer.endpoint, result};
            if (failure) {
                outcome.outcome = failure;
            }
            if (reschedule) {
                const auto now = Clock::now();
                if (failure) {
                    peer.due = deadline_after(now, peer.retry, "run");
                    peer.retry = peer.retry > retry_max_ - peer.retry ? retry_max_ : peer.retry + peer.retry;
                } else {
                    peer.retry = retry_initial_;
                    peer.due = deadline_after(now, result.stop == SyncStop::complete ? refresh_ : limited_, "run");
                }
            }
            // Destruction closes the pass before publishing its owned result.
            outbound_.erase(outbound_.begin() + static_cast<std::ptrdiff_t>(i));
            if (callbacks_.sync_finished) callbacks_.sync_finished(std::move(outcome));
            if (reschedule && stopping()) return;
        }
    }
    void admit_outbound() {
        if (outbound_.size() >= slots_ || peers_.empty()) return;
        const auto now = Clock::now();
        for (std::size_t turn = 0; turn < peers_.size(); ++turn) {
            const auto index = (first_candidate_ + turn) % peers_.size();
            auto& peer = peers_[index];
            if (peer.active || now < peer.due) continue;
            auto session = std::make_unique<SyncSession>(node_, peer.endpoint, options_.sync,
                                                        options_.service, peer.cursor, true, stop_, &downloads_);
            outbound_.push_back({index, std::move(session)});
            peer.active = true;
            first_candidate_ = (index + 1) % peers_.size();
            return;
        }
    }
    void dial_one() {
        const auto count = outbound_.size();
        for (std::size_t turn = 0; turn < count; ++turn) {
            const auto index = (first_dial_ + turn) % count;
            if (!outbound_[index].session->dial_ready()) continue;
            outbound_[index].session->dial();
            first_dial_ = (index + 1) % count;
            return;
        }
    }
    void build_events() {
        events_.clear();
        ready_.clear();
        listener_events_.fill({});
        rpc_event_.reset();
        if (stop_) events_.push_back({stop_->fd(), POLLIN, 0});
        if (local_rpc_) {
            rpc_event_ = events_.size();
            events_.push_back({local_rpc_->fd(), local_rpc_->events(), 0});
        }
        if (can_accept()) for (std::size_t i = 0; i < listeners_.size(); ++i) {
            listener_events_[i] = events_.size();
            events_.push_back({listeners_[i].socket.get(), POLLIN, 0});
        }
        for (auto& peer : inbound_) {
            ready_.push_back({peer.get(), nullptr, events_.size()});
            events_.push_back({peer->fd(), peer->events(), 0});
        }
        for (auto& peer : outbound_) {
            if (peer.session->fd() < 0) continue;
            ready_.push_back({nullptr, peer.session.get(), events_.size()});
            events_.push_back({peer.session->fd(), peer.session->events(), 0});
        }
        if (ready_.empty()) first_peer_ = 0;
        else first_peer_ %= ready_.size();
    }
    int timeout() const {
        auto nearest = Clock::time_point::max();
        if (local_rpc_) nearest = std::min(nearest, local_rpc_->deadline());
        for (const auto& peer : inbound_) nearest = std::min(nearest, peer->deadline());
        for (const auto& peer : outbound_) nearest = std::min(nearest, peer.session->deadline());
        if (outbound_.size() < slots_)
            for (const auto& peer : peers_) if (!peer.active) nearest = std::min(nearest, peer.due);
        return poll_timeout(nearest);
    }
    void accept_ready(std::array<bool, 2> available) {
        if (listeners_.empty()) return;
        std::size_t next = first_listener_;
        for (std::size_t attempt = 0; attempt < options_.service.max_accepts_per_round && can_accept(); ++attempt) {
            if (stopping()) return;
            std::size_t searched = 0;
            while (searched < listeners_.size() && !available[next]) {
                next = (next + 1) % listeners_.size();
                ++searched;
            }
            if (searched == listeners_.size()) break;
            const auto index = next;
            next = (next + 1) % listeners_.size();
            auto accepted = accept_socket(listeners_[index].socket.get(), listeners_[index].endpoint);
            if (accepted.would_block) { available[index] = false; continue; }
            if (accepted.socket.get() < 0) continue;
            if (max_connections_ != 0) ++accepted_;
            if (!accepted.remote) continue;
            inbound_.push_back(std::make_unique<InboundSession>(node_, std::move(accepted.socket),
                *accepted.remote, inbound_budget_, options_.service, stop_));
        }
        first_listener_ = (first_listener_ + 1) % listeners_.size();
    }

    Node& node_;
    RunOptions options_;
    StopSignal* stop_;
    RunCallbacks callbacks_;
    std::size_t slots_;
    BufferBudget inbound_budget_;
    BlockDownloads downloads_; // Outlives the outbound sessions and their leases.
    Clock::duration refresh_;
    Clock::duration limited_;
    Clock::duration retry_initial_;
    Clock::duration retry_max_;
    std::size_t max_connections_;
    std::size_t accepted_ = 0;
    std::vector<Listener> listeners_;
    std::vector<PeerState> peers_;
    std::vector<std::unique_ptr<InboundSession>> inbound_;
    std::vector<Outbound> outbound_;
    std::vector<pollfd> events_;
    std::vector<ReadyPeer> ready_;
    std::array<std::optional<std::size_t>, 2> listener_events_{};
    std::optional<LocalRpcRuntime> local_rpc_;
    std::optional<std::size_t> rpc_event_;
    std::size_t first_peer_ = 0;
    std::size_t first_listener_ = 0;
    std::size_t first_candidate_ = 0;
    std::size_t first_dial_ = 0;
};
} // namespace

void run_runtime(Node& node, RunOptions options, StopSignal* stop, RunCallbacks callbacks,
                 std::size_t max_connections) {
    Runtime(node, std::move(options), stop, std::move(callbacks), max_connections).run();
}
} // namespace cupid::transport
