// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_sync.hpp"
#include "network_endpoint.hpp"
#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <limits>
#include <poll.h>
#include <sys/socket.h>

namespace cupid::transport {
using namespace wire;

Clock::time_point sync_deadline(const SyncLimits& limits) {
    if (limits.max_duration < std::chrono::milliseconds::zero() ||
        limits.max_duration > std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max()))
        throw Error("sync duration is outside the supported range");
    const auto duration = std::chrono::duration_cast<Clock::duration>(limits.max_duration);
    return deadline_after(Clock::now(), duration, "sync");
}
void SyncBudget::check_time() const {
    if (Clock::now() >= deadline_) throw LimitReached{SyncStop::time_limit};
}
void SyncBudget::begin_page() const {
    check_time();
    if (blocks_ == limits_.max_blocks) throw LimitReached{SyncStop::block_limit};
    if (bytes_ == limits_.max_bytes) throw LimitReached{SyncStop::byte_limit};
}
void SyncBudget::begin_block() {
    check_time();
    if (blocks_ == limits_.max_blocks) throw LimitReached{SyncStop::block_limit};
    ++blocks_;
}
void SyncBudget::charge(std::size_t bytes) {
    check_time();
    if (bytes > limits_.max_bytes - bytes_) throw LimitReached{SyncStop::byte_limit};
    bytes_ += bytes;
}

namespace {
std::vector<Hash> make_locator(const Chain& chain, const std::optional<Hash>& cursor, bool repeated) {
    std::vector<Hash> result;
    auto add = [&](const Hash& id) {
        if (std::find(result.begin(), result.end(), id) == result.end()) result.push_back(id);
    };
    if (repeated && cursor && chain.contains(*cursor)) add(*cursor);
    add(chain.tip());
    // The one-shot driver preserves its original restart hint and wire lengths.
    if (!repeated && chain.arrival_count() != 0) add(chain.arrival_id(chain.arrival_count() - 1));
    auto height = chain.tip_header().height;
    std::uint64_t step = 1;
    while (height != 0) {
        height -= std::min(height, step);
        add(chain.active_id(height));
        if (result.size() >= 10 && step <= std::numeric_limits<std::uint64_t>::max() / 2) step *= 2;
    }
    if (result.size() > MAX_LOCATORS) throw Error("block locator exceeds limit");
    return result;
}
HeaderPage decode_page(std::span<const Byte> payload) {
    if (!valid_message_size(HEADERS, payload.size())) throw Error("invalid header page length");
    HeaderPage page;
    page.anchor = get_hash(payload.first(HASH_BYTES));
    const Byte flag = payload[HASH_BYTES];
    if (flag > 1) throw Error("invalid header page continuation flag");
    page.more = flag == 1;
    const auto count = get32(payload.subspan(HASH_BYTES + 1));
    payload = payload.subspan(PAGE_PREFIX_BYTES);
    if (count != payload.size() / BLOCK_HEADER_BYTES || (page.more && count != PAGE_HEADERS))
        throw Error("invalid header page count");
    page.headers.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        page.headers.push_back(decode_header(payload.first(BLOCK_HEADER_BYTES)));
        payload = payload.subspan(BLOCK_HEADER_BYTES);
    }
    return page;
}
void check_page(const Chain& chain, const HeaderPage& page, const std::vector<Hash>& locator) {
    if (std::find(locator.begin(), locator.end(), page.anchor) == locator.end() ||
        !chain.contains(page.anchor)) throw Error("header page anchor was not offered");
    auto ancestry = chain.validation_ancestry(page.anchor);
    const auto& params = chain.params();
    if (params.uses_interval_retarget() && params.retarget_interval >= 2) {
        const auto distance = params.retarget_interval - ancestry.back().height % params.retarget_interval;
        if (distance <= page.headers.size()) {
            const auto needed = params.retarget_interval - (distance - 1);
            if (needed > ancestry.size()) {
                std::reverse(ancestry.begin(), ancestry.end());
                while (ancestry.size() < needed && ancestry.back().height != 0)
                    ancestry.push_back(chain.header(ancestry.back().previous));
                std::reverse(ancestry.begin(), ancestry.end());
            }
        }
    }
    const auto now = unix_time();
    for (const auto& header : page.headers) {
        validate_header(header, ancestry, params, now);
        ancestry.push_back(header);
    }
}
} // namespace

