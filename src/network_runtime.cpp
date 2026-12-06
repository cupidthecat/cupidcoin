// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_runtime.hpp"
#include "network_sync.hpp"
#include "network_exchange.hpp"
#include "network_endpoint.hpp"
#include "peer_cache.hpp"
#include "peer_discovery.hpp"
#include "local_rpc_runtime.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <limits>
#include <map>
#include <poll.h>
#include <span>
#include <unistd.h>

namespace cupid {
namespace {
std::size_t outbound_slots(const RunOptions& options) {
    if (options.remember_discovered || (options.discovery_port && options.connect.size() > options.sync_only.size()))
        return options.max_outbound;
    return std::min(options.max_outbound, options.connect.size());
}
} // namespace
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
bool RunControl::stop_requested() noexcept { return impl_->requested(); }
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
    if (options.remember_discovered && !options.discovery_port)
        throw Error("learned peer persistence requires a discovery port");
    if (options.mining_owner && is_zero(*options.mining_owner))
        throw Error("mining requires a nonzero reward owner");
    if (!allow_empty && !options.remember_discovered && !options.mining_owner &&
        options.listen.empty() && options.connect.empty())
        throw Error("run needs a listener or peer");
    if (options.listen.size() > 2) throw Error("run allows one listener per address family");
    if (options.listen.size() == 2 && options.listen[0].family() == options.listen[1].family())
        throw Error("run allows one listener per address family");
    if (options.connect.size() > 64) throw Error("run allows at most 64 configured peers");
    if (options.discovery_port && *options.discovery_port < 1024)
        throw Error("discovery port must be in 1024..65535");
    if (options.advertise.size() > 2 || (options.advertise.size() == 2 &&
        options.advertise[0].family() == options.advertise[1].family()))
        throw Error("run allows one advertisement per address family");
    for (const auto& endpoint : options.advertise) {
        if (!options.discovery_port || !discoverable(endpoint, *options.discovery_port) ||
            std::ranges::none_of(options.listen, [&](const auto& listener) {
                return listener.family() == endpoint.family() && !listener.is_loopback();
            })) throw Error("advertisement requires discovery and a matching non-loopback listener");
    }
    for (std::size_t i = 0; i < options.connect.size(); ++i) {
        options.connect[i].require_peer();
        if (std::find(options.connect.begin(), options.connect.begin() + static_cast<std::ptrdiff_t>(i),
                      options.connect[i]) != options.connect.begin() + static_cast<std::ptrdiff_t>(i))
            throw Error("run peer endpoints must be distinct");
    }
    if (options.sync_only.size() > options.connect.size())
        throw Error("sync-only peers must be distinct configured destinations");
    for (std::size_t i = 0; i < options.sync_only.size(); ++i) {
        const auto& endpoint = options.sync_only[i];
        if (std::ranges::find(options.connect, endpoint) == options.connect.end() ||
            std::find(options.sync_only.begin(), options.sync_only.begin() + static_cast<std::ptrdiff_t>(i),
                      endpoint) != options.sync_only.begin() + static_cast<std::ptrdiff_t>(i))
            throw Error("sync-only peers must be distinct configured destinations");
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
    const auto slots = outbound_slots(options);
    if (slots > std::numeric_limits<std::size_t>::max() / OUTBOUND_SLOT_BYTES)
        throw Error("run outbound frame credit overflows");
    const auto reserved = slots * OUTBOUND_SLOT_BYTES;
    if (reserved > options.service.max_buffer_bytes ||
        (!options.listen.empty() && options.service.max_buffer_bytes - reserved < PEER_HEADER_BYTES))
        throw Error("run buffer allowance cannot hold outbound slots and inbound headers");
}
void run_peers(Node& node, RunOptions options, RunControl& control, RunCallbacks callbacks) {
    validate_run_options(options);
    if (options.local_rpc && !supported_test_network(node.chain().params().network))
        throw Error("local RPC requires a supported test network");
    if (options.mining_owner && !supported_test_network(node.chain().params().network))
        throw Error("local mining requires a supported test network");
    if (control.impl_->requested()) return;
    transport::run_runtime(node, std::move(options), control.impl_.get(), std::move(callbacks));
}
} // namespace cupid

