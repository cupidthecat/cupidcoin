// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_runtime.hpp"
#include <algorithm>
#include <poll.h>

namespace cupid::transport {
using namespace wire;

InboundSession::InboundSession(Node& node, Socket socket, PeerEndpoint endpoint,
                                 BufferBudget& budget, ServeLimits limits, BlockDownloads& downloads, StopSignal* stop,
                                 const AdvertisePeers* advertise)
    : node_(node), limits_(limits), stop_(stop), advertise_(advertise), network_(node.chain().params().network),
      genesis_(node.chain().genesis_id()),
      io_(std::move(socket), endpoint, budget, network_,
          checked_duration(limits.idle_timeout, "serve"),
          checked_duration(limits.max_lifetime, "serve")), download_(&downloads) {}

short InboundSession::events() const noexcept { return io_.has_output() ? POLLOUT : POLLIN; }

void InboundSession::receive(std::size_t& bytes_left, std::size_t& attempts_left) {
    switch (phase_) {
    case Phase::hello: io_.receive({HELLO}, bytes_left, attempts_left); break;
    case Phase::request:
        if (advertise_)
            io_.receive({GETHEADERS, TX, GETPEERS, OFFER_BLOCK, GET_BODY_BY_ID, GET_BODY_SESSION},
                        bytes_left, attempts_left);
        else
            io_.receive({GETHEADERS, TX, OFFER_BLOCK, GET_BODY_BY_ID, GET_BODY_SESSION},
                        bytes_left, attempts_left);
        break;
    case Phase::blocks: io_.receive({GETBLOCK, DONE}, bytes_left, attempts_left); break;
    case Phase::offered_body: io_.receive({BLOCK}, bytes_left, attempts_left); break;
    case Phase::history: io_.receive({GET_BODY_BY_ID}, bytes_left, attempts_left); break;
    case Phase::closing: throw Error("request after completed peer session");
    }
}
void InboundSession::send(std::size_t& bytes_left, std::size_t& attempts_left) {
    if (!io_.has_output()) return;
    io_.send(bytes_left, attempts_left);
    if (!io_.has_output() && phase_ == Phase::closing) stop();
}
void InboundSession::offer_page() {
    const auto locator = decode_locator(io_.incoming().bytes());
    const auto& chain = node_.chain();
    const auto anchor = std::find_if(locator.begin(), locator.end(),
                                    [&](const Hash& id) { return chain.is_active(id); });
    if (anchor == locator.end()) throw Error("no common active-chain locator");
    const auto height = chain.header(*anchor).height;
    const auto available = chain.tip_header().height - height;
    const auto count = std::min<std::uint64_t>(available, PAGE_HEADERS);
    io_.outgoing().reserve(PAGE_PREFIX_BYTES + static_cast<std::size_t>(count) * BLOCK_HEADER_BYTES);
    Bytes payload;
    put_hash(payload, *anchor);
    payload.push_back(available > count ? 1 : 0);
    put32(payload, static_cast<std::uint32_t>(count));
    for (std::size_t i = 0; i < count; ++i) {
        const auto id = chain.active_id(height + i + 1);
        const auto header = encode_header(chain.header(id));
        payload.insert(payload.end(), header.begin(), header.end());
        offered_[i] = id;
        available_[i] = true;
    }
    io_.queue(HEADERS, payload);
    phase_ = Phase::blocks;
}
void InboundSession::check_offer() {
    const auto header = decode_header(io_.incoming().bytes());
    io_.reset_input();
    const auto id = block_id(header);
    const auto& chain = node_.chain();
    phase_ = Phase::closing;
    if (chain.contains(id)) {
        io_.queue(ACK, id);
        return;
    }
    if (!chain.contains(header.previous) || !download_.available(id)) {
        io_.queue(DEFER_BLOCK, {});
        return;
    }
    validate_header(header, chain.validation_ancestry(header.previous), chain.params(), unix_time());
    if (!download_.try_acquire_offer(id)) {
        io_.queue(DEFER_BLOCK, {});
        return;
    }
    // Entitle the solicited body before asking the peer to send it.
    io_.incoming().reserve(MAX_BLOCK_BYTES);
    io_.queue(GETBLOCK, id);
    requested_ = id;
    phase_ = Phase::offered_body;
}
void InboundSession::accept_offered_body() {
    const auto bytes = io_.incoming().bytes();
    if (block_id(decode_header(bytes.first(BLOCK_HEADER_BYTES))) != requested_)
        throw Error("peer returned an unrequested block");
    const auto block = decode_block(bytes);
    io_.queue(ACK, requested_);
    if (stop_ && stop_->requested()) { stop(); return; }
    node_call_ = true;
    node_.accept_block(block);
    node_call_ = false;
    download_.release();
    phase_ = Phase::closing;
}
void InboundSession::dispatch() {
    io_.verify();
    if (stop_ && stop_->requested()) { stop(); return; }
    const auto type = io_.message_type();
    if (phase_ == Phase::hello) {
        const auto expected = greeting(network_, genesis_);
        check_greeting(type, io_.incoming().bytes(), expected);
        io_.queue(HELLO, expected);
        phase_ = Phase::request;
    } else if (type == GETHEADERS) {
        offer_page();
    } else if (type == OFFER_BLOCK) {
        check_offer();
        return;
    } else if (type == BLOCK) {
        accept_offered_body();
    } else if (type == GETPEERS) {
        io_.queue(PEERS, (*advertise_)());
        phase_ = Phase::closing;
    } else if (type == TX) {
        // The ACK is admitted and fully prepared before submission can succeed.
        io_.outgoing().reserve(HASH_BYTES);
        const auto tx = decode_transaction(io_.incoming().bytes());
        const auto id = transaction_id(tx);
        io_.queue(ACK, id);
        if (stop_ && stop_->requested()) { stop(); return; }
        node_call_ = true;
        const auto submitted = node_.submit(tx);
        node_call_ = false;
        if (submitted != id) throw Error("transaction acknowledgement identity changed");
        phase_ = Phase::closing;
    } else if (type == DONE) {
        stop();
    } else if (type == GET_BODY_BY_ID || type == GET_BODY_SESSION) {
        const bool session = type == GET_BODY_SESSION || phase_ == Phase::history;
        if (type == GET_BODY_SESSION) set_tcp_nodelay(io_.fd());
        const auto id = get_hash(io_.incoming().bytes());
        node_call_ = true;
        const bool known = node_.chain().contains(id);
        node_call_ = false;
        if (known) {
            // The same credit and verified body read used for page requests.
            io_.outgoing().reserve(MAX_BLOCK_BYTES);
            node_call_ = true;
            try {
                const auto payload = encode_block(node_.block(id));
                node_call_ = false;
                io_.queue(BLOCK, payload);
            } catch (const BlockBodyUnavailable&) {
                node_call_ = false;
                io_.queue(BODY_UNAVAILABLE, id);
            }
        } else {
            io_.queue(BODY_UNAVAILABLE, id);
        }
        phase_ = session && ++history_requests_ < MAX_BODY_SESSION_REQUESTS ? Phase::history : Phase::closing;
    } else if (type == GETBLOCK) {
        const auto id = get_hash(io_.incoming().bytes());
        std::size_t index = 0;
        while (index < PAGE_HEADERS && (!available_[index] || offered_[index] != id)) ++index;
        if (index == PAGE_HEADERS) throw Error("block was not offered or was already requested");
        // Reserve the maximum before an owned disk read. Only the exact encoded
        // array survives; the offer set remains stable through another peer's reorg.
        io_.outgoing().reserve(MAX_BLOCK_BYTES);
        node_call_ = true;
        const auto payload = encode_block(node_.block(id));
        node_call_ = false;
        io_.queue(BLOCK, payload);
        available_[index] = false;
    } else throw Error("unsupported peer request");
    io_.reset_input();
}
void InboundSession::reject() {
    download_.release();
    io_.clear();
    phase_ = Phase::closing;
    try { io_.queue(FAILURE, {}); }
    catch (const Error&) { stop(); }
}
void InboundSession::service(short events) {
    if ((events & POLLNVAL) != 0) { stop(); return; }
    std::size_t bytes_left = limits_.max_io_bytes_per_peer;
    std::size_t attempts_left = IO_ATTEMPTS_PER_ROUND;
    try {
        send(bytes_left, attempts_left);
        if (stopped_ || io_.has_output()) return;
        // Read buffered final bytes even when POLLHUP accompanies readiness.
        receive(bytes_left, attempts_left);
        if (io_.complete()) {
            dispatch();
            if (stop_ && stop_->requested()) return;
            if (!stopped_) send(bytes_left, attempts_left);
        }
    } catch (const PeerClosed&) {
        if (phase_ == Phase::history) stop();
        else reject();
    } catch (const NoBufferCredit&) {
        stop();
    } catch (const Error& error) {
        const auto failure = std::current_exception();
        const bool node_failure = std::exchange(node_call_, false);
        try { (void)node_.chain(); }
        catch (...) { std::rethrow_exception(failure); }
        if (node_failure) {
            const auto* unavailable = dynamic_cast<const BlockBodyUnavailable*>(&error);
            if (unavailable) {
                if (phase_ == Phase::offered_body) {
                    missing_bodies_ = unavailable->recovery;
                    if (missing_bodies_.empty()) missing_bodies_.push_back(unavailable->id);
                }
            } else if (const auto* branch = dynamic_cast<const BranchStateUnavailable*>(&error)) {
                if (phase_ == Phase::offered_body)
                    missing_branch_ = BranchRecoveryRequest{branch->id, branch->replay_through};
            } else {
                node_failure_ = failure;
            }
        }
        if (stop_ && stop_->requested()) { stop(); return; }
        reject();
    }
}
} // namespace cupid::transport

namespace cupid {
void serve(Node& node, const PeerEndpoint& endpoint, std::size_t max_connections, ServeLimits limits) {
    transport::validate_service_limits(limits);
    RunOptions options;
    options.listen.push_back(endpoint);
    options.service = limits;
    transport::run_runtime(node, std::move(options), nullptr, {}, max_connections);
}
void serve(Node& node, std::uint16_t port, std::size_t max_connections, ServeLimits limits) {
    serve(node, PeerEndpoint::loopback(port), max_connections, limits);
}
} // namespace cupid
