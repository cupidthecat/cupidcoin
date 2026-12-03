// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_runtime.hpp"
#include "network_sync.hpp"
#include "network_relay.hpp"
#include "network_endpoint.hpp"
#include "local_rpc_runtime.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <map>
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
    struct RelayRecord {
        Clock::time_point due;
        Clock::duration retry;
    };
    // One entry per currently pending ID, allocated only on an attempt.
    std::map<Hash, RelayRecord> relay_records;
    Clock::time_point relay_due{};
    Clock::time_point relay_check = Clock::time_point::max();
    Clock::duration relay_retry{};
    std::size_t next_transaction = 0;
    bool relay_ready = false;
    bool prefer_relay = false;
};
struct Outbound {
    std::size_t peer;
    std::unique_ptr<SyncSession> session;
};
struct Relay {
    std::size_t peer;
    std::unique_ptr<RelaySession> session;
};
struct ReadyPeer {
    InboundSession* inbound;
    SyncSession* outbound;
    RelaySession* relay;
    std::size_t event;
};
constexpr auto RELAY_INTERVAL = std::chrono::milliseconds(250);
constexpr auto RELAY_REANNOUNCE = std::chrono::minutes(5);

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
        relays_.reserve(slots_);
        if (slots_ != 0) pending_ids_.reserve(MAX_MEMPOOL_TXS);
        peers_.reserve(options_.connect.size());
        const auto now = Clock::now();
        for (const auto& endpoint : options_.connect) {
            PeerState peer{endpoint, {}, now, retry_initial_, false, {}, {},
                           Clock::time_point::max(), retry_initial_};
            peers_.push_back(std::move(peer));
        }
        relay_tip_ = node_.chain().tip();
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
            if (accept_limit_reached() && inbound_.empty() && outbound_.empty() && relays_.empty()) return;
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
                } else if (peer.relay) {
                    if (!node_.pending_transaction(peer.relay->id())) peer.relay->cancel();
                    else if (event != 0 || Clock::now() >= peer.relay->deadline())
                        peer.relay->service(event);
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
    /** Cap concurrent sessions from each source address and prefix before allocating a session. */
    bool admits_source(const PeerEndpoint& source) const noexcept {
        const auto prefix_limit = std::clamp<std::size_t>(options_.service.max_peers / 2, 1, 8);
        const auto address_limit = std::min<std::size_t>(prefix_limit, 4);
        const auto address = source.address_bytes();
        const auto prefix = address.first(source.family() == PeerEndpoint::Family::ipv4 ? 3 : 6);
        std::size_t at_address = 0, in_prefix = 0;
        for (const auto& peer : inbound_) {
            const auto& remote = peer->remote();
            if (remote.family() != source.family()) continue;
            const auto other = remote.address_bytes();
            if (std::ranges::equal(other, address) && ++at_address == address_limit) return false;
            if (std::ranges::equal(other.first(prefix.size()), prefix) && ++in_prefix == prefix_limit) return false;
        }
        return true;
    }
    void maintain() {
        const auto now = Clock::now();
        for (auto& peer : inbound_) if (now >= peer->deadline()) peer->stop();
        for (auto& peer : outbound_) peer.session->maintain();
        refresh_relay();
        for (auto& relay : relays_) {
            if (!node_.pending_transaction(relay.session->id())) relay.session->cancel();
            else relay.session->maintain();
        }
    }
    Clock::duration next_retry(Clock::duration retry) const noexcept {
        return retry > retry_max_ - retry ? retry_max_ : retry + retry;
    }
    /** Observe only published Node state. No admission callbacks, payload
     * copies, or unbounded historical inventory are necessary. */
    void refresh_relay() {
        if (slots_ == 0) return;
        const auto& chain = node_.chain();
        const bool reorg = chain.tip() != relay_tip_ && !chain.is_active(relay_tip_);
        relay_tip_ = chain.tip();
        const auto count = node_.pending().size();
        bool changed = count != pending_ids_.size();
        if (!changed) for (std::size_t i = 0; i < count; ++i)
            if (pending_ids_[i] != node_.pending_id(i)) { changed = true; break; }
        if (!changed && !reorg) return;
        pending_ids_.resize(count);
        for (std::size_t i = 0; i < count; ++i) pending_ids_[i] = node_.pending_id(i);
        auto sorted = std::array<Hash, MAX_MEMPOOL_TXS>{};
        std::copy(pending_ids_.begin(), pending_ids_.end(), sorted.begin());
        const auto end = sorted.begin() + static_cast<std::ptrdiff_t>(count);
        std::sort(sorted.begin(), end);
        const auto now = Clock::now();
        for (auto& peer : peers_) {
            if (reorg) peer.relay_records.clear();
            else std::erase_if(peer.relay_records, [&](const auto& entry) {
                return !std::binary_search(sorted.begin(), end, entry.first);
            });
            peer.relay_check = count == 0 ? Clock::time_point::max() : now;
            peer.next_transaction = count == 0 ? 0 : peer.next_transaction % count;
        }
        // An earlier transmission cannot be recalled, but no stale attempt
        // should continue sending after an observed selected-branch change.
        if (reorg) for (auto& relay : relays_) relay.session->cancel();
    }
    Clock::time_point relay_deadline(const PeerState& peer) const noexcept {
        if (!peer.relay_ready || pending_ids_.empty()) return Clock::time_point::max();
        return std::max(peer.relay_due, peer.relay_check);
    }
    std::optional<Hash> relay_candidate(PeerState& peer, Clock::time_point now) {
        if (now < relay_deadline(peer)) return std::nullopt;
        auto nearest = Clock::time_point::max();
        for (std::size_t turn = 0; turn < pending_ids_.size(); ++turn) {
            const auto index = (peer.next_transaction + turn) % pending_ids_.size();
            const auto& id = pending_ids_[index];
            const auto record = peer.relay_records.find(id);
            if (record == peer.relay_records.end() || record->second.due <= now) {
                peer.next_transaction = (index + 1) % pending_ids_.size();
                return id;
            }
            nearest = std::min(nearest, record->second.due);
        }
        peer.relay_check = nearest;
        return std::nullopt;
    }
    void finish_relay(Relay& slot, bool reschedule) {
        auto& peer = peers_[slot.peer];
        peer.active = false;
        if (!reschedule || slot.session->cancelled() ||
            !node_.pending_transaction(slot.session->id())) return;
        const auto now = Clock::now();
        auto& record = peer.relay_records.at(slot.session->id());
        if (slot.session->acknowledged()) {
            record.due = deadline_after(now, RELAY_REANNOUNCE, "relay");
            record.retry = retry_initial_;
            peer.relay_retry = retry_initial_;
            peer.relay_due = deadline_after(now, RELAY_INTERVAL, "relay");
        } else {
            record.due = deadline_after(now, std::max(record.retry,
                Clock::duration(RELAY_INTERVAL)), "relay");
            record.retry = next_retry(record.retry);
            peer.relay_due = deadline_after(now, std::max(peer.relay_retry,
                Clock::duration(RELAY_INTERVAL)), "relay");
            peer.relay_retry = next_retry(peer.relay_retry);
        }
        peer.relay_check = now;
    }
    void cleanup(bool reschedule = true) {
        std::erase_if(inbound_, [](const auto& peer) { return peer->stopped(); });
        for (std::size_t i = 0; i < relays_.size();) {
            auto& slot = relays_[i];
            if (!slot.session->finished()) { ++i; continue; }
            finish_relay(slot, reschedule);
            relays_.erase(relays_.begin() + static_cast<std::ptrdiff_t>(i));
        }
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
                    peer.retry = next_retry(peer.retry);
                    peer.relay_ready = false;
                    peer.relay_records.clear();
                } else {
                    peer.retry = retry_initial_;
                    peer.due = deadline_after(now, result.stop == SyncStop::complete ? refresh_ : limited_, "run");
                    // Do not interleave transaction offers into initial
                    // catch-up before a complete synchronization pass.
                    if (!peer.relay_ready && result.stop == SyncStop::complete) {
                        peer.relay_ready = true;
                        peer.relay_check = now;
                        peer.relay_retry = retry_initial_;
                        peer.relay_due = std::max(peer.relay_due,
                            deadline_after(now, RELAY_INTERVAL, "relay"));
                    }
                }
            }
            // Destruction closes the pass before publishing its owned result.
            outbound_.erase(outbound_.begin() + static_cast<std::ptrdiff_t>(i));
            if (callbacks_.sync_finished) callbacks_.sync_finished(std::move(outcome));
            if (reschedule && stopping()) return;
        }
    }
    void admit_outbound() {
        if (outbound_.size() + relays_.size() >= slots_ || peers_.empty()) return;
        const auto now = Clock::now();
        for (std::size_t turn = 0; turn < peers_.size(); ++turn) {
            const auto index = (first_candidate_ + turn) % peers_.size();
            auto& peer = peers_[index];
            if (peer.active) continue;
            const bool sync_due = now >= peer.due;
            const auto candidate = (!sync_due || peer.prefer_relay) ? relay_candidate(peer, now) : std::nullopt;
            if (candidate) {
                const auto* tx = node_.pending_transaction(*candidate);
                if (!tx) continue; // Never retain a borrowed transaction across a wait.
                peer.relay_records.try_emplace(*candidate, PeerState::RelayRecord{now, retry_initial_});
                // Cancellation (for example on a reorg) must not bypass the
                // attempt-rate floor even when no reply was received.
                peer.relay_due = deadline_after(now, RELAY_INTERVAL, "relay");
                const auto& chain = node_.chain();
                auto session = std::make_unique<RelaySession>(peer.endpoint, *tx, *candidate,
                    chain.params().network, chain.genesis_id(), options_.service);
                relays_.push_back({index, std::move(session)});
                peer.prefer_relay = false;
            } else if (sync_due) {
                auto session = std::make_unique<SyncSession>(node_, peer.endpoint, options_.sync,
                    options_.service, peer.cursor, true, stop_, &downloads_);
                outbound_.push_back({index, std::move(session)});
                peer.prefer_relay = true;
            } else continue;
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
            ready_.push_back({peer.get(), nullptr, nullptr, events_.size()});
            events_.push_back({peer->fd(), peer->events(), 0});
        }
        for (auto& peer : outbound_) {
            if (peer.session->fd() < 0) continue;
            ready_.push_back({nullptr, peer.session.get(), nullptr, events_.size()});
            events_.push_back({peer.session->fd(), peer.session->events(), 0});
        }
        for (auto& relay : relays_) {
            if (relay.session->fd() < 0) continue;
            ready_.push_back({nullptr, nullptr, relay.session.get(), events_.size()});
            events_.push_back({relay.session->fd(), relay.session->events(), 0});
        }
        if (ready_.empty()) first_peer_ = 0;
        else first_peer_ %= ready_.size();
    }
    int timeout() const {
        auto nearest = Clock::time_point::max();
        if (local_rpc_) nearest = std::min(nearest, local_rpc_->deadline());
        for (const auto& peer : inbound_) nearest = std::min(nearest, peer->deadline());
        for (const auto& peer : outbound_) nearest = std::min(nearest, peer.session->deadline());
        for (const auto& relay : relays_) nearest = std::min(nearest, relay.session->deadline());
        if (outbound_.size() + relays_.size() < slots_)
            for (const auto& peer : peers_) if (!peer.active)
                nearest = std::min(nearest, std::min(peer.due, relay_deadline(peer)));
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
            if (!listeners_[index].endpoint.is_loopback() && !admits_source(*accepted.remote)) continue;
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
    std::vector<Relay> relays_;
    std::vector<Hash> pending_ids_;
    Hash relay_tip_{};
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