namespace cupid::transport {
namespace {
constexpr std::size_t MAX_LEARNED_PER_DESTINATION = 2;

struct Listener {
    PeerEndpoint endpoint;
    Socket socket;
};
struct PeerState {
    PeerState(const PeerEndpoint& address, Clock::time_point now, Clock::duration initial)
        : endpoint(address), group(address_group(address)), due(now), retry(initial), relay_retry(initial) {}
    PeerEndpoint endpoint;
    AddressGroup group;
    std::optional<Hash> cursor;
    std::vector<Hash> waiting_for_bodies;
    std::optional<Hash> waiting_for_branch;
    Clock::time_point due;
    Clock::duration retry;
    bool active = false;
    bool sync_only = false;
    bool single_history_request = false;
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
    std::optional<Hash> block_reported_tip;
    std::optional<Hash> block_acknowledged;
    Clock::time_point block_offer_due{};
    Clock::duration block_offer_retry{};
    std::optional<AddressGroup> reported_by;
    Clock::time_point expires = Clock::time_point::max();
    Clock::time_point discover_due = Clock::time_point::max();
    Clock::time_point verified_until{};
};
struct Outbound {
    std::size_t peer;
    std::unique_ptr<SyncSession> session;
};
struct Exchange {
    std::size_t peer;
    std::unique_ptr<PeerExchange> session;
};
struct HistoryRecovery {
    Hash id;
    std::size_t next_peer;
    Clock::time_point due;
    Clock::duration retry;
    std::size_t attempts = 0;
    std::optional<std::size_t> provider;