SyncSession::SyncSession(Node& node, PeerEndpoint endpoint, SyncLimits limits,
                         ServeLimits service, std::optional<Hash> cursor, bool repeated, StopSignal* stop,
                         BlockDownloads* downloads)
    : node_(node), endpoint_(endpoint), service_(service), repeated_(repeated), stop_(stop), budget_(limits),
      download_(downloads),
      stage_losing_(limits.stage_losing_forks && !repeated && !stop && !downloads),
      memory_(OUTBOUND_SLOT_BYTES + (stage_losing_ ? STAGED_SYNC_BYTES : 0)),
      idle_(checked_duration(service.idle_timeout, "peer")),
      lifetime_(checked_duration(service.max_lifetime, "peer")) {
    endpoint_.require_peer();
    try { initialize(cursor); }
    catch (const LimitReached& reached) { stop_at_limit(reached.reason); }
    catch (const Error&) { fail(); }
}
void SyncSession::initialize(std::optional<Hash> cursor) {
    budget_.begin_page();
    const auto& chain = node_.chain();
    network_ = chain.params().network;
    genesis_ = chain.genesis_id();
    if (cursor && chain.contains(*cursor)) cursor_ = cursor;
    locator_ = make_locator(chain, cursor_, repeated_);
    new_connection();
}
void SyncSession::new_connection() {
    const auto now = Clock::now();
    connect_deadline_ = std::min(deadline_after(now, std::chrono::seconds(5), "peer"), budget_.deadline());
    next_dial_ = now;
    refused_ = false;
    phase_ = Phase::waiting;
}
void SyncSession::finish(SyncStop reason) noexcept {
    result_.stop = reason;
    result_.charged_bytes = budget_.charged_bytes();
    finished_ = true;
    download_.release();
    if (io_) io_->clear();
    clear_staged();
}
void SyncSession::fail() {
    auto failure = std::current_exception();
    download_.release();
    bool node_failure = std::exchange(node_call_, false);
    if (!node_failure && staged_count_ != 0) {
        // A peer may disconnect, send a malformed next frame, or fail a
        // transfer after earlier complete bodies arrived. Preserve their
        // ordinary acceptance before reporting the transport error. If the
        // prefix itself fails, report its earlier Node failure instead.
        try { flush_staged(); }
        catch (const Error&) {
            failure = std::current_exception();
            node_failure = std::exchange(node_call_, false);
        }
    }
    // No peer may continue using an unavailable store. Preserve the triggering
    // exception, including a typed lookup error, when unwinding the owner.
    try { (void)node_.chain(); }
    catch (...) { std::rethrow_exception(failure); }
    if (node_failure) {
        try { std::rethrow_exception(failure); }
        catch (const BlockBodyUnavailable& unavailable) {
            missing_bodies_ = unavailable.recovery;
            if (missing_bodies_.empty()) missing_bodies_.push_back(unavailable.id);
        } catch (const BranchStateUnavailable& unavailable) {
            missing_branch_ = BranchRecoveryRequest{unavailable.id, unavailable.replay_through};
        } catch (const Error&) {
            node_failure_ = failure;
        }
    }
    failure_ = failure;
    finish(SyncStop::complete);
}
void SyncSession::stop_at_limit(SyncStop reason) {
    // Completed queued bodies were admitted within the operation allowances.
    // Finish that bounded unit without requesting any additional body.
    try {
        flush_staged();
        finish(reason);
    } catch (const Error&) { fail(); }
}
void SyncSession::poll_failure(int error) {
    try { endpoint_error("poll peer data from", endpoint_, error); }
    catch (const Error&) { fail(); }
}
void SyncSession::check_deadlines() {
    budget_.check_time();
    if (io_) io_->check_deadline();
    else if (Clock::now() >= connect_deadline_) {
        if (refused_) throw Error("no CupidCoin peer is listening at " + endpoint_.to_string());
        throw Error("peer connection timed out: " + endpoint_.to_string());
    }
}
void SyncSession::maintain() {
    if (finished_) return;
    try {
        flush_due();
        if (retire_connecting_) { connecting_.reset(); retire_connecting_ = false; }
        if (phase_ == Phase::next_page) {
            io_.reset();
            budget_.begin_page();
            locator_.clear();
            locator_.push_back(block_id(page_.headers.back()));
            page_.headers.clear();
            new_connection();
        }
        check_deadlines();
        if (phase_ == Phase::body_wait && download_.available(requested_) &&
            (!stop_ || !stop_->requested())) next_body();
    } catch (const LimitReached& reached) { stop_at_limit(reached.reason); }
      catch (const NoBufferCredit&) {
        try { throw Error("outbound frame credit exhausted: " + endpoint_.to_string()); }
        catch (const Error&) { fail(); }
    } catch (const Error&) { fail(); }
}
bool SyncSession::dial_ready() const noexcept {
    return !finished_ && phase_ == Phase::waiting && Clock::now() >= next_dial_;
}
void SyncSession::connect_failure(int failure) {
    if (repeated_ || failure != ECONNREFUSED || !endpoint_.is_loopback())
        endpoint_error("connect peer", endpoint_, failure);
    refused_ = true;
    retire_connecting_ = true;
    next_dial_ = std::min(connect_deadline_, deadline_after(Clock::now(), std::chrono::milliseconds(10), "peer"));
    phase_ = Phase::waiting;
}
void SyncSession::connected() {
    budget_.check_time();
    io_ = std::make_unique<FrameIO>(std::move(connecting_), endpoint_, memory_, network_, idle_,
                                   lifetime_, &budget_, !repeated_);
    const auto hello = greeting(network_, genesis_);
    io_->queue(HELLO, hello);
    phase_ = Phase::send_hello;
}
void SyncSession::dial() {
    if (!dial_ready()) return;
    try {
        check_deadlines();
        connecting_.reset();
        retire_connecting_ = false;
        connecting_ = Socket(::socket(socket_family(endpoint_), SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (connecting_.get() < 0) endpoint_error("create client socket for", endpoint_, errno);
        const auto flags = ::fcntl(connecting_.get(), F_GETFL, 0);
        if (flags < 0 || ::fcntl(connecting_.get(), F_SETFL, flags | O_NONBLOCK) != 0)
            endpoint_error("set nonblocking connect for", endpoint_, errno);
        const auto target = native_endpoint(endpoint_);
        if (::connect(connecting_.get(), reinterpret_cast<const sockaddr*>(&target.address), target.size) == 0)
            connected();
        else if (errno == EINPROGRESS) phase_ = Phase::connecting;
        else connect_failure(errno);
    } catch (const LimitReached& reached) { stop_at_limit(reached.reason); }
      catch (const Error&) { fail(); }
}
int SyncSession::fd() const noexcept {
    if (finished_ || phase_ == Phase::waiting || phase_ == Phase::next_page || phase_ == Phase::body_wait)
        return -1;
    return io_ ? io_->fd() : connecting_.get();
}
short SyncSession::events() const noexcept {
    if (phase_ == Phase::connecting || (io_ && io_->has_output())) return POLLOUT;
    return POLLIN;
}
Clock::time_point SyncSession::deadline() const noexcept {
    if (finished_) return Clock::time_point::max();
    if (phase_ == Phase::next_page) return Clock::now();
    // Another session may release its claim after our maintain turn. Wake the
    // owner once to recheck the chain, without polling an idle waiting socket.
    if (phase_ == Phase::body_wait && download_.available(requested_)) return Clock::now();
    if (io_) return std::min(io_->deadline(), staged_deadline_);
    auto value = std::min(connect_deadline_, budget_.deadline());
    if (phase_ == Phase::waiting) value = std::min(value, next_dial_);
    return value;
}
void SyncSession::sent() {
    if (phase_ == Phase::send_done) {
        if (page_.more) phase_ = Phase::next_page;
        else finish(SyncStop::complete);
        return;
    }
    if (phase_ == Phase::send_hello) phase_ = Phase::hello;
    else if (phase_ == Phase::send_locator) phase_ = Phase::page;
    else if (phase_ == Phase::send_request) phase_ = Phase::block;
    else throw Error("invalid sync send state");
    // Charge the input header at logical receive entry, including a later stall.
    io_->start_receive();
}
void SyncSession::next_body() {
    while (body_index_ < page_.headers.size()) {
        const auto id = block_id(page_.headers[body_index_]);
        if (node_.chain().contains(id)) {
            flush_staged();
            cursor_ = id;
            ++body_index_;
            continue;
        }
        requested_ = id;
        if (!download_.try_acquire(id)) {
            phase_ = Phase::body_wait;
            return;
        }
        budget_.begin_block();
        // This is memory credit, not an operation-byte charge. The request can
        // coexist with the full response entitlement without waiting on a peer.
        io_->incoming().reserve(MAX_BLOCK_BYTES);
        io_->queue(GETBLOCK, id);
        phase_ = Phase::send_request;
        return;
    }
    flush_staged();
    budget_.check_time();
    if (!page_.more) peer_tip_ = page_.headers.empty() ? page_.anchor : *cursor_;
    io_->queue(DONE, {});
    phase_ = Phase::send_done;
}
void SyncSession::accept_single(const Block& block, const Hash& id) {
    node_call_ = true;
    const auto change = node_.accept_block(block);
    if (change.added) ++result_.new_blocks;
    cursor_ = id;
    node_call_ = false;
}
void SyncSession::clear_staged() noexcept {
    for (std::size_t i = 0; i < staged_count_; ++i) staged_[i].reset();
    staged_count_ = 0;
    staged_bytes_ = 0;
    staged_work_ = {};
    staged_deadline_ = Clock::time_point::max();
}
void SyncSession::flush_staged() {
    if (staged_count_ == 0) return;
    node_call_ = true;
    std::vector<Block> blocks;
    blocks.reserve(staged_count_);
    for (std::size_t i = 0; i < staged_count_; ++i)
        blocks.push_back(decode_block(staged_[i]->bytes()));
    const auto accepted = blocks.size() > 1 ? node_.try_accept_losing_batch(blocks) : 0;
    if (accepted != 0) {
        result_.new_blocks += accepted;
        cursor_ = staged_ids_[staged_count_ - 1];
    } else {
        // Only a declined or definitely consensus-invalid atomic attempt
        // permits this path. Commit each valid prefix block, reconsider
        // policy on a winner, and stop at the first ordinary rejection.
        for (std::size_t i = 0; i < blocks.size(); ++i) accept_single(blocks[i], staged_ids_[i]);
    }
    node_call_ = false;
    clear_staged();
}
void SyncSession::flush_due() {
    if (staged_count_ != 0 && Clock::now() >= staged_deadline_) flush_staged();
}
bool SyncSession::stage_body(const Block& block) {
    if (!stage_losing_) return false;
    const auto bytes = io_->incoming().bytes();
    if (bytes.size() > STAGED_SYNC_BYTES) return false;
    if (bytes.size() > STAGED_SYNC_BYTES - staged_bytes_) {
        flush_staged();
        budget_.check_time();
    }
    node_call_ = true;
    const auto work = [&]() -> std::optional<Work> {
        const auto& chain = node_.chain();
        if (chain.contains(requested_)) return std::nullopt;
        const auto& previous = block.header.previous;
        // The page was checked for contiguous ancestry. The queued parent has
        // not been published yet; otherwise require an accepted parent.
        if (staged_count_ == 0 && (!chain.contains(previous) || previous == chain.tip()))
            return std::nullopt;
        if (staged_count_ != 0 && previous != staged_ids_[staged_count_ - 1])
            return std::nullopt;
        const auto candidate = add_work(staged_count_ == 0 ? chain.entry(previous).work : staged_work_,
                                        block_work(block.header.bits));
        if (candidate > chain.work()) return std::nullopt;
        return candidate;
    }();
    node_call_ = false;
    if (!work) return false;
    if (staged_count_ == 0)
        staged_deadline_ = deadline_after(Clock::now(), STAGED_SYNC_DWELL, "staged sync");
    auto& retained = staged_[staged_count_];
    retained.emplace(memory_);
    try {
        retained->reserve(bytes.size());
        retained->assign(bytes);
    } catch (...) {
        retained.reset();
        throw;
    }
    staged_ids_[staged_count_++] = requested_;
    staged_bytes_ += bytes.size();
    staged_work_ = *work;
    return true;
}
void SyncSession::dispatch() {
    io_->verify();
    if (stop_ && stop_->requested()) return;
    if (phase_ == Phase::hello) {
        const auto expected = greeting(network_, genesis_);
        check_greeting(io_->message_type(), io_->incoming().bytes(), expected);
        io_->reset_input();
        io_->queue(GETHEADERS, encode_locator(locator_));
        phase_ = Phase::send_locator;
    } else if (phase_ == Phase::page) {
        auto page = decode_page(io_->incoming().bytes());
        budget_.check_time();
        check_page(node_.chain(), page, locator_);
        budget_.check_time();
        page_ = std::move(page);
        body_index_ = 0;
        io_->reset_input();
        if (stop_ && stop_->requested()) return;
        next_body();
    } else if (phase_ == Phase::block) {
        const auto block = decode_block(io_->incoming().bytes());
        if (block_id(block.header) != requested_) throw Error("peer returned an unrequested block");
        budget_.check_time();
        if (stop_ && stop_->requested()) return;
        // Even if another session accepted this header while the body arrived,
        // Node must check its canonical identity. Do not replace this with contains.
        if (!stage_body(block)) {
            flush_staged();
            budget_.check_time();
            accept_single(block, requested_);
        }
        download_.release();
        ++body_index_;
        io_->reset_input();
        if (staged_count_ == STAGED_SYNC_BLOCKS) flush_staged();
        budget_.check_time();
        if (stop_ && stop_->requested()) return;
        next_body();
    } else throw Error("invalid sync receive state");
}
void SyncSession::service(short events) {
    if (finished_ || phase_ == Phase::next_page || phase_ == Phase::waiting || phase_ == Phase::body_wait) return;
    try {
        flush_due();
        check_deadlines();
        if ((events & POLLNVAL) != 0) throw Error("invalid peer descriptor: " + endpoint_.to_string());
        if (phase_ == Phase::connecting) {
            int failure = 0;
            socklen_t size = sizeof(failure);
            if (::getsockopt(connecting_.get(), SOL_SOCKET, SO_ERROR, &failure, &size) != 0)
                endpoint_error("check peer connection to", endpoint_, errno);
            if (failure != 0) { connect_failure(failure); return; }
            connected();
        }
        std::size_t bytes_left = service_.max_io_bytes_per_peer;
        std::size_t attempts_left = IO_ATTEMPTS_PER_ROUND;
        if (io_->has_output()) {
            io_->send(bytes_left, attempts_left);
            if (io_->has_output()) return;
            sent();
        }
        if (finished_ || phase_ == Phase::next_page) return;
        if (phase_ == Phase::hello) io_->receive({HELLO}, bytes_left, attempts_left);
        else if (phase_ == Phase::page) io_->receive({HEADERS}, bytes_left, attempts_left);
        else if (phase_ == Phase::block) io_->receive({BLOCK}, bytes_left, attempts_left);
        else throw Error("invalid sync I/O state");
        if (io_->complete()) {
            dispatch();
            if (stop_ && stop_->requested()) return;
            if (io_->has_output()) {
                io_->send(bytes_left, attempts_left);
                if (!io_->has_output()) sent();
            }
        }
    } catch (const LimitReached& reached) { stop_at_limit(reached.reason); }
      catch (const NoBufferCredit&) {
        try { throw Error("outbound frame credit exhausted: " + endpoint_.to_string()); }
        catch (const Error&) { fail(); }
    } catch (const Error&) { fail(); }
}
} // namespace cupid::transport
