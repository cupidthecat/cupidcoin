// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_download_support.hpp"
#include <cstdio>

namespace {
using namespace download_test;
const auto params = parameters();
const auto genesis = genesis_block(params);

void offer(int fd, std::span<const Block> blocks, Event* before_page = nullptr) {
    server_hello(fd, params);
    const auto offered = request_locator(fd);
    require(std::find(offered.begin(), offered.end(), id(genesis)) != offered.end(),
            "scripted page anchor was offered by the requester");
    if (before_page) require(before_page->wait(), "competing page follows the first body request");
    send_all(fd, frame(HEADERS, page(id(genesis), blocks)));
}
void requested(int fd, const Block& value) {
    require(get_hash(expect(fd, GETBLOCK)) == id(value), "peer requests exactly the expected block body");
}
void done(int fd) { require(expect(fd, DONE).empty(), "completed download ends with empty DONE"); }
std::size_t page_bytes(std::span<const Block> blocks) {
    return 2 * (FRAME_BYTES + hello(params).size()) + FRAME_BYTES + 4 + HASH_BYTES +
        FRAME_BYTES + page(id(genesis), blocks).size() + FRAME_BYTES;
}
std::size_t body_bytes(const Block& value) {
    return FRAME_BYTES + HASH_BYTES + FRAME_BYTES + encode_block(value).size();
}
RunOptions configuration(std::initializer_list<PeerEndpoint> peers) {
    auto value = options();
    value.connect = peers;
    value.max_outbound = peers.size();
    value.service.max_buffer_bytes = peers.size() * SLOT_BYTES;
    value.sync.max_blocks = 1;
    value.retry_initial = value.retry_max = 30s;
    value.limit_interval = 30s;
    return value;
}
void drive(Node& node, RunOptions options, RunControl& control, RunCallbacks callbacks,
           Threads& peers, Probe& probe) {
    std::exception_ptr failure;
    {
        Scope scope(probe);
        try { run_peers(node, std::move(options), control, std::move(callbacks)); }
        catch (...) { failure = std::current_exception(); }
    }
    peers.cancel();
    std::exception_ptr peer_failure;
    try { peers.finish(); }
    catch (...) { peer_failure = std::current_exception(); }
    probe.check_closed();
    if (failure) std::rethrow_exception(failure);
    if (peer_failure) std::rethrow_exception(peer_failure);
}

void duplicate_body(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const auto first = block(genesis.header, key.owner(), params, 100);
    const auto second = block(first.header, key.owner(), params, 101);
    const std::array<Block, 2> both{first, second};
    Listener owner("127.0.0.1"), waiter("127.0.0.1");
    auto settings = configuration({owner.named(), waiter.named()});
    settings.sync.max_bytes = page_bytes(both) + body_bytes(second);
    RunControl control;
    Probe probe; probe.waiter_port = waiter.port();
    Event claimed;
    Threads peers([&] { claimed.set(); probe.waiting.set(); control.request_stop(); });
    peers.add([&] {
        auto socket = owner.accept();
        offer(socket.get(), std::span<const Block>(both).first(1));
        requested(socket.get(), both[0]); claimed.set();
        require(probe.waiting.wait(), "owner withholds its body until the competing page is processed");
        send_all(socket.get(), frame(BLOCK, encode_block(both[0])));
        done(socket.get());
    });
    peers.add([&] {
        auto socket = waiter.accept(); offer(socket.get(), both, &claimed);
        requested(socket.get(), second);
        send_all(socket.get(), frame(BLOCK, encode_block(second)));
        done(socket.get());
    });
    std::optional<SyncResult> first_result, second_result;
    drive(node, settings, control, {{}, [&](PeerSyncOutcome outcome) {
        const auto value = result(outcome);
        if (outcome.endpoint == owner.named()) first_result = value;
        else { require(outcome.endpoint == waiter.named(), "outcome identifies its configured peer"); second_result = value; }
        if (first_result && second_result) control.request_stop();
    }}, peers, probe);
    probe.check_wait();
    require(first_result && second_result && first_result->new_blocks == 1 && second_result->new_blocks == 1 &&
                first_result->stop == SyncStop::complete && second_result->stop == SyncStop::complete,
            "waiting leaves a one-block allowance available for the next unknown block");
    require(first_result->charged_bytes == page_bytes(std::span<const Block>(both).first(1)) + body_bytes(both[0]) &&
                second_result->charged_bytes == settings.sync.max_bytes,
            "waiter charges only its handshake, page, unique request, unique body and DONE");
    require(node.chain().tip() == id(second) && node.chain().arrival_order().size() == 2,
            "two overlapping pages publish both blocks without duplicate body transfers");
    node.verify();
}

enum class Failure { disconnect, invalid_body };
void failed_owner(const std::filesystem::path& directory, const KeyPair& key, Failure mode) {
    Node node(directory, params);
    const std::array<Block, 1> chain{block(genesis.header, key.owner(), params, 200)};
    Listener owner("127.0.0.1"), waiter("127.0.0.1");
    auto settings = configuration({owner.named(), waiter.named()});
    settings.sync.max_bytes = page_bytes(chain) + body_bytes(chain[0]);
    RunControl control;
    Probe probe; probe.waiter_port = waiter.port();
    Event claimed;
    Threads peers([&] { claimed.set(); probe.waiting.set(); control.request_stop(); });
    peers.add([&] {
        auto socket = owner.accept(); offer(socket.get(), chain);
        requested(socket.get(), chain[0]); claimed.set();
        require(probe.waiting.wait(), "failing owner retains the claim until the other page is waiting");
        if (mode == Failure::disconnect) socket.reset();
        else {
            auto invalid = chain[0];
            --invalid.transactions[0].outputs[0].amount;
            send_all(socket.get(), frame(BLOCK, encode_block(invalid)));
            require(!receive_or_close(socket.get()), "invalid committed body closes the owner's pass");
        }
    });
    peers.add([&] {
        auto socket = waiter.accept(); offer(socket.get(), chain, &claimed);
        requested(socket.get(), chain[0]);
        send_all(socket.get(), frame(BLOCK, encode_block(chain[0])));
        done(socket.get());
    });
    std::size_t failures = 0;
    std::optional<SyncResult> recovered;
    drive(node, settings, control, {{}, [&](PeerSyncOutcome outcome) {
        if (outcome.endpoint == owner.named()) {
            const auto error = error_text(outcome);
            if (mode == Failure::invalid_body)
                require(error.find("commitment") != std::string::npos,
                        "invalid body is rejected by independent block validation");
            ++failures;
        } else {
            require(outcome.endpoint == waiter.named(), "recovery uses the waiting peer");
            recovered = result(outcome);
        }
        if (failures == 1 && recovered) control.request_stop();
    }}, peers, probe);
    probe.check_wait();
    require(failures == 1 && recovered && recovered->new_blocks == 1 && recovered->stop == SyncStop::complete &&
                recovered->charged_bytes == settings.sync.max_bytes,
            "failed owner releases its claim without consuming the waiter's block or byte allowance");
    require(node.chain().tip() == id(chain[0]) && node.chain().arrival_order().size() == 1,
            "failover publishes only the independently valid requested body");
    node.verify();
}

void unrelated_progress(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const std::array<Block, 1> shared{block(genesis.header, key.owner(), params, 300)};
    const std::array<Block, 1> other{block(genesis.header, key.owner(), params, 301)};
    Listener owner("127.0.0.1"), waiter("127.0.0.1"), independent("127.0.0.1");
    auto settings = configuration({owner.named(), waiter.named(), independent.named()});
    RunControl control;
    Probe probe; probe.waiter_port = waiter.port();
    Event claimed, progressed;
    Threads peers([&] { claimed.set(); probe.waiting.set(); progressed.set(); control.request_stop(); });
    peers.add([&] {
        auto socket = owner.accept(); offer(socket.get(), shared);
        requested(socket.get(), shared[0]); claimed.set();
        require(progressed.wait(), "unrelated peer finishes while the shared body is still held");
        send_all(socket.get(), frame(BLOCK, encode_block(shared[0])));
        done(socket.get());
    });
    peers.add([&] {
        auto socket = waiter.accept(); offer(socket.get(), shared, &claimed);
        done(socket.get());
    });
    peers.add([&] {
        auto socket = independent.accept();
        offer(socket.get(), other, &probe.waiting);
        requested(socket.get(), other[0]);
        send_all(socket.get(), frame(BLOCK, encode_block(other[0])));
        done(socket.get());
    });
    std::size_t completed = 0, additions = 0;
    std::optional<SyncResult> waiting_result;
    drive(node, settings, control, {{}, [&](PeerSyncOutcome outcome) {
        const auto value = result(outcome);
        require(value.stop == SyncStop::complete, "independent peers complete their finite header pages");
        additions += value.new_blocks;
        if (outcome.endpoint == independent.named()) progressed.set();
        if (outcome.endpoint == waiter.named()) waiting_result = value;
        if (++completed == 3) control.request_stop();
    }}, peers, probe);
    probe.check_wait();
    require(completed == 3 && additions == 2 && waiting_result && waiting_result->new_blocks == 0 &&
                waiting_result->charged_bytes == page_bytes(shared),
            "waiting for a shared body adds no GETBLOCK or body-frame reservation");
    require(node.chain().contains(id(shared[0])) && node.chain().tip() == id(other[0]),
            "unrelated validation progresses before the owner releases its shared block");
    node.verify();
}

void shutdown_waiters(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const std::array<Block, 1> chain{block(genesis.header, key.owner(), params, 400)};
    Listener owner("127.0.0.1"), waiter("127.0.0.1");
    auto settings = configuration({owner.named(), waiter.named()});
    RunControl control;
    Probe probe; probe.waiter_port = waiter.port();
    Event claimed;
    Threads peers([&] { claimed.set(); probe.waiting.set(); control.request_stop(); });
    peers.add([&] {
        auto socket = owner.accept(); offer(socket.get(), chain);
        requested(socket.get(), chain[0]); claimed.set();
        require(!receive_or_close(socket.get()), "shutdown closes the owner without fabricating completion");
    });
    peers.add([&] {
        auto socket = waiter.accept(); offer(socket.get(), chain, &claimed);
        require(probe.waiting.wait(), "shutdown waits for the competing body claim");
        control.request_stop();
        require(!receive_or_close(socket.get()), "shutdown closes a waiting socket without requesting its body");
    });
    std::size_t completed = 0;
    drive(node, settings, control, {{}, [&](PeerSyncOutcome) { ++completed; }}, peers, probe);
    probe.check_wait();
    require(completed == 0 && node.chain().arrival_order().empty(),
            "shutdown reports no success and publishes no unfinished block");

    RunControl restarted;
    Probe restarted_probe;
    Threads retry([&] { restarted.request_stop(); });
    retry.add([&] {
        auto socket = owner.accept();
        const auto served = serve_chain_page(socket.get(), params, {chain[0]});
        require(served.done && served.requested == std::vector<Hash>{id(chain[0])},
                "a fresh runtime requests the block abandoned at shutdown");
    });
    std::optional<SyncResult> recovered;
    drive(node, configuration({owner.named()}), restarted, {{}, [&](PeerSyncOutcome outcome) {
        recovered = result(outcome); restarted.request_stop();
    }}, retry, restarted_probe);
    require(recovered && recovered->new_blocks == 1 && recovered->stop == SyncStop::complete &&
                node.chain().tip() == id(chain[0]),
            "a later runtime can accept the previously unfinished body");
    node.verify();
}

void owner_deadline(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const std::array<Block, 1> chain{block(genesis.header, key.owner(), params, 500)};
    Listener owner("127.0.0.1"), waiter("127.0.0.1");
    Probe probe; probe.waiter_port = waiter.port();
    Event claimed;
    Stop stop;
    Threads peers([&] { claimed.set(); probe.waiting.set(); stop.request(); });
    peers.add([&] {
        auto socket = owner.accept(); offer(socket.get(), chain);
        requested(socket.get(), chain[0]); claimed.set();
        require(probe.waiting.wait(), "deadline fixture first establishes a waiting peer");
        require(!receive_or_close(socket.get()), "expired owner closes without a body or DONE");
    });
    peers.add([&] {
        auto socket = waiter.accept(); offer(socket.get(), chain, &claimed);
        requested(socket.get(), chain[0]);
        send_all(socket.get(), frame(BLOCK, encode_block(chain[0])));
        done(socket.get());
    });
    std::array<SyncResult, 2> results{};
    std::exception_ptr failure;
    {
        Scope scope(probe);
        try {
            cupid::transport::BlockDownloads downloads(2);
            SyncLimits short_pass, long_pass;
            short_pass.max_blocks = long_pass.max_blocks = 1;
            short_pass.max_duration = 2s;
            long_pass.max_duration = 10s;
            ServeLimits service; service.idle_timeout = 15s;
            cupid::transport::SyncSession first(node, owner.named(), short_pass, service, {}, true, &stop, &downloads);
            cupid::transport::SyncSession second(node, waiter.named(), long_pass, service, {}, true, &stop, &downloads);
            // The waiter runs before the owner expires, so its next deadline
            // must wake the driver when the later owner turn releases the claim.
            const std::array sessions{&second, &first};
            while (!first.finished() || !second.finished()) {
                require(!stop.requested(), "direct session driver was not interrupted by a peer failure");
                for (auto* session : sessions) { session->maintain(); if (session->dial_ready()) session->dial(); }
                if (first.finished() && second.finished()) break;
                std::array<pollfd, 3> events{};
                std::array<std::optional<std::size_t>, 2> positions{};
                std::size_t count = 1;
                events[0] = {stop.fd(), POLLIN, 0};
                auto deadline = Clock::time_point::max();
                for (std::size_t i = 0; i < sessions.size(); ++i) {
                    deadline = std::min(deadline, sessions[i]->deadline());
                    if (sessions[i]->fd() < 0) continue;
                    positions[i] = count;
                    events[count++] = {sessions[i]->fd(), sessions[i]->events(), 0};
                }
                const auto ready = ::poll(events.data(), static_cast<nfds_t>(count), cupid::transport::poll_timeout(deadline));
                if (ready < 0 && errno == EINTR) continue;
                require(ready >= 0, "direct session driver polls its bounded socket set");
                for (std::size_t i = 0; i < sessions.size(); ++i)
                    if (positions[i] && events[*positions[i]].revents != 0)
                        sessions[i]->service(events[*positions[i]].revents);
            }
            require(!first.failure() && !second.failure(), "pass expiry preserves a limit outcome and valid failover");
            results = {first.result(), second.result()};
        } catch (...) { failure = std::current_exception(); }
    }
    peers.cancel();
    std::exception_ptr peer_failure;
    try { peers.finish(); } catch (...) { peer_failure = std::current_exception(); }
    probe.check_closed();
    if (failure) std::rethrow_exception(failure);
    if (peer_failure) std::rethrow_exception(peer_failure);
    probe.check_wait();
    require(results[0].stop == SyncStop::time_limit && results[0].new_blocks == 0 &&
                results[1].stop == SyncStop::complete && results[1].new_blocks == 1,
            "a waiting pass acquires the block after its owner's independent deadline expires");
    require(results[1].charged_bytes == page_bytes(chain) + body_bytes(chain[0]),
            "deadline failover does not charge the waiting pass for its earlier claim attempt");
    require(node.chain().tip() == id(chain[0]), "deadline failover publishes the valid block");
    node.verify();
}

void one_shot(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const auto next = block(genesis.header, key.owner(), params, 600);
    Listener peer("127.0.0.1");
    Threads server([] {});
    server.add([&] {
        auto first = peer.accept();
        const auto fresh = serve_chain_page(first.get(), params, {next});
        require(fresh.done && fresh.requested == std::vector<Hash>{id(next)},
                "one-shot synchronization still requests its unknown body");
        auto second = peer.accept();
        const auto known = serve_chain_page(second.get(), params, {next});
        require(known.done && known.requested.empty(), "one-shot synchronization still skips stored bodies");
    });
    Probe probe;
    std::optional<SyncResult> first, second;
    std::exception_ptr failure;
    {
        Scope scope(probe);
        try {
            first = sync_peer(node, peer.named());
            second = sync_peer(node, peer.named());
        } catch (...) { failure = std::current_exception(); }
    }
    std::exception_ptr peer_failure;
    try { server.finish(); } catch (...) { peer_failure = std::current_exception(); }
    probe.check_closed();
    if (failure) std::rethrow_exception(failure);
    if (peer_failure) std::rethrow_exception(peer_failure);
    require(first && second && first->new_blocks == 1 && second->new_blocks == 0 &&
                first->stop == SyncStop::complete && second->stop == SyncStop::complete,
            "shared runtime claims leave one-shot results unchanged");
    node.verify();
}

void claim_unwind() {
    using cupid::transport::BlockDownloads;
    using cupid::transport::BlockDownloadLease;
    Hash first{}; first[0] = 1;
    Hash second{}; second[0] = 2;
    Hash third{}; third[0] = 3;
    BlockDownloads downloads(2);
    BlockDownloadLease owner(&downloads), competitor(&downloads);
    require(owner.try_acquire(first), "first owner acquires its bounded slot");
    require(!competitor.try_acquire(first), "a competing owner cannot acquire an existing claim");
    rejects([&] {
        BlockDownloadLease failed(&downloads);
        require(failed.try_acquire(second), "temporary owner fills the remaining slot");
        (void)competitor.try_acquire(third);
    }, "exhausted");
    require(competitor.try_acquire(second), "stack unwinding releases a claim after a failed allocation of ownership");
    competitor.release();
    owner.release();
    require(competitor.try_acquire(first), "explicit release makes the original hash available again");
    rejects([] { BlockDownloads excessive(65); }, "capacity");
}

void offer_claim() {
    using cupid::transport::BlockDownloads;
    using cupid::transport::BlockDownloadLease;
    Hash first{}; first[0] = 1;
    Hash second{}; second[0] = 2;
    Hash third{}; third[0] = 3;
    BlockDownloads downloads(1);
    BlockDownloadLease sync(&downloads), offer(&downloads), another_offer(&downloads);
    require(sync.try_acquire(first), "sync claims its own slot");
    require(!offer.try_acquire_offer(first), "offer shares sync deduplication");
    require(offer.try_acquire_offer(second), "offer has one separate slot even during sync");
    require(!another_offer.try_acquire_offer(third), "parallel offers cannot take more slots");
    sync.release();
    require(!sync.try_acquire(second), "sync shares offer deduplication");
    require(sync.try_acquire(third), "offer cannot take the reserved sync slot");
    offer.release();
    require(another_offer.try_acquire_offer(second), "offer slot is reusable after release");
}

void offer_admission(const std::filesystem::path& directory, const KeyPair& key) {
    const auto first = block(genesis.header, key.owner(), params, 400);
    const auto second = block(first.header, key.owner(), params, 401);
    auto settings = options();
    const auto endpoint = free_endpoint("127.0.0.1");
    settings.listen = {endpoint};
    Node node(directory, params);
    RunControl control;
    Event operational;
    Threads peers([&] { control.request_stop(); });
    peers.add([&] {
        require(operational.wait(), "block offer waits for listener");
        const auto greet = [&] {
            auto peer = connect(endpoint);
            client_hello(peer.get(), params);
            return peer;
        };
        const auto announce = [&](const BlockHeader& header) {
            auto peer = greet();
            send_all(peer.get(), frame(cupid::wire::OFFER_BLOCK, encode_header(header)));
            return peer;
        };
        {
            auto peer = greet();
            send_all(peer.get(), frame(BLOCK, encode_block(first)));
            require(expect(peer.get(), cupid::wire::FAILURE).empty(), "unsolicited body is rejected");
        }
        {
            auto peer = announce(second.header);
            require(expect(peer.get(), cupid::wire::DEFER_BLOCK).empty(), "unknown parent does not solicit a body");
        }
        {
            auto invalid = first.header;
            ++invalid.height;
            auto peer = announce(invalid);
            require(expect(peer.get(), cupid::wire::FAILURE).empty(), "invalid header does not solicit a body");
        }
        {
            auto peer = announce(first.header);
            requested(peer.get(), first);
            auto duplicate = announce(first.header);
            require(expect(duplicate.get(), cupid::wire::DEFER_BLOCK).empty(), "pending offer can be requested once");
            send_all(peer.get(), frame(BLOCK, encode_block(second)));
            require(expect(peer.get(), cupid::wire::FAILURE).empty(), "another block cannot satisfy the request");
        }
        {
            auto peer = announce(first.header);
            requested(peer.get(), first);
            auto invalid = first;
            --invalid.transactions[0].outputs[0].amount;
            send_all(peer.get(), frame(BLOCK, encode_block(invalid)));
            require(expect(peer.get(), cupid::wire::FAILURE).empty(), "invalid body is never acknowledged");
        }
        {
            auto peer = announce(first.header);
            requested(peer.get(), first);
            send_all(peer.get(), frame(BLOCK, encode_block(first)));
            require(get_hash(expect(peer.get(), ACK)) == id(first), "valid requested body is acknowledged");
        }
        {
            auto peer = announce(first.header);
            require(get_hash(expect(peer.get(), ACK)) == id(first), "known body needs no second transfer");
        }
        control.request_stop();
    });
    Probe probe;
    drive(node, settings, control, {[&] { operational.set(); }, {}}, peers, probe);
    require(node.chain().tip() == id(first) && node.chain().arrival_order() == std::vector<Hash>{id(first)},
            "only the valid solicited body reaches accepted state");
    node.verify();
}

template<class Action> void run_case(const char* name, Action action) {
    try { action(); }
    catch (...) { std::fprintf(stderr, "download case failed: %s\n", name); throw; }
}
} // namespace

int main() {
    try {
        persistent_test::TemporaryDirectory temporary;
        const auto key = KeyPair::generate();
        run_case("shared body and exact allowances", [&] { duplicate_body(temporary.path / "duplicate", key); });
        run_case("owner disconnect", [&] { failed_owner(temporary.path / "disconnect", key, Failure::disconnect); });
        run_case("owner invalid body", [&] { failed_owner(temporary.path / "invalid", key, Failure::invalid_body); });
        run_case("unrelated peer progress", [&] { unrelated_progress(temporary.path / "unrelated", key); });
        run_case("shutdown and restart", [&] { shutdown_waiters(temporary.path / "shutdown", key); });
        run_case("owner deadline", [&] { owner_deadline(temporary.path / "deadline", key); });
        run_case("one-shot synchronization", [&] { one_shot(temporary.path / "one-shot", key); });
        run_case("claim exception cleanup", claim_unwind);
        run_case("shared offer ownership", offer_claim);
        run_case("offer admission", [&] { offer_admission(temporary.path / "offer", key); });
        std::cout << checks.load() << " shared download checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