    bool ready(Clock::time_point now) const noexcept { return !provider && now >= due; }
};
struct BranchRecovery {
    BranchRecoveryRequest request;
    std::size_t first_peer;
    Clock::time_point due;
    Clock::duration retry;
    std::vector<Hash> waiting_for_bodies;
    bool body_failed = false;
};
struct ReadyPeer {
    InboundSession* inbound;
    SyncSession* outbound;
    PeerExchange* exchange;
    std::size_t event;
};
constexpr auto RELAY_INTERVAL = std::chrono::milliseconds(250);
constexpr auto RELAY_REANNOUNCE = std::chrono::minutes(5);
constexpr auto BLOCK_OFFER_INTERVAL = std::chrono::milliseconds(500);
constexpr auto RECOVERY_INTERVAL = std::chrono::milliseconds(250);
constexpr std::size_t MAX_RECOVERY_QUEUE = 64;
constexpr auto DISCOVERY_INTERVAL = std::chrono::seconds(5);
constexpr auto DISCOVERY_REFRESH = std::chrono::minutes(5);
constexpr auto ADDRESS_LIFETIME = std::chrono::minutes(30);

class Runtime {
public:
    Runtime(Node& node, RunOptions options, StopSignal* stop, RunCallbacks callbacks,
            std::size_t max_connections)
        : node_(node), options_(std::move(options)), stop_(stop), callbacks_(std::move(callbacks)),
          slots_(outbound_slots(options_)),
          inbound_budget_(options_.service.max_buffer_bytes - slots_ * OUTBOUND_SLOT_BYTES),
          accept_rate_(options_.service.max_accepts_per_second),
          downloads_(slots_),
          refresh_(checked_duration(options_.refresh_interval, "run")),
          limited_(checked_duration(options_.limit_interval, "run")),
          retry_initial_(checked_duration(options_.retry_initial, "run")),
          retry_max_(checked_duration(options_.retry_max, "run")), max_connections_(max_connections) {
        (void)node_.chain();
        listeners_.reserve(options_.listen.size());
        inbound_.reserve(options_.service.max_peers);
        outbound_.reserve(slots_);
        exchanges_.reserve(slots_);
        if (slots_ != 0) recoveries_.reserve(MAX_RECOVERY_QUEUE);
        if (slots_ != 0) pending_ids_.reserve(MAX_MEMPOOL_TXS);
        peers_.reserve(options_.connect.size() + (options_.discovery_port ? MAX_LEARNED_PEERS : 0));
        const auto now = Clock::now();
        for (const auto& endpoint : options_.connect) {
            peers_.emplace_back(endpoint, now, retry_initial_);
            peers_.back().sync_only = std::ranges::find(options_.sync_only, endpoint) != options_.sync_only.end();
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
        if (stopping()) return;
        restore_learned();
        if (stopping()) return;
        if (peers_.empty() && options_.listen.empty() && !options_.mining_owner)
            throw Error("run needs a listener or eligible peer");
        for (const auto& endpoint : options_.listen) {
            if (stopping()) return;
            listeners_.push_back({endpoint, listen_socket(endpoint)});
        }
        if (stopping()) return;
        if (options_.local_rpc || options_.mining_owner)
            local_rpc_.emplace(node_.directory(), options_.local_rpc, options_.mining_owner);
        if (stopping()) return;
        if (callbacks_.ready) callbacks_.ready();
        for (;;) {
            if (stopping()) return;
            maintain();
            cleanup();
            if (stopping()) return;
            restore_branch();
            if (stopping()) return;
            if (accept_limit_reached() && inbound_.empty() && outbound_.empty() && exchanges_.empty()) return;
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
                } else if (peer.exchange) {
                    const auto& id = peer.exchange->id();
                    if (id && !node_.pending_transaction(*id)) peer.exchange->cancel();
                    else if (event != 0 || Clock::now() >= peer.exchange->deadline())
                        peer.exchange->service(event);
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
    bool accept_capacity() const noexcept {
        return !accept_limit_reached() && inbound_.size() < options_.service.max_peers &&
               inbound_budget_.available(PEER_HEADER_BYTES);
    }
    bool can_accept() const noexcept {
        return accept_capacity() && Clock::now() >= accept_rate_.ready_at();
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
        for (auto& exchange : exchanges_) {
            const auto& id = exchange.session->id();
            const auto& block = exchange.session->offered_block();
            if ((id && !node_.pending_transaction(*id)) || (block && !node_.chain().is_active(*block)))
                exchange.session->cancel();
            else exchange.session->maintain();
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
        if (reorg) for (auto& exchange : exchanges_) if (exchange.session->id()) exchange.session->cancel();
    }
    Clock::time_point relay_deadline(const PeerState& peer) const noexcept {
        if (peer.sync_only || !peer.relay_ready || pending_ids_.empty()) return Clock::time_point::max();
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
    std::optional<Hash> block_offer_candidate(const PeerState& peer) const {
        if (peer.sync_only || !options_.announce_blocks || !peer.relay_ready || !peer.block_reported_tip)
            return std::nullopt;
        const auto& chain = node_.chain();
        std::optional<std::uint64_t> after;
        if (peer.block_acknowledged && chain.is_active(*peer.block_acknowledged))
            after = chain.header(*peer.block_acknowledged).height;
        auto anchor = *peer.block_reported_tip;
        // Walk only a short competing fork from the peer's validated tip.
        // Recovery from longer forks depends on ordinary pull sync.
        for (std::size_t skipped = 0; skipped < wire::PAGE_HEADERS; ++skipped) {
            if (chain.is_active(anchor)) {
                after = std::max(after.value_or(0), chain.header(anchor).height);
                break;
            }
            anchor = chain.header(anchor).previous;
        }
        if (!after || *after == chain.tip_header().height) return std::nullopt;
        return chain.active_id(*after + 1);
    }
    bool queue_recovery(const Hash& id, std::size_t first_peer) {
        if (std::ranges::find(recoveries_, id, &HistoryRecovery::id) != recoveries_.end()) return true;
        if (slots_ == 0 || recoveries_.size() == MAX_RECOVERY_QUEUE) return false;
        recoveries_.push_back({id, first_peer, Clock::now(), retry_initial_, 0, std::nullopt});
        return true;
    }
    void queue_branch(const BranchRecoveryRequest& request, std::size_t first_peer) {
        const auto queued = std::ranges::find_if(branches_, [&](const BranchRecovery& job) {
            return job.request.id == request.id;
        });
        if (queued != branches_.end()) {
            if (!queued->request.replay_through) queued->request.replay_through = request.replay_through;
            return;
        }
        if (branches_.size() == MAX_RECOVERY_QUEUE) return;
        branches_.push_back({request, first_peer, Clock::now(), retry_initial_, {}});
    }
    void restore_branch() {
        const auto now = Clock::now();
        if (now < next_branch_recovery_) return;
        const auto job = std::ranges::find_if(branches_, [&](const BranchRecovery& candidate) {
            return candidate.waiting_for_bodies.empty() && now >= candidate.due;
        });
        if (job == branches_.end()) return;
        next_branch_recovery_ = deadline_after(now, RECOVERY_INTERVAL, "branch recovery");
        try {
            node_.restore_omitted_branch(job->request.id, job->request.replay_through);
        } catch (const BlockBodyUnavailable& missing) {
            if (slots_ == 0 || std::ranges::none_of(peers_, [&](const PeerState& peer) {
                return now < peer.expires;
            })) {
                branches_.erase(job);
                return;
            }
            const auto required = missing.recovery.empty() ? std::span(&missing.id, 1) : std::span(missing.recovery);
            for (const auto& id : required)
                if (queue_recovery(id, job->first_peer)) job->waiting_for_bodies.push_back(id);
            job->body_failed = false;
            job->due = deadline_after(now, std::max(job->retry, Clock::duration(RECOVERY_INTERVAL)),
                                      "branch recovery");
            job->retry = next_retry(job->retry);
            std::rotate(job, std::next(job), branches_.end());
            return;
        }
        for (auto& peer : peers_) {
            if (peer.waiting_for_branch != job->request.id) continue;
            peer.waiting_for_branch.reset();
            peer.due = now;
        }
        branches_.erase(job);
    }
    void release_branch_waiters(const Hash& body, Clock::time_point now, bool restored) {
        for (auto& branch : branches_) {
            if (std::erase(branch.waiting_for_bodies, body) == 0) continue;
            branch.body_failed |= !restored;
            if (branch.waiting_for_bodies.empty() && !branch.body_failed) {
                branch.due = now;
                branch.retry = retry_initial_;
            }
        }
    }
    void release_body_waiters(const Hash& body, Clock::time_point now, bool restored) {
        for (auto& peer : peers_) {
            if (std::erase(peer.waiting_for_bodies, body) == 0 || !peer.waiting_for_bodies.empty()) continue;
            peer.due = restored ? now : deadline_after(now,
                std::max(refresh_, Clock::duration(RECOVERY_INTERVAL)), "block recovery");
        }
    }
    bool finish_recovery(Exchange& slot, bool reschedule) {
        auto& exchange = *slot.session;
        const auto id = exchange.historical_request()->id;
        auto job = std::ranges::find(recoveries_, id, &HistoryRecovery::id);
        if (job == recoveries_.end() || job->provider != slot.peer)
            throw Error("historical recovery lost ownership of its queued block");
        job->provider.reset();
        if (!reschedule || stopping()) return false;
        const auto now = Clock::now();
        next_recovery_ = deadline_after(now, RECOVERY_INTERVAL, "block recovery");
        const bool retry_legacy = exchange.history_probe_failed();
        if (retry_legacy || exchange.history_budget_exhausted()) {
            // An older peer rejects the opt-in frame. A continued connection
            // can also exhaust its aggregate allowance while reading a body.
            // Give the same ID a fresh attempt without losing a provider turn.
            if (retry_legacy) peers_[slot.peer].single_history_request = true;
            --job->attempts;
            job->next_peer = slot.peer;
            job->due = now;
            return false;
        }
        const auto bytes = exchange.recovered_body();
        if (bytes.empty()) {
            // Let a later blocked sync report this omission again after the
            // current job has had a chance to try the available routes.
            if (job->attempts >= 2 * peers_.size()) {
                recoveries_.erase(job);
                release_branch_waiters(id, now, false);
                release_body_waiters(id, now, false);
            } else {
                job->due = deadline_after(now, job->retry, "block recovery");
                job->retry = next_retry(job->retry);
                std::rotate(job, std::next(job), recoveries_.end());
            }
        } else {
            // The verified frame and its download lease stay held through the
            // storage write. Only then can the connection request another ID.
            node_.restore_omitted_body(decode_block(bytes));
            recoveries_.erase(job);
            release_branch_waiters(id, now, true);
            release_body_waiters(id, now, true);
        }
        if (stopping() || now >= peers_[slot.peer].expires || !exchange.can_continue_history()) return false;
        const auto next = std::ranges::find_if(recoveries_, [&](const HistoryRecovery& candidate) {
            return candidate.ready(now) && (candidate.next_peer == slot.peer || candidate.attempts == 0);
        });
        if (next == recoveries_.end()) return false;
        const auto& chain = node_.chain();
        if (!exchange.continue_history({next->id, chain.entry(next->id).body_hash})) return false;
        next->next_peer = (slot.peer + 1) % peers_.size();
        next->provider = slot.peer;
        ++next->attempts;
        return true;
    }
    void finish_exchange(Exchange& slot, bool reschedule) {
        auto& peer = peers_[slot.peer];
        peer.active = false;
        if (slot.session->historical_request()) return;
        const auto& id = slot.session->id();
        const auto& block = slot.session->offered_block();
        if (!id && !block) discovery_active_ = false;
        if (!reschedule || slot.session->cancelled()) return;
        if (block) {
            const auto now = Clock::now();
            if (slot.session->acknowledged()) {
                // A peer can store this branch before it has enough work to
                // select it. A later sync still reports the peer's chosen tip.
                peer.block_acknowledged = block;
                peer.block_offer_retry = retry_initial_;
            } else {
                // The remote may have lost the previously stored branch.
                peer.block_acknowledged.reset();
                const auto retry = std::max(peer.block_offer_retry, retry_initial_);
                peer.block_offer_due = deadline_after(now,
                    std::max(retry, Clock::duration(BLOCK_OFFER_INTERVAL)), "block offer");
                peer.block_offer_retry = next_retry(retry);
            }
            return;
        }
        if (!id) {
            learn_peers(peer.endpoint, slot.session->advertised_peers());
            return;
        }
        if (!node_.pending_transaction(*id)) return;
        const auto now = Clock::now();
        auto& record = peer.relay_records.at(*id);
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
        if (reschedule) {
            for (auto& session : inbound_) {
                for (const auto& id : session->take_missing_bodies()) queue_recovery(id, first_candidate_);
                if (const auto id = session->take_missing_branch()) queue_branch(*id, first_candidate_);
            }
            // Register blocked syncs before committing historical replies from
            // the same poll round, so each reply can wake all its waiters.
            for (const auto& slot : outbound_) {
                if (!slot.session->finished()) continue;
                const auto missing = slot.session->missing_bodies();
                if (missing.empty()) continue;
                auto& peer = peers_[slot.peer];
                peer.waiting_for_bodies.clear();
                peer.waiting_for_branch.reset();
                for (const auto& id : missing) {
                    if (queue_recovery(id, slot.peer)) peer.waiting_for_bodies.push_back(id);
                }
                peer.due = peer.waiting_for_bodies.empty()
                    ? deadline_after(Clock::now(), std::max(refresh_, Clock::duration(RECOVERY_INTERVAL)), "run")
                    : Clock::time_point::max();
            }
        }
        std::erase_if(inbound_, [](const auto& peer) { return peer->stopped(); });
        for (std::size_t i = 0; i < exchanges_.size();) {
            auto& slot = exchanges_[i];
            if (!slot.session->finished()) { ++i; continue; }
            if (slot.session->historical_request() && finish_recovery(slot, reschedule)) {
                ++i;
                continue;
            }
            finish_exchange(slot, reschedule);
            exchanges_.erase(exchanges_.begin() + static_cast<std::ptrdiff_t>(i));
        }
        for (std::size_t i = 0; i < outbound_.size();) {
            auto& slot = outbound_[i];
            if (!slot.session->finished()) { ++i; continue; }
            auto& peer = peers_[slot.peer];
            peer.cursor = slot.session->cursor();
            peer.active = false;
            const auto failure = slot.session->failure();
            const auto result = slot.session->result();
            PeerSyncOutcome outcome{peer.endpoint, result, peer.reported_by.has_value(), peer.sync_only};
            if (failure) {
                outcome.outcome = failure;
            }
            if (reschedule && slot.session->missing_bodies().empty()) {
                const auto now = Clock::now();
                peer.waiting_for_bodies.clear();
                peer.waiting_for_branch.reset();
                if (const auto& branch = slot.session->missing_branch()) {
                    queue_branch(*branch, slot.peer);
                    peer.waiting_for_branch = branch->id;
                    peer.due = deadline_after(now, std::max(refresh_, Clock::duration(RECOVERY_INTERVAL)), "run");
                } else if (failure) {
                    peer.due = deadline_after(now, peer.retry, "run");
                    peer.retry = next_retry(peer.retry);
                    peer.relay_ready = false;
                    peer.relay_records.clear();
                    peer.block_reported_tip.reset();
                    peer.block_acknowledged.reset();
                    peer.verified_until = {};
                } else {
                    peer.retry = retry_initial_;
                    peer.due = deadline_after(now, result.stop == SyncStop::complete ? refresh_ : limited_, "run");
                    if (!peer.sync_only && options_.discovery_port && result.stop == SyncStop::complete) {
                        peer.verified_until = deadline_after(now, ADDRESS_LIFETIME, "discovery");
                        if (peer.reported_by) peer.expires = peer.verified_until;
                        // Only completed synchronization makes an endpoint eligible for address requests.
                        if (peer.discover_due == Clock::time_point::max()) peer.discover_due = now;
                    }
                    // Do not interleave transaction offers into initial
                    // catch-up before a complete synchronization pass.
                    if (!peer.sync_only && result.stop == SyncStop::complete)
                        peer.block_reported_tip = slot.session->peer_tip();
                    if (!peer.sync_only && !peer.relay_ready && result.stop == SyncStop::complete) {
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
            if (reschedule && !failure && result.stop == SyncStop::complete && learned_cache_ && peer.reported_by)
                remember_learned(peer);
            if (callbacks_.sync_finished) callbacks_.sync_finished(std::move(outcome));
            if (reschedule && stopping()) return;
        }
    }
    void cache_failed(const Error& error) {
        learned_cache_.reset();
        if (callbacks_.discovery_cache_error) callbacks_.discovery_cache_error(error.what());
    }
    void restore_learned() {
        if (!options_.remember_discovered) return;
        std::uint64_t wall_time;
        try {
            wall_time = unix_time();
            const auto& chain = node_.chain();
            learned_cache_.emplace(node_.directory() / "learned-peers.dat", chain.params().network,
                                   chain.genesis_id(), *options_.discovery_port, wall_time);
        } catch (const Error& error) {
            cache_failed(error);
            return;
        }
        const auto now = Clock::now();
        for (const auto& record : learned_cache_->records()) {
            const auto seconds = LEARNED_CACHE_LIFETIME - (wall_time - record.confirmed_at);
            const auto lifetime = std::min(Clock::duration(ADDRESS_LIFETIME),
                Clock::duration(std::chrono::seconds(seconds)));
            admit_learned(record.endpoint, record.reported_by, now, deadline_after(now, lifetime, "discovery"));
        }
    }
    void remember_learned(const PeerState& peer) {
        try { learned_cache_->remember(peer.endpoint, *peer.reported_by, unix_time()); }
        catch (const Error& error) { cache_failed(error); }
    }
    void learn_peers(const PeerEndpoint& reporter, std::span<const PeerEndpoint> candidates) {
        const auto source = address_group(reporter);
        const auto now = Clock::now();
        const auto expires = deadline_after(now, ADDRESS_LIFETIME, "discovery");
        for (const auto& candidate : candidates) admit_learned(candidate, source, now, expires);
    }
    void admit_learned(const PeerEndpoint& candidate, const AddressGroup& source,
                       Clock::time_point now, Clock::time_point expires) {
        const auto target = address_group(candidate);
        if (target == source || std::ranges::find(options_.advertise, candidate) != options_.advertise.end() ||
            std::ranges::find(options_.listen, candidate) != options_.listen.end()) return;
        const auto live = [&](const PeerState& peer) { return peer.active || now < peer.expires; };
        std::size_t from_source = 0, at_target = 0;
        for (const auto& peer : peers_) {
            if (!live(peer)) continue;
            if (peer.reported_by == source) ++from_source;
            if (peer.group != target) continue;
            if (!peer.reported_by || peer.reported_by == source || peer.endpoint == candidate) return;
            ++at_target;
        }
        if (from_source >= MAX_FROM_REPORTER || at_target >= MAX_LEARNED_PER_DESTINATION) return;
        PeerState learned(candidate, now, retry_initial_);
        learned.reported_by = source;
        learned.expires = expires;
        const auto expired = std::ranges::find_if(peers_, [&](const PeerState& peer) { return !live(peer); });
        if (expired != peers_.end()) *expired = std::move(learned);
        else if (peers_.size() < options_.connect.size() + MAX_LEARNED_PEERS)
            peers_.push_back(std::move(learned));
    }
    Bytes peer_advertisement() {
        const auto now = Clock::now();
        auto peers = options_.advertise;
        peers.reserve(wire::MAX_PEER_RECORDS);
        for (std::size_t turn = 0; turn < peers_.size() && peers.size() < wire::MAX_PEER_RECORDS; ++turn) {
            const auto& peer = peers_[(next_advertised_ + turn) % peers_.size()];
            if (peer.sync_only || now >= peer.verified_until ||
                !discoverable(peer.endpoint, *options_.discovery_port)) continue;
            if (std::ranges::none_of(peers, [&](const auto& other) { return address_group(other) == peer.group; }))
                peers.push_back(peer.endpoint);
        }
        if (!peers_.empty()) next_advertised_ = (next_advertised_ + 1) % peers_.size();
        return encode_peers(peers);
    }
    Clock::time_point discovery_deadline(const PeerState& peer) const noexcept {
        if (peer.sync_only || !options_.discovery_port || discovery_active_ || !peer.relay_ready)
            return Clock::time_point::max();
        return std::max(peer.discover_due, next_discovery_);
    }
    bool learned_slot_available() const noexcept {
        // Keep one slot for configured routes even while none of them is due.
        // A silent learned peer can hold a session for its full lifetime.
        if (slots_ < 2 || options_.connect.empty()) return true;
        const auto learned = std::ranges::count_if(peers_, [](const PeerState& peer) {
            return peer.active && peer.reported_by.has_value();
        });
        return learned < static_cast<std::ptrdiff_t>(slots_ - 1);
    }
    bool can_start(const PeerState& peer, Clock::time_point now, bool allow_learned) const noexcept {
        if (peer.active || now >= peer.expires) return false;
        if (!peer.reported_by) return true;
        // Keep capacity available for other reporting and destination prefixes.
        return allow_learned && std::ranges::none_of(peers_, [&](const PeerState& other) {
            return other.active && (other.reported_by == peer.reported_by || other.group == peer.group);
        });
    }
    bool recovery_slot_available() const noexcept {
        // Preserve one slot for ordinary peer work when more than one exists.
        const auto limit = slots_ > 1 ? slots_ - 1 : slots_;
        const auto active = std::ranges::count_if(exchanges_, [](const Exchange& exchange) {
            return exchange.session->historical_request() != nullptr;
        });
        return active < static_cast<std::ptrdiff_t>(limit);
    }
    bool admit_recovery(Clock::time_point now, bool allow_learned) {
        if (now < next_recovery_ || !recovery_slot_available()) return false;
        const auto job = std::ranges::find_if(recoveries_, [&](const HistoryRecovery& value) {
            return value.ready(now);
        });
        if (job == recoveries_.end()) return false;
        for (std::size_t turn = 0; turn < peers_.size(); ++turn) {
            const auto index = (job->next_peer + turn) % peers_.size();
            auto& peer = peers_[index];
            if (!can_start(peer, now, allow_learned)) continue;
            const auto& chain = node_.chain();
            const OmittedBodyIdentity body{job->id, chain.entry(job->id).body_hash};
            const bool reuse = !peer.single_history_request && options_.sync.max_blocks > 1 &&
                std::ranges::any_of(recoveries_, [&](const HistoryRecovery& candidate) {
                    return candidate.id != job->id && candidate.ready(now);
                });
            auto session = std::make_unique<PeerExchange>(peer.endpoint, body, chain.params().network,
                chain.genesis_id(), options_.service, options_.sync, downloads_, reuse);
            exchanges_.push_back({index, std::move(session)});
            peer.active = true;
            job->next_peer = (index + 1) % peers_.size();
            job->provider = index;
            ++job->attempts;
            next_recovery_ = deadline_after(now, RECOVERY_INTERVAL, "block recovery");
            return true;
        }
        return false;
    }
    void admit_outbound() {
        if (outbound_.size() + exchanges_.size() >= slots_ || peers_.empty()) return;
        const auto now = Clock::now();
        const bool allow_learned = learned_slot_available();
        if (admit_recovery(now, allow_learned)) return;
        for (std::size_t turn = 0; turn < peers_.size(); ++turn) {
            const auto index = (first_candidate_ + turn) % peers_.size();
            auto& peer = peers_[index];
            if (!can_start(peer, now, allow_learned)) continue;
            const bool sync_due = now >= peer.due;
            const bool discovery_due = now >= discovery_deadline(peer);
            const bool exchange_allowed = !discovery_due && (!sync_due || peer.prefer_relay);
            const auto block = exchange_allowed && now >= peer.block_offer_due ?
                block_offer_candidate(peer) : std::nullopt;
            const auto candidate = exchange_allowed && !block ?
                relay_candidate(peer, now) : std::nullopt;
            if (discovery_due) {
                peer.discover_due = deadline_after(now, DISCOVERY_REFRESH, "discovery");
                next_discovery_ = deadline_after(now, DISCOVERY_INTERVAL, "discovery");
                const auto& chain = node_.chain();
                auto session = std::make_unique<PeerExchange>(peer.endpoint, *options_.discovery_port,
                    chain.params().network, chain.genesis_id(), options_.service);
                exchanges_.push_back({index, std::move(session)});
                discovery_active_ = true;
            } else if (block) {
                peer.block_offer_due = deadline_after(now, BLOCK_OFFER_INTERVAL, "block offer");
                exchanges_.push_back({index, std::make_unique<PeerExchange>(peer.endpoint, node_, *block,
                    options_.service)});
                peer.prefer_relay = false;
            } else if (candidate) {
                const auto* tx = node_.pending_transaction(*candidate);
                if (!tx) continue; // Never retain a borrowed transaction across a wait.
                peer.relay_records.try_emplace(*candidate, PeerState::RelayRecord{now, retry_initial_});
                // Cancellation (for example on a reorg) must not bypass the
                // attempt-rate floor even when no reply was received.
                peer.relay_due = deadline_after(now, RELAY_INTERVAL, "relay");
                const auto& chain = node_.chain();
                auto session = std::make_unique<PeerExchange>(peer.endpoint, *tx, *candidate,
                    chain.params().network, chain.genesis_id(), options_.service);
                exchanges_.push_back({index, std::move(session)});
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
        for (auto& exchange : exchanges_) {
            if (exchange.session->fd() < 0) continue;
            ready_.push_back({nullptr, nullptr, exchange.session.get(), events_.size()});
            events_.push_back({exchange.session->fd(), exchange.session->events(), 0});
        }
        if (ready_.empty()) first_peer_ = 0;
        else first_peer_ %= ready_.size();
    }
    int timeout() const {
        auto nearest = Clock::time_point::max();
        // If the listener was excluded solely by its rate allowance, wake to
        // register it again at the oldest attempt's expiry. Other descriptors
        // retain their ordinary readiness and deadline handling.
        if (!listeners_.empty() && accept_capacity() && !listener_events_[0])
            nearest = std::min(nearest, accept_rate_.ready_at());
        for (const auto& job : branches_)
            if (job.waiting_for_bodies.empty()) nearest = std::min(nearest, std::max(job.due, next_branch_recovery_));
        if (local_rpc_) nearest = std::min(nearest, local_rpc_->deadline());
        for (const auto& peer : inbound_) nearest = std::min(nearest, peer->deadline());
        for (const auto& peer : outbound_) nearest = std::min(nearest, peer.session->deadline());
        for (const auto& exchange : exchanges_) nearest = std::min(nearest, exchange.session->deadline());
        if (outbound_.size() + exchanges_.size() < slots_) {
            const auto now = Clock::now();
            const bool allow_learned = learned_slot_available();
            if (!recoveries_.empty() && recovery_slot_available() && std::ranges::any_of(peers_, [&](const PeerState& peer) {
                return can_start(peer, now, allow_learned);
            })) {
                for (const auto& job : recoveries_)
                    if (!job.provider) nearest = std::min(nearest, std::max(job.due, next_recovery_));
            }
            for (const auto& peer : peers_) {
                if (!can_start(peer, now, allow_learned)) continue;
                nearest = std::min({nearest, peer.due, relay_deadline(peer), discovery_deadline(peer)});
                if (block_offer_candidate(peer)) nearest = std::min(nearest, peer.block_offer_due);
            }
        }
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
            if (!accept_rate_.consume(Clock::now())) break;
            auto accepted = accept_socket(listeners_[index].socket.get(), listeners_[index].endpoint);
            if (accepted.would_block) { available[index] = false; continue; }
            if (accepted.socket.get() < 0) continue;
            if (max_connections_ != 0) ++accepted_;
            if (!accepted.remote) continue;
            if (!listeners_[index].endpoint.is_loopback() && !admits_source(*accepted.remote)) continue;
            inbound_.push_back(std::make_unique<InboundSession>(node_, std::move(accepted.socket),
                *accepted.remote, inbound_budget_, options_.service, downloads_, stop_,
                options_.discovery_port ? &advertise_ : nullptr));
        }
        first_listener_ = (first_listener_ + 1) % listeners_.size();
    }

    Node& node_;
    RunOptions options_;
    StopSignal* stop_;
    RunCallbacks callbacks_;
    std::size_t slots_;
    BufferBudget inbound_budget_;
    AcceptRate accept_rate_;
    BlockDownloads downloads_; // Outlives every session and its lease.
    Clock::duration refresh_;
    Clock::duration limited_;
    Clock::duration retry_initial_;
    Clock::duration retry_max_;
    std::size_t max_connections_;
    std::size_t accepted_ = 0;
    std::vector<Listener> listeners_;
    std::vector<PeerState> peers_;
    const AdvertisePeers advertise_ = [this] { return peer_advertisement(); };
    std::vector<std::unique_ptr<InboundSession>> inbound_;
    std::vector<Outbound> outbound_;
    std::vector<Exchange> exchanges_;
    std::vector<HistoryRecovery> recoveries_;
    Clock::time_point next_recovery_{};
    std::vector<BranchRecovery> branches_;
    Clock::time_point next_branch_recovery_{};
    std::vector<Hash> pending_ids_;
    Hash relay_tip_{};
    std::vector<pollfd> events_;
    std::vector<ReadyPeer> ready_;
    std::array<std::optional<std::size_t>, 2> listener_events_{};
    std::optional<LocalRpcRuntime> local_rpc_;
    std::optional<LearnedPeerCache> learned_cache_;
    std::optional<std::size_t> rpc_event_;
    std::size_t first_peer_ = 0;
    std::size_t first_listener_ = 0;
    std::size_t first_candidate_ = 0;
    std::size_t first_dial_ = 0;
    std::size_t next_advertised_ = 0;
    Clock::time_point next_discovery_{};
    bool discovery_active_ = false;
};
} // namespace

void run_runtime(Node& node, RunOptions options, StopSignal* stop, RunCallbacks callbacks,
                 std::size_t max_connections) {
    Runtime(node, std::move(options), stop, std::move(callbacks), max_connections).run();
}
} // namespace cupid::transport
