// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "network_runtime_io.hpp"
#include "network_runtime_storage.hpp"
#include "branch_support.hpp"
#include "../src/peer_discovery.hpp"
#include "../src/peer_cache.hpp"
#include <cstdio>
#include <set>

// Only explicitly armed owner-thread scopes fail ordinary C++ allocations.
// SQLite/OpenSSL C allocation and aligned allocation forms are not instrumented.
// Keep replacement boundaries visible to the optimizer; pairing remains malloc/free.
[[gnu::noinline]] void* operator new(std::size_t size) { runtime_io::allocation(size); return allocation_fault::allocate(size); }
[[gnu::noinline]] void* operator new[](std::size_t size) { runtime_io::allocation(size); return allocation_fault::allocate(size); }
[[gnu::noinline]] void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { runtime_io::allocation(size); return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
[[gnu::noinline]] void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { runtime_io::allocation(size); return allocation_fault::allocate(size); } catch (...) { return nullptr; }
}
[[gnu::noinline]] void operator delete(void* memory) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete[](void* memory) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
[[gnu::noinline]] void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }

namespace {
using namespace runtime_test;
using runtime_io::Probe;
const auto params = parameters();
const auto genesis = genesis_block(params);

void drive(Node& node, RunOptions configuration, RunControl& control, RunCallbacks callbacks,
           Threads& threads, Probe& probe) {
    std::exception_ptr failure;
    {
        runtime_io::Scope observe(probe);
        try { run_peers(node, std::move(configuration), control, std::move(callbacks)); }
        catch (...) { failure = std::current_exception(); }
    }
    control.request_stop();
    threads.cancel();
    std::exception_ptr peer_failure;
    try { threads.finish(); }
    catch (...) { peer_failure = std::current_exception(); }
    probe.check_closed();
    if (failure) {
        if (peer_failure) {
            try { std::rethrow_exception(peer_failure); }
            catch (const std::exception& error) { std::fprintf(stderr, "secondary peer failure: %s\n", error.what()); }
            catch (...) { std::fputs("secondary peer failure: nonstandard exception\n", stderr); }
        }
        std::rethrow_exception(failure);
    }
    if (peer_failure) std::rethrow_exception(peer_failure);
}
template<class Action> void run_case(const char* name, Action action) {
    try { action(); }
    catch (...) { std::fprintf(stderr, "runtime case failed: %s\n", name); throw; }
}
void verify(Node& node, const Ledger& expected, const Hash& tip) {
    require(node.chain().tip() == tip && node.chain().ledger() == expected,
            "runtime publishes exactly the independently specified selected coins and history");
    persistent_test::Database database(node.directory());
    database.ledger(expected);
    require(database.tip() == tip, "separate SQL reader agrees with selected runtime state");
    node.verify();
}

void option_boundaries(const std::filesystem::path& directory) {
    auto base = options();
    base.listen = {endpoint("127.0.0.1", 29001)};
    std::vector<RunOptions> invalid;
    invalid.push_back(options());
    auto add = [&](const std::function<void(RunOptions&)>& change) { auto value = base; change(value); invalid.push_back(std::move(value)); };
    add([](auto& value) { value.listen.push_back(endpoint("127.0.0.2", 29002)); });
    add([](auto& value) { value.connect = {endpoint("127.0.0.1", 29003), PeerEndpoint::parse("[::ffff:127.0.0.1]:29003")}; });
    add([](auto& value) { value.connect = {endpoint("0.0.0.0", 29003)}; });
    add([](auto& value) { value.sync_only = {endpoint("127.0.0.1", 29003)}; });
    add([](auto& value) {
        value.connect = {endpoint("127.0.0.1", 29003), endpoint("127.0.0.1", 29004)};
        value.sync_only = {value.connect[0], value.connect[0]};
    });
    add([](auto& value) { value.max_outbound = 0; });
    add([](auto& value) { value.max_outbound = 65; });
    add([](auto& value) { value.remember_discovered = true; });
    add([](auto& value) { value.discovery_port = 443; });
    add([](auto& value) { value.advertise = {endpoint("11.0.17.2", 29003)}; });
    add([](auto& value) { value.discovery_port = 29003; value.advertise = {endpoint("11.0.17.2", 29003)}; });
    add([](auto& value) {
        value.discovery_port = 29003;
        value.connect = {endpoint("127.0.0.1", 29003)};
        value.service.max_buffer_bytes = SLOT_BYTES + 58;
    });
    add([](auto& value) { value.sync.max_blocks = 0; });
    add([](auto& value) { value.sync.max_bytes = 0; });
    add([](auto& value) { value.sync.max_duration = 0ms; });
    add([](auto& value) { value.sync.max_duration = -1ms; });
    add([](auto& value) { value.sync.max_duration = std::chrono::milliseconds::max(); });
    add([](auto& value) { value.refresh_interval = 0ms; });
    add([](auto& value) { value.limit_interval = -1ms; });
    add([](auto& value) { value.retry_initial = 81ms; });
    add([](auto& value) { value.retry_max = std::chrono::milliseconds::max(); });
    add([](auto& value) { value.service.max_peers = 0; });
    add([](auto& value) { value.service.max_io_bytes_per_peer = 0; });
    add([](auto& value) { value.service.max_buffer_bytes = 57; });
    add([](auto& value) { value.connect = {endpoint("127.0.0.1", 29003)}; value.service.max_buffer_bytes = SLOT_BYTES + 57; });
    add([](auto& value) {
        for (std::uint16_t port = 30000; port < 30065; ++port) value.connect.push_back(endpoint("127.0.0.1", port));
    });
    Probe probe;
    {
        runtime_io::Scope observe(probe);
        for (const auto& value : invalid) rejects([&] { validate_run_options(value); });
        validate_run_options(base);
    }
    require(probe.socket_calls == 0, "complete runtime configuration validation opens no sockets");
    Node node(directory, params);
    const auto old = node.chain().ledger();
    RunControl stopped;
    stopped.request_stop();
    std::size_t readiness = 0;
    {
        runtime_io::Scope observe(probe);
        run_peers(node, base, stopped, { [&] { ++readiness; }, {} });
    }
    require(readiness == 0 && probe.socket_calls == 0 && node.chain().ledger() == old,
            "a sticky stop before entry suppresses listener binding, readiness and all peer work");
    probe.check_closed();
}

void coordinated_binding(const std::filesystem::path& directory) {
    Node node(directory, params);
    Listener occupied("::1"), outbound("127.0.0.1");
    const auto v4 = free_endpoint("127.0.0.1");
    auto configuration = options();
    configuration.listen = {v4, occupied.named()};
    configuration.connect = {outbound.named()};
    std::size_t ready_count = 0;
    Probe probe;
    RunControl control;
    {
        runtime_io::Scope observe(probe);
        rejects([&] { run_peers(node, configuration, control, {[&] { ++ready_count; }, {}}); });
    }
    require(probe.bind_calls == 2 && probe.connect_calls == 0 && probe.accepted == 0 && ready_count == 0,
            "second-listener bind failure precedes readiness, accepts and outbound attempts");
    probe.check_closed();
    Listener rebound("127.0.0.1", v4.port());
    require(rebound.port() == v4.port(), "startup failure releases the already bound first listener");
    rebound.close();
    configuration.listen[1] = free_endpoint("::1");
    Probe failure;
    failure.fail_v6only = true;
    RunControl another;
    {
        runtime_io::Scope observe(failure);
        rejects([&] { run_peers(node, configuration, another, {[&] { ++ready_count; }, {}}); });
    }
    require(failure.v6only_failed && failure.connect_calls == 0 && failure.accepted == 0 && ready_count == 0,
            "IPv6-only setup failure also unwinds the complete listener set");
    failure.check_closed();
    require(node.chain().arrival_order().empty(), "listener failures do not invent accepted chain state");
}

void two_listeners(const std::filesystem::path& directory, const KeyPair& key,
                   std::string_view v4 = "127.0.0.1", std::string_view v6 = "::1") {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto funding = block(genesis.header, key.owner(), params, 1);
    node.accept_block(funding);
    const auto before = node.chain().ledger();
    auto configuration = options();
    configuration.listen = {free_endpoint(v4), free_endpoint(v6)};
    configuration.service.max_accepts_per_round = 1;
    configuration.service.max_io_bytes_per_peer = 97;
    RunControl control;
    Event operational;
    std::atomic<unsigned> completed{0};
    Threads threads([&] { control.request_stop(); operational.set(); });
    for (std::size_t i = 0; i < configuration.listen.size(); ++i) {
        threads.add([&, target = configuration.listen[i], i] {
            require(operational.wait(), "both runtime listeners become ready together");
            auto socket = connect(target);
            const std::array<Hash, 1> anchor{id(genesis)};
            auto requests = frame(HELLO, hello(params));
            const auto headers = frame(GETHEADERS, locator(anchor));
            requests.insert(requests.end(), headers.begin(), headers.end());
            if (i == 0) {
                for (std::size_t offset = 0; offset < requests.size(); offset += 3)
                    send_all(socket.get(), std::span<const Byte>(requests).subspan(offset, std::min<std::size_t>(3, requests.size() - offset)));
            } else send_all(socket.get(), requests);
            require(expect(socket.get(), HELLO) == hello(params), "coalesced or fragmented greeting is accepted");
            require(expect(socket.get(), HEADERS) == page(id(genesis), std::span<const Block>(&funding, 1)),
                    "both native families offer the same independent selected page");
            send_all(socket.get(), frame(GETBLOCK, id(funding)));
            require(expect(socket.get(), BLOCK) == encode_block(funding), "both families return the exact verified stored body");
            send_all(socket.get(), frame(DONE, {}));
            if (completed.fetch_add(1) + 1 == 2) control.request_stop();
        });
    }
    Probe probe;
    probe.database = capture.get();
    probe.send_chunk = 11;
    probe.receive_chunk = 13;
    probe.inject_errors = true;
    probe.inject_hangup = true;
    drive(node, configuration, control, {[&] { operational.set(); }, {}}, threads, probe);
    require(completed == 2 && probe.accepted == 2 && probe.bind_calls == 2,
            "one owner services both configured families and closes on stop");
    require(probe.short_sends > 0 && probe.short_reads > 0 && probe.again > 0 && probe.interrupted > 0 && probe.hangup_with_input == 1,
            "runtime progresses through reached short I/O, EINTR, EAGAIN and readable-plus-hangup events");
    require(probe.max_accepts <= 1 && probe.max_bytes <= 97 && probe.max_calls <= 16 && probe.max_frames <= 1,
            "both listeners share the accept quantum and peers retain their bounded I/O turns");
    verify(node, before, id(funding));
}

void shared_listener_rate(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const auto funding = block(genesis.header, key.owner(), params, 1);
    node.accept_block(funding);
    auto configuration = options();
    configuration.listen = {free_endpoint("127.0.0.1"), free_endpoint("::1")};
    configuration.service.max_accepts_per_second = 1;
    RunControl control;
    Event operational;
    Threads threads([&] { control.request_stop(); operational.set(); });
    threads.add([&] {
        require(operational.wait(), "rate test listeners become ready");
        const auto started = Clock::now();
        auto first = connect(configuration.listen[0]);
        send_all(first.get(), frame(HELLO, hello(params)));
        require(expect(first.get(), HELLO) == hello(params), "IPv4 consumes the shared allowance");
        auto second = connect(configuration.listen[1]);
        send_all(second.get(), frame(HELLO, hello(params)));
        const std::array<Hash, 1> anchor{id(genesis)};
        send_all(first.get(), frame(GETHEADERS, locator(anchor)));
        require(expect(first.get(), HEADERS) == page(id(genesis), std::span<const Block>(&funding, 1)),
                "an existing IPv4 session progresses while IPv6 waits");
        require(expect(second.get(), HELLO) == hello(params), "IPv6 resumes when the allowance returns");
        require(Clock::now() - started >= 900ms, "both listener families share the rolling accept limit");
        control.request_stop();
    });
    Probe probe;
    drive(node, configuration, control, {[&] { operational.set(); }, {}}, threads, probe);
    require(probe.accepted == 2, "both queued connections are admitted once");
}

void stalled_outbound(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob,
                      bool reversed = false, bool serialized = false,
                      std::string_view ipv4 = "127.0.0.1", std::string_view ipv6 = "::1") {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto funding = block(genesis.header, alice.owner(), params, 2);
    node.accept_block(funding);
    const auto next = block(funding.header, bob.owner(), params, 3);
    const auto transaction = payment(funding, alice, bob.owner());
    Ledger expected = node.chain().ledger();
    expected_apply(expected, next);
    Listener stalled(std::string(reversed ? ipv6 : ipv4)), useful(std::string(reversed ? ipv4 : ipv6));
    auto configuration = options();
    configuration.listen = {free_endpoint(reversed ? ipv6 : ipv4)};
    configuration.connect = {stalled.named(), useful.named()};
    configuration.sync.max_duration = 6s;
    RunControl control;
    Event admitted, release, useful_done, useful_reported, inbound_done;
    std::atomic<bool> held{false}, inbound_connected{false};
    Threads threads([&] { release.set(); control.request_stop(); });
    threads.add([&] {
        auto socket = stalled.accept();
        server_hello(socket.get(), params);
        const auto locator_ids = request_locator(socket.get());
        require(std::find(locator_ids.begin(), locator_ids.end(), id(funding)) != locator_ids.end(), "stalled peer observes the local selected parent");
        const auto partial = frame(HEADERS, page(id(funding), std::span<const Block>(&next, 1)));
        send_all(socket.get(), std::span<const Byte>(partial).first(FRAME_BYTES + 1));
        held.store(true);
        admitted.set();
        require(release.wait(Clock::now() + 7s), "stalled fixture is explicitly released after the progress observation");
        held.store(false);
    });
    threads.add([&] {
        require(admitted.wait(), "first outbound session reaches an admitted partial page");
        auto socket = useful.accept();
        server_hello(socket.get(), params);
        (void)request_locator(socket.get());
        send_all(socket.get(), frame(HEADERS, page(id(funding), std::span<const Block>(&next, 1))));
        require(get_hash(expect(socket.get(), GETBLOCK)) == id(next), "second outbound session requests a useful block");
        send_all(socket.get(), frame(BLOCK, encode_block(next)));
        (void)expect(socket.get(), DONE);
        useful_done.set();
    });
    threads.add([&] {
        require(admitted.wait(), "inbound progress starts only after the outbound barrier");
        const auto end = Clock::now() + 2500ms;
        bool completed = false;
        try {
            auto socket = connect(configuration.listen.front(), end);
            inbound_connected.store(true);
            client_hello(socket.get(), params, end);
            send_all(socket.get(), frame(TX, encode_transaction(transaction)), end);
            completed = get_hash(expect(socket.get(), ACK, end)) == transaction_id(transaction);
        } catch (const Error&) {
            // Report the scheduling invariant rather than a secondary fixture timeout.
        }
        if (completed) inbound_done.set();
        const bool other = useful_done.wait(end) && useful_reported.wait(end);
        const bool still_held = held.load();
        release.set();
        control.request_stop();
        require(completed && other && still_held,
                "admitted stalled outbound must not block useful inbound and second outbound work");
    });
    Probe probe;
    probe.database = capture.get();
    if (serialized) {
        // TCP ingress exists, but this deliberately serial owner leaves its
        // queued connection unserviced while blocked in the first outbound pass.
        Listener ingress(std::string(reversed ? ipv6 : ipv4), configuration.listen.front().port());
        std::exception_ptr failure;
        try { (void)sync_peer(node, stalled.named(), configuration.sync); }
        catch (...) { failure = std::current_exception(); }
        release.set();
        control.request_stop();
        try { threads.finish(); }
        catch (...) {
            require(inbound_connected.load(), "serialized control reaches its bound TCP ingress before the dispatch deadline");
            throw;
        }
        if (failure) std::rethrow_exception(failure);
        throw Error("test failed: serialized sensitivity control unexpectedly passed");
    }
    std::vector<PeerSyncOutcome> outcomes;
    outcomes.reserve(4);
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (outcome.endpoint == useful.named()) useful_reported.set();
        outcomes.push_back(std::move(outcome));
    }}, threads, probe);
    require(useful_done.is_set() && inbound_done.is_set() && node.pending().size() == 1 &&
                transaction_id(node.pending().front()) == transaction_id(transaction),
            "useful concurrent block and real signed inbound payment both survive shutdown");
    require(std::any_of(outcomes.begin(), outcomes.end(), [&](const PeerSyncOutcome& outcome) {
        return outcome.endpoint == useful.named() && result(outcome).new_blocks == 1;
    }), "completed outbound result belongs to the progressing endpoint");
    verify(node, expected, id(next));
}

void saturated_inbound(const std::filesystem::path& directory, const KeyPair& key) {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto next = block(genesis.header, key.owner(), params, 4);
    Listener first("127.0.0.1"), useful("::1");
    auto configuration = options();
    configuration.listen = {free_endpoint("127.0.0.1"), free_endpoint("::1")};
    configuration.connect = {first.named(), useful.named()};
    configuration.max_outbound = 1;
    configuration.service.max_peers = 2;
    constexpr std::size_t payload_size = 1024;
    configuration.service.max_buffer_bytes = SLOT_BYTES + 2 * (2 * FRAME_BYTES + payload_size);
    RunControl control;
    Event operational, filled, release;
    std::atomic<unsigned> admitted{0};
    Threads threads([&] { release.set(); control.request_stop(); });
    for (const auto target : configuration.listen) threads.add([&, target] {
        require(operational.wait(), "saturation waits for coordinated listener readiness");
        auto socket = connect(target);
        client_hello(socket.get(), params);
        const auto partial = frame(TX, Bytes(payload_size));
        send_all(socket.get(), std::span<const Byte>(partial).first(FRAME_BYTES + 1));
        if (admitted.fetch_add(1) + 1 == 2) filled.set();
        require(release.wait(), "saturated inbound peers remain admitted until outbound progress");
    });
    threads.add([&] {
        auto socket = first.accept();
        require(filled.wait(), "all inbound slots fill before the first outbound slot is released");
        server_hello(socket.get(), params);
        (void)request_locator(socket.get());
        send_all(socket.get(), frame(HEADERS, page(id(genesis), {})));
        (void)expect(socket.get(), DONE);
    });
    threads.add([&] {
        auto socket = useful.accept();
        require(filled.is_set() && !release.is_set(), "a new outbound dial occurs while inbound slots are saturated");
        const auto served = serve_chain_page(socket.get(), params, {next});
        require(served.done && served.requested == std::vector<Hash>{id(next)}, "reserved outbound credit admits and persists a useful body");
    });
    Probe probe;
    probe.database = capture.get();
    probe.inbound_cap = 2;
    std::size_t useful_results = 0;
    drive(node, configuration, control, {[&] { operational.set(); }, [&](PeerSyncOutcome outcome) {
        if (outcome.endpoint == useful.named()) {
            require(result(outcome).new_blocks == 1, "saturated inbound work does not reduce outbound block admission");
            ++useful_results;
            control.request_stop();
        }
    }}, threads, probe);
    require(useful_results == 1 && probe.full_polls > 0 && probe.polled_full_listener == 0,
            "full inbound admission removes both listeners from polling while reserved outbound work continues");
    require(probe.max_connects <= 1 && probe.accepted == 2, "inbound saturation preserves the global dial quantum and exact cap");
    Ledger expected; expected_apply(expected, next); verify(node, expected, id(next));
}

void inbound_source_limits(const std::filesystem::path& directory, std::string_view host,
                           const std::array<std::string_view, 5>& sources) {
    Node node(directory, params);
    auto configuration = options();
    const auto destination = free_endpoint(host);
    configuration.listen = {destination};
    configuration.service.max_peers = 12;
    configuration.service.idle_timeout = 20s;
    configuration.service.max_lifetime = 30s;
    RunControl control;
    Probe probe;
    Event operational;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        require(operational.wait(), "source-limit listener is ready");
        auto dial = [&](std::size_t index) { return connect(destination, Clock::now() + 5s, sources[index]); };
        auto admitted = [&](std::size_t index) {
            auto socket = dial(index);
            client_hello(socket.get(), params);
            return socket;
        };
        auto refused = [&](std::size_t index) {
            auto socket = dial(index);
            require(!receive_or_close(socket.get()), "source at its limit is closed before a handshake");
        };
        std::vector<Socket> held;
        for (int i = 0; i < 4; ++i) held.push_back(admitted(0));
        refused(0); // Different local ports still share one source address.
        held.push_back(admitted(1));
        held.push_back(admitted(2));
        refused(3); // The prefix is full even for a new source address.
        held.push_back(admitted(4));

        const auto fd = held.front().get();
        const std::array<Hash, 1> locator_ids{id(genesis)};
        send_all(fd, frame(GETHEADERS, locator(locator_ids)));
        (void)expect(fd, HEADERS);
        send_all(fd, frame(DONE, {}));
        require(!receive_or_close(fd), "completed exchange releases its live slot");
        held.push_back(admitted(0));
        refused(3);
        control.request_stop();
    });
    drive(node, configuration, control, {[&] { operational.set(); }, {}}, threads, probe);
    require(probe.accepted == 11, "accepted socket count includes limit rejections");
}

void discovery_encoding() {
    using namespace cupid::transport;
    const auto v4 = endpoint("11.0.17.2", 29003);
    const auto v6 = endpoint("2600:1234:5678::2", 29003);
    const std::array records{v4, v6};
    const auto payload = encode_peers(records);
    require(payload.size() == 39 && payload[0] == 2 && payload[1] == 4 &&
            payload[2] == 11 && payload[4] == 17 && payload[5] == 2 &&
            payload[18] == (29003 & 255) && payload[19] == (29003 >> 8) && payload[20] == 6,
            "address exchange has independent family, padding, and port bytes");
    require(decode_peers(payload, 29003) == std::vector{v4, v6} && decode_peers(payload, 29004).empty(),
            "address records decode only for the operator's selected port");
    require(address_group(v4) == address_group(endpoint("11.0.17.3", 29004)) &&
            address_group(v6) == address_group(endpoint("2600:1234:5678:ffff::3", 29003)) &&
            address_group(v4) != address_group(v6), "prefix grouping ignores the ephemeral port");
    for (const auto host : {"0.0.0.0", "0.1.2.3", "10.0.0.1", "100.64.0.1", "127.1.0.1",
                            "169.254.169.254", "172.31.0.1", "192.0.0.9", "192.0.2.2", "192.168.0.1",
                            "198.18.0.1", "198.51.100.1", "203.0.113.1", "240.2.3.4", "::", "::1",
                            "::ffff:10.0.0.1", "64:ff9b::a00:1", "2001::1", "2001:db8::1", "2002::1",
                            "2620:4f:8000::1", "3fff::1", "fc00::1"}) {
        const auto denied = endpoint(host, 29003);
        const std::array mixed{denied, v4, v4};
        require(decode_peers(encode_peers(mixed), 29003) == std::vector{v4},
                "automatic admission filters special and duplicate endpoints without dropping valid entries");
    }
    const auto malformed = [&](auto change) {
        auto bytes = payload;
        change(bytes);
        rejects([&] { (void)decode_peers(bytes, 29003); });
    };
    malformed([](auto& bytes) { bytes[0] = 3; });
    malformed([](auto& bytes) { bytes[20] = 19; });
    malformed([](auto& bytes) { bytes[8] = 1; });
    malformed([](auto& bytes) { bytes[37] = bytes[38] = 0; });
    malformed([](auto& bytes) { bytes.pop_back(); });
    malformed([](auto& bytes) {
        std::fill(bytes.begin() + 21, bytes.begin() + 31, 0);
        bytes[31] = bytes[32] = 0xff;
    });
    rejects([&] { (void)encode_peers(std::vector(9, v4)); });
}

void discover_then_synchronize(const std::filesystem::path& directory, const KeyPair& key,
                               const ConsensusParams& profile, bool restart = false) {
    auto joining = std::make_unique<Node>(directory / "joining", profile);
    Node bootstrap(directory / "bootstrap", profile);
    Node first(directory / "ipv4", profile);
    Node second(directory / "ipv6", profile);
    const auto v4 = free_endpoint("11.0.17.2");
    const auto v6 = endpoint("2600:1234:5678::2", v4.port());
    const auto seed = free_endpoint("127.0.0.1");
    const auto next = block(genesis_block(profile).header, key.owner(), profile, 99);
    auto seed_options = options();
    seed_options.listen = {seed};
    seed_options.connect = {v4, v6};
    seed_options.discovery_port = v4.port();
    auto join_options = options();
    join_options.connect = {seed};
    join_options.discovery_port = v4.port();
    join_options.refresh_interval = 100ms;
    join_options.remember_discovered = restart;
    RunControl end4, end6, end_seed, end_join, end_restarted, end_reopened;
    Event ready4, ready6, seed_routes_known, seed_closed, learned_block;
    Threads threads([&] {
        end4.request_stop(); end6.request_stop(); end_seed.request_stop();
        end_join.request_stop(); end_restarted.request_stop(); end_reopened.request_stop();
    });
    threads.add([&] {
        auto listener = options(); listener.listen = {v4};
        run_peers(first, listener, end4, {[&] { ready4.set(); }, {}});
        require(seed_closed.wait(), "bootstrap has stopped before another peer extends the chain");
        first.accept_block(next);
        run_peers(first, listener, end_restarted);
    });
    threads.add([&] {
        auto listener = options(); listener.listen = {v6};
        listener.discovery_port = v6.port();
        listener.advertise = {v6};
        run_peers(second, listener, end6, {[&] { ready6.set(); }, {}});
    });
    threads.add([&] {
        require(ready4.wait() && ready6.wait(), "both discovered listeners are ready");
        bool checked4 = false, checked6 = false;
        run_peers(bootstrap, seed_options, end_seed, {{}, [&](PeerSyncOutcome outcome) {
            if (const auto* result = std::get_if<SyncResult>(&outcome.outcome);
                result && result->stop == SyncStop::complete) {
                require(!outcome.learned, "bootstrap endpoints are locally configured");
                checked4 |= outcome.endpoint == v4;
                checked6 |= outcome.endpoint == v6;
                if (checked4 && checked6) seed_routes_known.set();
            }
        }});
        seed_closed.set();
    });
    threads.add([&] {
        require(learned_block.wait(Clock::now() + 12s), "joining node obtains a block through its learned route");
    });
    try {
        require(seed_routes_known.wait(), "seed validates both peers before their addresses are offered");
        constexpr Byte get_peers = 9, peers = 10;
        if (profile.network == REGTEST_NETWORK) {
            auto client = connect(seed);
            send_all(client.get(), frame(get_peers, {}));
            require(expect(client.get(), FAILURE).empty(), "address requests require the network greeting");
            client = connect(seed);
            auto wrong = hello(profile);
            wrong.back() ^= 1;
            send_all(client.get(), frame(HELLO, wrong));
            require(expect(client.get(), FAILURE).empty(), "discovery rejects a different genesis");
            client = connect(v4);
            client_hello(client.get(), profile);
            send_all(client.get(), frame(get_peers, {}));
            require(expect(client.get(), FAILURE).empty(), "a legacy peer refuses the optional discovery request");
            client = connect(v6);
            client_hello(client.get(), profile);
            send_all(client.get(), frame(get_peers, {}));
            require(cupid::transport::decode_peers(expect(client.get(), peers), v6.port()) == std::vector{v6},
                    "a listener can explicitly advertise its own IPv6 endpoint without outbound peers");
        }
        bool discovered4 = false, discovered6 = false;
        run_peers(*joining, join_options, end_join, {{}, [&](PeerSyncOutcome outcome) {
            if (const auto* result = std::get_if<SyncResult>(&outcome.outcome);
                result && result->stop == SyncStop::complete) {
                require(outcome.learned == (outcome.endpoint != seed), "discovery preserves endpoint provenance");
                discovered4 |= outcome.endpoint == v4;
                discovered6 |= outcome.endpoint == v6;
                if (discovered4 && discovered6) {
                    end_seed.request_stop();
                    if (restart) end_join.request_stop();
                    else end4.request_stop();
                }
                if (result->new_blocks != 0) {
                    require(outcome.endpoint == v4 && outcome.learned && result->new_blocks == 1,
                            "only the learned route supplies the new validated block");
                    learned_block.set();
                    end_join.request_stop();
                }
            }
        }});
        if (restart) {
            require(discovered4 && discovered6 && joining->chain().tip() == id(genesis_block(profile)),
                    "the first process exits after successfully using both learned routes");
            joining.reset();
            require(seed_closed.wait(), "the configured bootstrap stays offline on restart");
            end4.request_stop();
            join_options.connect.clear();
            joining = std::make_unique<Node>(directory / "joining", profile);
            run_peers(*joining, join_options, end_reopened, {{}, [&](PeerSyncOutcome outcome) {
                require(outcome.learned && (outcome.endpoint == v4 || outcome.endpoint == v6),
                        "restored routes retain their learned provenance");
                if (const auto* result = std::get_if<SyncResult>(&outcome.outcome);
                    result && result->stop == SyncStop::complete && result->new_blocks == 1) {
                    require(outcome.endpoint == v4, "a restored route supplies the newly validated block");
                    learned_block.set();
                    end_reopened.request_stop();
                }
            }, [&](std::string_view) { throw Error("valid learned cache failed to open or publish"); }});
        }
    } catch (...) { threads.cancel(); throw; }
    threads.cancel();
    threads.finish();
    Ledger expected;
    expected_apply(expected, next);
    verify(*joining, expected, id(next));
}

void reject_bad_learned_cache(const std::filesystem::path& directory) {
    Node node(directory, params);
    const Bytes malformed{1, 2, 3};
    const auto path = directory / "learned-peers.dat";
    write_file_atomic(path, malformed);
    auto configuration = options();
    configuration.remember_discovered = true;
    configuration.discovery_port = 29001;
    RunControl no_peer;
    Probe probe;
    std::size_t warnings = 0, ready = 0;
    {
        runtime_io::Scope observe(probe);
        rejects([&] {
            run_peers(node, configuration, no_peer, {
                [&] { ++ready; }, {}, [&](std::string_view) { ++warnings; }});
        }, "needs a listener or eligible peer");
    }
    require(warnings == 1 && ready == 0 && probe.socket_calls == 0,
            "cache-only startup rejects corruption before any socket is opened");
    configuration.listen = {free_endpoint("127.0.0.1")};
    RunControl with_listener;
    {
        runtime_io::Scope observe(probe);
        run_peers(node, configuration, with_listener, {
            [&] { ++ready; with_listener.request_stop(); }, {}, [&](std::string_view) { ++warnings; }});
    }
    require(warnings == 2 && ready == 1 && probe.bind_calls == 1 && probe.connect_calls == 0,
            "the same bad cache leaves a configured listener available");
    require(read_file(path, 2048) == malformed, "corruption remains available for diagnosis");
    probe.check_closed();
}

void bound_discovered_candidates(const std::filesystem::path& directory) {
    Node node(directory, params);
    Listener reporter("127.0.0.1");
    const auto port = reporter.port();
    const std::array expected{endpoint("11.0.17.2", port), endpoint("2600:1234:5678::2", port),
                              endpoint("11.0.19.2", port), endpoint("11.0.20.2", port)};
    const std::array offered{endpoint("127.0.0.2", port), expected[0], endpoint("11.0.17.3", port),
                             endpoint("11.0.18.2", static_cast<std::uint16_t>(port - 1)), expected[1],
                             expected[2], expected[3], endpoint("11.0.21.2", port)};
    auto configuration = options();
    configuration.listen = {free_endpoint("127.0.0.1")};
    configuration.connect = {reporter.named()};
    configuration.discovery_port = port;
    configuration.retry_initial = configuration.retry_max = 10s;
    RunControl control;
    Event attempted;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        auto sync = reporter.accept();
        require(serve_chain_page(sync.get(), params, {}).done, "the reporter completes an ordinary pass");
        sync.reset();
        auto request = reporter.accept();
        server_hello(request.get(), params);
        require(expect(request.get(), 9).empty(), "the address exchange solicits one bounded reply");
        send_all(request.get(), frame(10, cupid::transport::encode_peers(offered)));
    });
    threads.add([&] {
        require(attempted.wait(), "all eligible learned addresses get one attempt");
        // Require another owner turn once the four expected outcomes are in.
        auto peer = connect(configuration.listen.front());
        client_hello(peer.get(), params);
        control.request_stop();
    });
    std::vector<PeerEndpoint> observed;
    Probe probe;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (!outcome.learned) return;
        require(std::ranges::find(expected, outcome.endpoint) != expected.end(),
                "no automatic dial to an excluded address, port, prefix or excess candidate");
        observed.push_back(outcome.endpoint);
        if (observed.size() == expected.size()) attempted.set();
    }}, threads, probe);
    require(std::ranges::is_permutation(observed, expected) && probe.connect_calls == 6,
            "one reporter contributes at most four distinct prefix candidates");
}

void configured_progress_under_learned_stall(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    Listener configured("127.0.0.1");
    Listener stalled4("11.0.17.2");
    Listener stalled6("2600:1234:5678::2", stalled4.port());
    {
        using namespace cupid::transport;
        const auto now = unix_time();
        LearnedPeerCache cache(directory / "learned-peers.dat", params.network, id(genesis),
                               stalled4.port(), now);
        const auto source = address_group(configured.named());
        cache.remember(stalled4.named(), source, now);
        cache.remember(stalled6.named(), source, now);
    }
    const auto next = block(genesis.header, key.owner(), params, 71);
    auto configuration = options();
    configuration.connect = {configured.named()};
    configuration.sync_only = configuration.connect;
    configuration.discovery_port = stalled4.port();
    configuration.remember_discovered = true;
    configuration.max_outbound = 2;
    configuration.refresh_interval = 500ms;
    configuration.sync.max_duration = 15s;
    configuration.service.idle_timeout = 15s;
    configuration.service.max_lifetime = 20s;
    RunControl control;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        auto first = configured.accept();
        // The first cached route connects but never supplies a greeting.
        // Leave its listening socket open for the entire test.
        ready(stalled4.get(), POLLIN, Clock::now() + 5s);
        require(serve_chain_page(first.get(), params, {}).done, "configured route completes initial pass");
        first.reset();
        // This deadline is substantially shorter than either stalled pass.
        auto second = configured.accept(Clock::now() + 4s);
        require(serve_chain_page(second.get(), params, {next}).done,
                "configured route supplies a later block while a learned route stalls");
    });
    std::size_t completed = 0;
    Probe probe;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        require(!outcome.learned && outcome.endpoint == configured.named(),
                "neither stalled route completes before the configured route");
        const auto& pass = result(outcome);
        require(pass.stop == SyncStop::complete, "configured route completes both passes");
        if (++completed == 2) {
            require(pass.new_blocks == 1, "configured route advances the chain");
            control.request_stop();
        }
    }}, threads, probe);
    require(completed == 2 && probe.connect_calls == 3 && probe.max_active_sockets == 2,
            "the second learned route cannot claim the reserved slot");
    require(probe.polls < 500, "an overdue learned route excluded by the reserve cannot busy-poll");
    Ledger expected;
    expected_apply(expected, next);
    verify(node, expected, id(next));
}

void distinct_reporter_progress(const std::filesystem::path& directory, const KeyPair& key,
                                bool stall_ipv6) {
    Node node(directory, params);
    Listener stalled(stall_ipv6 ? "2600:1234:5678::2" : "11.0.17.2");
    const auto port = stalled.port();
    Listener same_reporter(stall_ipv6 ? "2600:1234:9abc::2" : "11.0.18.2", port);
    Listener independent(stall_ipv6 ? "11.0.17.2" : "2600:1234:5678::2", port);
    {
        using namespace cupid::transport;
        const auto now = unix_time();
        LearnedPeerCache cache(directory / "learned-peers.dat", params.network, id(genesis), port, now);
        const auto first_source = address_group(endpoint("192.0.2.1", port));
        const auto second_source = address_group(endpoint("2001:db8::1", port));
        cache.remember(stalled.named(), first_source, now - 2);
        cache.remember(same_reporter.named(), first_source, now - 1);
        cache.remember(independent.named(), second_source, now);
    }
    const auto next = block(genesis.header, key.owner(), params, 72);
    auto configuration = options();
    configuration.discovery_port = port;
    configuration.remember_discovered = true;
    configuration.max_outbound = 2;
    configuration.sync.max_duration = 15s;
    configuration.service.idle_timeout = 15s;
    configuration.service.max_lifetime = 20s;
    RunControl control;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        // Both of the first source's listeners can accept TCP but stay silent.
        // The other source must get a turn before either idle timer expires.
        ready(stalled.get(), POLLIN, Clock::now() + 5s);
        auto socket = independent.accept(Clock::now() + 5s);
        require(serve_chain_page(socket.get(), params, {next}).done,
                "the route from the other reporting group supplies its block");
    });
    std::size_t completed = 0;
    Probe probe;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        require(outcome.learned && outcome.endpoint == independent.named(),
                "only the route from the other group completes");
        const auto& pass = result(outcome);
        require(pass.stop == SyncStop::complete && pass.new_blocks == 1,
                "a cache-only restart advances the selected tip");
        ++completed;
        control.request_stop();
    }}, threads, probe);
    require(completed == 1 && probe.connect_calls == 2 && probe.max_active_sockets == 2,
            "the first reporting group occupies exactly one outbound slot");
    require(probe.polls < 500, "an overdue same-source route cannot busy-poll");
    Ledger expected;
    expected_apply(expected, next);
    verify(node, expected, id(next));
}

void alternate_learned_route(const std::filesystem::path& directory, const KeyPair& key, bool ipv6) {
    using namespace cupid::transport;
    constexpr Byte get_peers = 9, peers_reply = 10;
    Node node(directory, params);
    Listener stalled(ipv6 ? "2600:1234:5678::2" : "11.0.17.2");
    const auto port = stalled.port();
    Listener alternate(ipv6 ? "2600:1234:5678::3" : "11.0.17.3", port);
    Listener reporter("127.0.0.1");
    const auto reporter_address = reporter.named();
    const auto cache_path = directory / "learned-peers.dat";
    const auto original_reporter = address_group(endpoint("192.0.2.1", port));
    {
        const auto now = unix_time();
        LearnedPeerCache cache(cache_path, params.network, id(genesis), port, now);
        cache.remember(stalled.named(), original_reporter, now);
    }
    auto configuration = options();
    configuration.connect = {reporter_address};
    configuration.discovery_port = port;
    configuration.remember_discovered = true;
    configuration.max_outbound = 3;
    configuration.refresh_interval = 30s;
    configuration.retry_initial = configuration.retry_max = 30s;
    configuration.sync.max_duration = 15s;
    configuration.service.idle_timeout = 15s;
    configuration.service.max_lifetime = 20s;
    const auto next = block(genesis.header, key.owner(), params, 73);
    Probe probe;
    std::atomic<std::size_t> discovery_poll{0};
    probe.after_receive = [&] {
        const auto records = std::span(probe.records).first(probe.used);
        if (std::ranges::any_of(records, [&](const auto& record) {
                return record.destination == reporter_address && record.header[8] == peers_reply &&
                    record.header_bytes == 0 && record.turn_frames != 0;
            })) discovery_poll.store(probe.polls);
    };

    RunControl control;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        auto first = reporter.accept();
        require(serve_chain_page(first.get(), params, {}).done, "the reporter completes synchronization");
        first.reset();
        auto request = reporter.accept();
        server_hello(request.get(), params);
        require(expect(request.get(), get_peers).empty(), "the reporter receives a solicited address request");
        const std::array peers{stalled.named(), alternate.named()};
        send_all(request.get(), frame(peers_reply, encode_peers(peers)));
    });
    threads.add([&] {
        auto silent = stalled.accept();
        require(until([&] {
            const auto turn = discovery_poll.load();
            return turn != 0 && probe.published_polls.load() > turn;
        }), "the owner schedules after consuming the alternate address");
        require(probe.published_connects.load() == 3,
                "a free outbound slot does not allow a second active route to the prefix");
        silent.reset();
        auto socket = alternate.accept();
        require(serve_chain_page(socket.get(), params, {next}).done, "the alternate route supplies its block");
    });

    bool original_failed = false, alternate_completed = false;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (!outcome.learned) return;
        if (outcome.endpoint == stalled.named()) {
            require(std::holds_alternative<std::exception_ptr>(outcome.outcome), "the silent route fails");
            original_failed = true;
            return;
        }
        require(outcome.endpoint == alternate.named() && original_failed,
                "the alternate route takes over after the first route fails");
        const auto& pass = result(outcome);
        require(pass.stop == SyncStop::complete && pass.new_blocks == 1, "the alternate route advances the chain");
        alternate_completed = true;
        control.request_stop();
    }}, threads, probe);
    require(alternate_completed && probe.connect_calls == 4 && probe.polls < 500,
            "the scheduler uses the alternate without redialing or spinning on the first route");
    const LearnedPeerCache cache(cache_path, params.network, id(genesis), port, unix_time());
    require(cache.records().size() == 1 && cache.records().front().endpoint == alternate.named() &&
            cache.records().front().reported_by == address_group(reporter_address),
            "the restart cache retains the most recently verified route and its actual reporter");
    Ledger expected;
    expected_apply(expected, next);
    verify(node, expected, id(next));
}

void outstanding_identity(const std::filesystem::path& directory, const KeyPair& key, bool altered) {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto next = block(genesis.header, key.owner(), params, 5);
    auto changed = next;
    --changed.transactions.front().outputs.front().amount;
    Listener delayed("127.0.0.1");
    auto configuration = options();
    configuration.connect = {delayed.named()};
    RunControl control;
    Event requested;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        auto socket = delayed.accept();
        server_hello(socket.get(), params);
        const auto anchors = request_locator(socket.get());
        require(anchors == std::vector<Hash>{id(genesis)}, "delayed pass starts from independently known genesis");
        send_all(socket.get(), frame(HEADERS, page(id(genesis), std::span<const Block>(&next, 1))));
        require(get_hash(expect(socket.get(), GETBLOCK)) == id(next), "first pass admits its outstanding request once");
        requested.set();
        send_all(socket.get(), frame(BLOCK, encode_block(altered ? changed : next)));
        if (!altered) (void)expect(socket.get(), DONE);
        else require(!receive_or_close(socket.get()), "changed known body terminates its failed pass without DONE");
    });
    std::vector<PeerSyncOutcome> outcomes;
    outcomes.reserve(1);
    Probe probe;
    probe.database = capture.get();
    bool accepted = false;
    probe.after_receive = [&] {
        if (accepted || !requested.is_set()) return;
        // Interleave another admission on the owner thread before the received
        // response reaches the decoder. Scripted peers never access the Node.
        require(node.accept_block(next).added, "another owner action accepts the outstanding block first");
        accepted = true;
    };
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        outcomes.push_back(std::move(outcome));
        control.request_stop();
    }}, threads, probe);
    require(accepted, "canonical body becomes known while its requested response is outstanding");
    const auto found = std::find_if(outcomes.begin(), outcomes.end(), [&](const auto& outcome) { return outcome.endpoint == delayed.named(); });
    require(found != outcomes.end(), "outstanding response produces its own owned outcome");
    if (altered) require(error_text(*found).find("different body") != std::string::npos,
                         "interleaved known-header response still checks canonical body identity");
    else {
        const auto charged = 2 * (FRAME_BYTES + hello(params).size()) + FRAME_BYTES + 4 + HASH_BYTES +
            FRAME_BYTES + page(id(genesis), std::span<const Block>(&next, 1)).size() +
            FRAME_BYTES + HASH_BYTES + FRAME_BYTES + encode_block(next).size() + FRAME_BYTES;
        require(result(*found).new_blocks == 0 && result(*found).stop == SyncStop::complete && result(*found).charged_bytes == charged,
                "late duplicate body charges its original request and complete frames exactly once without counting another addition");
    }
    Ledger expected; expected_apply(expected, next); verify(node, expected, id(next));
}

void offered_page_snapshot(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto a1 = block(genesis.header, alice.owner(), params, 10);
    const auto a2 = block(a1.header, alice.owner(), params, 11);
    node.accept_block(a1); node.accept_block(a2);
    const auto b1 = block(genesis.header, bob.owner(), params, 20);
    const auto b2 = block(b1.header, bob.owner(), params, 21);
    const auto b3 = block(b2.header, bob.owner(), params, 22);
    Listener peer("::1");
    auto configuration = options();
    configuration.listen = {free_endpoint("127.0.0.1")};
    configuration.connect = {peer.named()};
    RunControl control;
    Event operational, offered, reorganized;
    Threads threads([&] { reorganized.set(); control.request_stop(); });
    threads.add([&] {
        require(operational.wait(), "snapshot client waits for listener readiness");
        auto socket = connect(configuration.listen.front());
        client_hello(socket.get(), params);
        const std::array<Hash, 1> anchor{id(genesis)};
        send_all(socket.get(), frame(GETHEADERS, locator(anchor)));
        const std::array<Block, 2> old_page{a1, a2};
        require(expect(socket.get(), HEADERS) == page(id(genesis), old_page), "inbound offer is captured before the selected branch changes");
        offered.set();
        require(reorganized.wait(), "body request follows acknowledged outbound reorganization");
        send_all(socket.get(), frame(GETBLOCK, id(a2)));
        require(expect(socket.get(), BLOCK) == encode_block(a2), "old offered body remains authorized and verified after another peer changes the tip");
        send_all(socket.get(), frame(DONE, {}));
        control.request_stop();
    });
    threads.add([&] {
        auto socket = peer.accept();
        require(offered.wait(), "outbound branch does not replace the tip before the inbound offer barrier");
        require(serve_chain_page(socket.get(), params, {b1, b2, b3}).done, "outbound competing branch finishes its page");
    });
    Probe probe; probe.database = capture.get();
    drive(node, configuration, control, {[&] { operational.set(); }, [&](PeerSyncOutcome outcome) {
        require(result(outcome).new_blocks == 3, "outbound winning branch is accepted before snapshot body retrieval");
        reorganized.set();
    }}, threads, probe);
    Ledger expected; for (const auto* value : {&b1, &b2, &b3}) expected_apply(expected, *value);
    verify(node, expected, id(b3));
    require(encode_block(node.block(id(a2))) == encode_block(a2), "disconnected offered body remains retrievable after shutdown");
}

void independent_body_credit(const std::filesystem::path& directory, const KeyPair& key) {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto next = block(genesis.header, key.owner(), params, 30);
    const auto alternative = block(genesis.header, key.owner(), params, 130);
    Listener first("127.0.0.1"), second("::1");
    auto configuration = options();
    configuration.connect = {first.named(), second.named()};
    configuration.service.max_buffer_bytes = 2 * SLOT_BYTES;
    RunControl control;
    Probe probe; probe.database = capture.get();
    Event release;
    Threads threads([&] { release.set(); control.request_stop(); });
    for (const auto* listener : {&first, &second}) threads.add([&, listener] {
        const auto& candidate = listener == &first ? next : alternative;
        auto padded = encode_block(candidate);
        padded.resize(MAX_BLOCK_BYTES, 0);
        const auto maximum_frame = frame(BLOCK, padded);
        {
            auto socket = listener->accept();
            server_hello(socket.get(), params);
            (void)request_locator(socket.get());
            send_all(socket.get(), frame(HEADERS, page(id(genesis), std::span<const Block>(&candidate, 1))));
            require(get_hash(expect(socket.get(), GETBLOCK)) == id(candidate), "each outbound slot reserves a distinct requested body");
            send_all(socket.get(), std::span<const Byte>(maximum_frame).first(FRAME_BYTES + 1));
            require(until([&] { return probe.admitted_maximum_bodies.load() == 2 || release.is_set(); }) &&
                        probe.admitted_maximum_bodies.load() == 2,
                    "two slots admit maximum-length body payloads before either relinquishes its credit");
            send_all(socket.get(), std::span<const Byte>(maximum_frame).subspan(FRAME_BYTES + 1));
            require(!receive_or_close(socket.get()), "complete padded body fails canonical decoding without DONE");
        }
        auto retry = listener->accept();
        const auto served = serve_chain_page(retry.get(), params, {candidate});
        require(served.done, "a released slot receives a valid retry after its maximum-sized invalid body");
    });
    std::size_t errors = 0, successes = 0, additions = 0;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (std::holds_alternative<std::exception_ptr>(outcome.outcome)) {
            require(error_text(outcome).find("trailing") != std::string::npos,
                    "maximum frame admission remains separate from canonical block acceptance");
            ++errors;
        } else {
            additions += result(outcome).new_blocks;
            if (++successes == 2) control.request_stop();
        }
    }}, threads, probe);
    require(errors == 2 && successes == 2 && additions == 2 && probe.maximum_body_allocations >= 2,
            "both fixed entitlements release after error and distinct valid blocks are accepted exactly once");
    require(node.chain().contains(id(next)) && node.chain().contains(id(alternative)),
            "both independently downloaded competing blocks remain available");
    const auto tip = node.chain().tip();
    require(tip == id(next) || tip == id(alternative), "one equal-work sibling remains selected");
    Ledger expected; expected_apply(expected, tip == id(next) ? next : alternative); verify(node, expected, tip);
}

void oversized_body_header(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const auto next = block(genesis.header, key.owner(), params, 31);
    Listener peer("127.0.0.1");
    auto configuration = options(); configuration.connect = {peer.named()};
    RunControl control;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        auto socket = peer.accept(); server_hello(socket.get(), params); (void)request_locator(socket.get());
        send_all(socket.get(), frame(HEADERS, page(id(genesis), std::span<const Block>(&next, 1))));
        (void)expect(socket.get(), GETBLOCK);
        auto header = frame(BLOCK, encode_block(next));
        const auto size = static_cast<std::uint32_t>(MAX_BLOCK_BYTES + 1);
        for (unsigned i = 0; i < 4; ++i) header[9 + i] = static_cast<Byte>(size >> (8 * i));
        send_all(socket.get(), std::span<const Byte>(header).first(FRAME_BYTES));
        require(!receive_or_close(socket.get()), "malformed oversized body header closes before its payload");
    });
    Probe probe;
    std::size_t failures = 0;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        require(error_text(outcome).find("wire") != std::string::npos, "invalid advertised length remains a framing error");
        ++failures; control.request_stop();
    }}, threads, probe);
    require(failures == 1 && probe.largest_allocation < MAX_BLOCK_BYTES && node.chain().arrival_order().empty(),
            "invalid body length is rejected before ordinary C++ payload allocation or chain publication");
}

void continuous_catchup(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    auto funding = block(genesis.header, alice.owner(), params, 40);
    funding.transactions.front().outputs = {{20 * COIN, ML_DSA_65, alice.owner()},
        {20 * COIN, ML_DSA_65, alice.owner()}, {10 * COIN, ML_DSA_65, alice.owner()}};
    funding.header.merkle = merkle_root(funding.transactions); mine_header(funding.header, params);
    const auto& reward = funding.transactions.front();
    const auto funding_id = transaction_id(reward);
    const auto recovered = spend({funding_id, 0}, reward.outputs[0], alice, bob.owner(), 1000);
    const auto remote_payment = spend({funding_id, 1}, reward.outputs[1], alice, bob.owner(), 2000);
    const auto pending = spend({funding_id, 2}, reward.outputs[2], alice, bob.owner(), 5000);
    std::vector<Block> old_branch{funding};
    old_branch.push_back(block(funding.header, alice.owner(), params, 41, {recovered}, 1000));
    while (old_branch.size() < 5) old_branch.push_back(block(old_branch.back().header, alice.owner(), params, 40 + old_branch.size()));
    std::vector<Block> remote{funding};
    remote.push_back(block(funding.header, bob.owner(), params, 50));
    remote.push_back(block(remote.back().header, bob.owner(), params, 51, {remote_payment}, 2000));
    while (remote.size() < 37) remote.push_back(block(remote.back().header, bob.owner(), params, 50 + remote.size()));
    Ledger old_state, expected;
    for (const auto& value : old_branch) expected_apply(old_state, value);
    for (const auto& value : remote) expected_apply(expected, value);
    {
        persistent_test::ConnectionCapture capture;
        Node node(directory, params);
        for (const auto& value : old_branch) node.accept_block(value);
        node.submit(pending);
        Listener peer("::1");
        auto configuration = options(); configuration.connect = {peer.named()}; configuration.sync.max_blocks = 3;
        RunControl control;
        Threads threads([&] { control.request_stop(); });
        threads.add([&] {
            auto socket = peer.accept();
            const auto served = serve_chain_page(socket.get(), params, remote);
            require(!served.done && served.requested == std::vector<Hash>{id(remote[1]), id(remote[2]), id(remote[3])},
                    "first bounded pass persists three bodies on a still-losing branch");
        });
        Probe probe; probe.database = capture.get();
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
            require(result(outcome).stop == SyncStop::block_limit && result(outcome).new_blocks == 3,
                    "runtime returns the same partial block-limit result as one-shot synchronization");
            control.request_stop();
        }}, threads, probe);
        verify(node, old_state, id(old_branch.back()));
        require(node.chain().contains(id(remote[3])) && node.pending().size() == 1,
                "partial losing progress and pending state survive a normal runtime stop");
    }
    {
        persistent_test::ConnectionCapture capture;
        Node node(directory, params);
        require(node.loaded_chainstate() && node.chain().contains(id(remote[3])) && node.chain().ledger() == old_state,
                "a fresh process-equivalent Node load retains partial competing history");
        Listener peer("::1");
        auto configuration = options();
        configuration.listen = {free_endpoint("127.0.0.1")};
        configuration.connect = {peer.named()};
        configuration.sync.max_blocks = 5;
        RunControl control;
        Event operational, progress, complete;
        Threads threads([&] { progress.set(); complete.set(); control.request_stop(); });
        threads.add([&] {
            std::size_t connections = 0;
            bool done = false;
            while (!done && connections++ < 16) {
                auto socket = peer.accept();
                const auto served = serve_chain_page(socket.get(), params, remote);
                done = served.done && !served.more;
            }
            require(done && connections > 2, "catch-up spans several independently bounded connections and passes");
        });
        std::atomic<unsigned> inbound{0};
        threads.add([&] {
            require(operational.wait() && progress.wait(), "inbound checks follow useful partial outbound progress");
            for (unsigned i = 0; i < 3; ++i) {
                auto socket = connect(configuration.listen.front()); client_hello(socket.get(), params);
                const std::array<Hash, 1> anchor{id(genesis)};
                send_all(socket.get(), frame(GETHEADERS, locator(anchor)));
                const auto headers = expect(socket.get(), HEADERS);
                require(get_hash(std::span<const Byte>(headers).first(HASH_BYTES)) == id(genesis) &&
                            get32(std::span<const Byte>(headers).subspan(HASH_BYTES + 1)) > 0,
                        "continuous catch-up retains useful inbound header service");
                const auto header = decode_header(std::span<const Byte>(headers).subspan(HASH_BYTES + 5, BLOCK_HEADER_BYTES));
                send_all(socket.get(), frame(GETBLOCK, block_id(header)));
                require(block_id(decode_block(expect(socket.get(), BLOCK)).header) == block_id(header),
                        "inbound body service remains internally consistent while outbound tips change");
                send_all(socket.get(), frame(DONE, {})); ++inbound;
            }
            require(complete.wait(), "repeated passes eventually reach the configured peer tip");
            control.request_stop();
        });
        std::size_t passes = 0, added = 0;
        Probe probe; probe.database = capture.get();
        drive(node, configuration, control, {[&] { operational.set(); }, [&](PeerSyncOutcome outcome) {
            const auto& value = result(outcome);
            require(value.new_blocks <= 5 && (value.stop == SyncStop::block_limit || value.stop == SyncStop::complete),
                    "every repeated pass keeps its own configured unknown-body budget");
            ++passes; added += value.new_blocks; progress.set();
            if (value.stop == SyncStop::complete) complete.set();
        }}, threads, probe);
        require(passes > 2 && added == remote.size() - 4 && inbound == 3,
                "restart resumes all remaining unknown bodies without starving useful inbound sessions");
        verify(node, expected, id(remote.back()));
        require(node.pending().size() == 2 && transaction_id(node.pending()[0]) == transaction_id(pending) &&
                    transaction_id(node.pending()[1]) == transaction_id(recovered),
                "later winning branch preserves pending priority and recovers its disconnected signed payment");
        persistent_test::Database stored(directory);
        for (const auto& value : remote) {
            LedgerDelta expected_delta;
            for (const auto& transaction : value.transactions) {
                const auto identifier = transaction_id(transaction);
                expected_delta.transaction_ids.insert(identifier);
                for (std::uint32_t output = 0; output < transaction.outputs.size(); ++output)
                    expected_delta.created.emplace(OutPoint{identifier, output},
                        Coin{transaction.outputs[output], value.header.height, transaction.coinbase});
            }
            if (value.header.height == 3)
                expected_delta.spent.emplace(OutPoint{funding_id, 1}, Coin{reward.outputs[1], 1, true});
            require(*node.chain().delta(id(value)) == expected_delta &&
                        stored.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(value))) ==
                            persistent_test::stored_delta(expected_delta),
                    "downloaded reward/payment undo has exactly the fixture's coins, heights and introduced identifiers");
        }
    }
    Node reopened(directory, params);
    require(reopened.chain().ledger() == expected && reopened.pending().size() == 2,
            "complete catch-up and recovered pending transactions survive another restart");
    const auto mined = reopened.mine(alice.owner());
    require(mined.transactions.size() == 3 && mined.transactions.front().outputs.front().amount == 50 * COIN + 6000 &&
                reopened.pending().empty(), "recovered payments remain independently mineable with exact combined fees");
    expected_apply(expected, mined); verify(reopened, expected, id(mined));
}

void omitted_branch_during_stop(const std::filesystem::path& directory, const KeyPair& key) {
    const auto first = block(genesis.header, key.owner(), params, 201);
    const auto second = block(first.header, key.owner(), params, 202);
    const auto third = block(second.header, key.owner(), params, 203);
    const auto late = block(first.header, key.owner(), params, 204);
    {
        Node node(directory, params, ChainstateMode::persistent_branches);
        for (const auto* candidate : {&first, &second, &third}) node.accept_block(*candidate);
    }
    { Node node(directory, params, ChainstateMode::block_metadata); }
    { Node node(directory, params, ChainstateMode::separate_bodies); }
    RestartAnchor anchor;
    {
        Node node(directory, params, ChainstateMode::undo_omissions);
        anchor = node.restart_anchor();
    }
    const auto prune = Chainstate::prune_branch_state(directory, params, anchor, 1, 2, [&](const auto& consume) {
        for (const auto* candidate : {&first, &second, &third})
            consume(*candidate, block_body_checksum(encode_block(*candidate)));
    });
    require(prune.omitted_roots == 1, "the older parent is explicitly omitted");

    for (const bool inbound : {false, true}) {
        persistent_test::ConnectionCapture capture;
        Node node(directory, params, ChainstateMode::normal, {}, unix_time, anchor);
        RunControl control;
        Listener remote("127.0.0.1");
        const auto local = free_endpoint("127.0.0.1");
        auto configuration = options();
        Event ready;
        Threads threads([&] { ready.set(); control.request_stop(); });
        if (inbound) {
            configuration.listen = {local};
            threads.add([&] {
                require(ready.wait(), "the pruned node is listening");
                auto socket = connect(local);
                send_all(socket.get(), frame(HELLO, hello(params)));
                expect(socket.get(), HELLO);
                send_all(socket.get(), frame(11, encode_header(late.header)));
                require(get_hash(expect(socket.get(), GETBLOCK)) == id(late), "the offer requests the late body");
                send_all(socket.get(), frame(BLOCK, encode_block(late)));
                require(!receive_or_close(socket.get()), "shutdown closes the unaccepted offer");
            });
        } else {
            configuration.connect = {remote.named()};
            threads.add([&] {
                auto socket = remote.accept();
                server_hello(socket.get(), params);
                (void)request_locator(socket.get());
                send_all(socket.get(), frame(HEADERS, page(id(first), std::span<const Block>(&late, 1))));
                require(get_hash(expect(socket.get(), GETBLOCK)) == id(late), "sync requests the late body");
                send_all(socket.get(), frame(BLOCK, encode_block(late)));
                require(!receive_or_close(socket.get()), "shutdown closes the blocked sync pass");
            });
        }
        struct StopTrace {
            RunControl& control;
            unsigned hits = 0;
        } trace{control};
        const auto observe = [](unsigned kind, void* context, void* statement, void*) noexcept {
            const auto* sql = kind == SQLITE_TRACE_STMT ? sqlite3_sql(static_cast<sqlite3_stmt*>(statement)) : nullptr;
            if (sql && std::string_view(sql).starts_with("SELECT marker FROM branch_omissions")) {
                auto& state = *static_cast<StopTrace*>(context);
                ++state.hits;
                state.control.request_stop();
            }
            return 0;
        };
        require(sqlite3_trace_v2(capture.get(), SQLITE_TRACE_STMT, observe, &trace) == SQLITE_OK,
                "install the stop hook at omitted-parent lookup");
        const auto unset = [](sqlite3* database) { sqlite3_trace_v2(database, 0, nullptr, nullptr); };
        const std::unique_ptr<sqlite3, decltype(unset)> restore(capture.get(), unset);
        Probe probe;
        probe.database = capture.get();
        drive(node, configuration, control, {[&] { ready.set(); }, {}}, threads, probe);
        require(trace.hits == 1 && node.restart_anchor() == anchor && !node.chain().contains(id(late)),
                "a checked omission racing with stop leaves the store usable and the candidate unaccepted");
    }

    Node node(directory, params, ChainstateMode::normal, {}, unix_time, anchor);
    const auto local = free_endpoint("127.0.0.1");
    auto configuration = options();
    configuration.listen = {local};
    RunControl control;
    Event ready;
    Threads threads([&] { ready.set(); control.request_stop(); });
    threads.add([&] {
        require(ready.wait(), "the pruned node is listening again");
        bool blocked = false;
        require(until([&] {
            auto socket = connect(local);
            client_hello(socket.get(), params);
            send_all(socket.get(), frame(11, encode_header(late.header)));
            require(get_hash(expect(socket.get(), GETBLOCK)) == id(late), "the offer requests the late body");
            send_all(socket.get(), frame(BLOCK, encode_block(late)));
            const auto response = receive(socket.get());
            if (response.type == FAILURE) {
                blocked = true;
                return false;
            }
            require(response.type == ACK && get_hash(response.payload) == id(late), "the retry accepts the fork");
            return true;
        }), "the listener repairs the omitted parent using only local bodies");
        require(blocked, "the original offer encountered the omission");
        control.request_stop();
    });
    Probe probe;
    drive(node, configuration, control, {[&] { ready.set(); }, {}}, threads, probe);
    require(node.chain().tip() == id(third) && node.chain().contains(id(late)) && probe.connect_calls == 0,
            "repair accepts the inactive branch without an outbound connection or selected-tip change");
    node.verify();
}

template<class Reply>
void serve_recovery_requests(const Listener& listener, const ConsensusParams& rules,
                             const Event& finished, Reply reply) {
    while (!finished.is_set()) {
        pollfd descriptor{listener.get(), POLLIN, 0};
        const auto ready_count = ::poll(&descriptor, 1, 20);
        if (ready_count < 0 && errno != EINTR) throw Error("history test listener failed");
        if (ready_count <= 0 || finished.is_set()) continue;
        auto socket = listener.accept();
        server_hello(socket.get(), rules);
        reply(socket.get(), receive(socket.get()));
    }
}

auto recovery_archive(const branch_test::Forks& fixture) {
    return [&fixture](const auto& consume) {
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3, &fixture.a4,
                                  &fixture.b2, &fixture.b3, &fixture.b4})
            consume(*block, block_body_checksum(encode_block(*block)));
    };
}

RestartAnchor stage_recovery_fork(const std::filesystem::path& directory, const branch_test::Forks& fixture) {
    const auto& rules = branch_test::params;
    {
        Node node(directory, rules, ChainstateMode::persistent_branches);
        fixture.before_win(node);
    }
    { Node node(directory, rules, ChainstateMode::block_metadata); }
    { Node node(directory, rules, ChainstateMode::separate_bodies); }
    RestartAnchor anchor;
    {
        Node node(directory, rules, ChainstateMode::undo_omissions);
        anchor = node.restart_anchor();
    }
    const auto pruned = Chainstate::prune_history(directory, rules, anchor, 1, recovery_archive(fixture));
    require(pruned.through_height == 3 && pruned.omitted_bodies == 5 && pruned.omitted_undo == 5,
            "prune removes bodies and undo below the recent window on both branches");
    return anchor;
}

void live_branch_undo_corruption(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto& rules = branch_test::params;
    const branch_test::Forks fixture(alice, bob);
    const auto source = directory / "source";
    const auto anchor = stage_recovery_fork(source, fixture);
    Chainstate::prune_branch_state(source, rules, anchor, 1, 4, recovery_archive(fixture));
    {
        Node ready(source, rules, ChainstateMode::normal, {}, unix_time, anchor, false,
                   OmittedBodyPolicy::allow_anchored);
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3})
            ready.restore_omitted_body(*block);
    }
    const auto target = id(fixture.a3);
    const auto condition = " WHERE id=" + persistent_test::blob(target);
    for (unsigned kind = 0; kind < 8; ++kind) {
        const auto path = directory / std::to_string(kind);
        std::filesystem::copy(source, path, std::filesystem::copy_options::recursive);
        {
            persistent_test::ConnectionCapture capture;
            Node node(path, rules, ChainstateMode::normal, {}, unix_time, anchor, false,
                      OmittedBodyPolicy::allow_anchored);
            const auto& selected = node.chain();
            persistent_test::Database db(path);
            const auto original = db.bytes("SELECT undo FROM blocks" + condition);
            const auto work = db.bytes("SELECT work FROM blocks" + condition);
            const auto state_hash = db.bytes("SELECT state_hash FROM blocks" + condition);
            const auto arrival = db.scalar("SELECT arrival FROM blocks" + condition);
            if (kind < 2) {
                auto damaged = kind == 0 ? original : persistent_test::stored_delta(fixture.deltas.at(target));
                damaged.back() ^= 1;
                db.execute("UPDATE blocks SET undo=" + persistent_test::blob(damaged) + condition);
            } else if (kind == 2) {
                db.execute("UPDATE blocks SET work=zeroblob(64)" + condition);
            } else if (kind == 3) {
                db.execute("UPDATE blocks SET state_hash=zeroblob(48)" + condition);
            } else if (kind == 4) {
                db.execute("UPDATE blocks SET arrival=arrival+1000" + condition);
            } else {
                const auto action = kind == 5 ? "SELECT RAISE(ABORT,'undo retention interrupted');"
                    : kind == 6 ? "SELECT RAISE(IGNORE);"
                                : "UPDATE metadata SET value=value WHERE key='tip';";
                db.execute(std::string("CREATE TRIGGER undo_retention_fault ") + (kind == 7 ? "AFTER" : "BEFORE") +
                    " UPDATE OF undo ON blocks WHEN NEW.id=" + persistent_test::blob(target) +
                    " BEGIN " + action + " END");
            }
            const auto rows = [&](const char* sql) {
                persistent_test::Query query(db.handle, sql);
                std::vector<std::pair<Bytes, Bytes>> values;
                while (query.row()) values.emplace_back(query.bytes(0), query.bytes(1));
                return values;
            };
            const auto undos = rows("SELECT id,undo FROM blocks ORDER BY id");
            const auto nodes = rows("SELECT hash,node FROM branch_nodes ORDER BY hash");
            const auto markers = rows("SELECT block_id,marker FROM branch_omissions ORDER BY block_id");
            const auto roots = rows("SELECT block_id,root FROM branch_roots ORDER BY block_id");
            const auto recover = [&] { node.restore_omitted_branch(target); };
            if (kind == 4 || kind == 5)
                persistent_test::rejects("live recovery rejects broken body joins and interrupted SQL", recover,
                                         kind == 5 ? "undo retention interrupted" : "");
            else
                persistent_test::operational_rejection("live recovery authenticates rows changed after load", recover);
            require(rows("SELECT id,undo FROM blocks ORDER BY id") == undos &&
                        rows("SELECT hash,node FROM branch_nodes ORDER BY hash") == nodes &&
                        rows("SELECT block_id,marker FROM branch_omissions ORDER BY block_id") == markers &&
                        rows("SELECT block_id,root FROM branch_roots ORDER BY block_id") == roots,
                    "a later row or SQL failure rolls back earlier undo, node and marker writes");
            require(db.tip() == id(fixture.a4) && selected.tip() == id(fixture.a4) &&
                        !selected.contains(id(fixture.b5)),
                    "failed maintenance cannot publish a candidate or change the selected tip");
            db.ledger(fixture.states.at(id(fixture.a4)));
            persistent_test::require_closed(capture.get());
            if (kind >= 5) db.execute("DROP TRIGGER undo_retention_fault");
            db.execute("UPDATE blocks SET undo=" + persistent_test::blob(original) +
                       ",work=" + persistent_test::blob(work) + ",state_hash=" + persistent_test::blob(state_hash) +
                       ",arrival=" + std::to_string(arrival) + condition);
        }
        {
            Node node(path, rules, ChainstateMode::normal, {}, unix_time, anchor, false,
                      OmittedBodyPolicy::allow_anchored);
            node.restore_omitted_branch(target);
            persistent_test::Database db(path);
            for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.a3})
                require(db.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(*block))) ==
                            persistent_test::stored_delta(fixture.deltas.at(id(*block))),
                        "reopening and retrying materializes only exact fully validated undo");
            require(node.chain().tip() == id(fixture.a4) && node.restart_anchor() == anchor &&
                        db.scalar("SELECT count(*) FROM branch_omissions") == 2,
                    "successful maintenance preserves the anchor and unrelated omitted branches");
        }
    }
}

void automatic_history_recovery(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob,
                                bool prune_branches = false) {
    constexpr Byte by_id = 13, unavailable_reply = 14, body_session = 15;
    const auto& rules = branch_test::params;
    const branch_test::Forks fixture(alice, bob);
    const auto anchor = stage_recovery_fork(directory, fixture);
    const auto archive = recovery_archive(fixture);
    std::vector omitted{&fixture.a2, &fixture.a3, &fixture.b2, &fixture.b3};
    if (prune_branches) {
        const auto trees = Chainstate::prune_branch_state(directory, rules, anchor, 1, 4, archive);
        require(trees.omitted_roots == 5, "branch pruning leaves a replay range with multiple omitted trees");
        omitted.push_back(&fixture.funding);

        const auto partial = directory.parent_path() / "branch-range-missing-body";
        std::filesystem::copy(directory, partial, std::filesystem::copy_options::recursive);
        Node waiting(partial, rules, ChainstateMode::normal, {}, unix_time, anchor, false,
                     OmittedBodyPolicy::allow_anchored);
        persistent_test::Database db(partial);
        try {
            waiting.restore_omitted_branch(id(fixture.a2), id(fixture.a3));
            require(false, "branch replay must wait for the required bodies");
        } catch (const BlockBodyUnavailable& missing) {
            require(missing.id == id(fixture.funding) &&
                    missing.recovery == std::vector<Hash>{id(fixture.funding), id(fixture.a2)},
                    "branch replay reports each required omission in ancestor order");
        }
        require(db.scalar("SELECT count(*) FROM branch_omissions") == 5 &&
                    db.scalar("SELECT count(*) FROM blocks WHERE length(undo)=60") == 5 &&
                    waiting.restart_anchor() == anchor,
                "missing-body preflight leaves undo, trees and accepted history intact");
        waiting.restore_omitted_body(fixture.funding);
        waiting.restore_omitted_body(fixture.a2);
        waiting.restore_omitted_branch(id(fixture.a2), id(fixture.a3));
        require(db.scalar("SELECT count(*) FROM branch_omissions") == 3 &&
                db.scalar("SELECT count(*) FROM branch_omissions WHERE block_id=" +
                          persistent_test::blob(id(fixture.a3))) == 1,
                "a missing look-ahead body leaves its tree omitted and the required prefix repaired");
        for (const auto* block : {&fixture.funding, &fixture.a2})
            require(db.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(*block))) ==
                        persistent_test::stored_delta(fixture.deltas.at(id(*block))),
                    "live tree replay retains the exact independently specified undo bytes");
        const auto& delta = fixture.deltas.at(id(fixture.a2));
        const auto marker = branch_test::mark_undo_omitted(db, id(fixture.a2),
            delta.spent.size() + delta.created.size() + delta.transaction_ids.size());
        waiting.restore_omitted_branch(id(fixture.a2), id(fixture.a3));
        require(db.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(fixture.a2))) == marker &&
                    db.scalar("SELECT count(*) FROM branch_omissions") == 3 &&
                    waiting.chain().tip() == id(fixture.a4) && waiting.restart_anchor() == anchor,
                "an already materialized target does not schedule undo-only work or expand look-ahead");
        waiting.restore_omitted_body(fixture.b2);
        waiting.restore_omitted_branch(id(fixture.b2), id(fixture.a3));
        require(db.scalar("SELECT count(*) FROM branch_omissions") == 2 && waiting.restart_anchor() == anchor,
                "a look-ahead on another lineage cannot change the replay range or accepted history");
    }
    persistent_test::ConnectionCapture capture;
    Node node(directory, rules, ChainstateMode::normal, {}, unix_time, anchor, false,
              OmittedBodyPolicy::allow_anchored);
    auto excessive_reward = fixture.b5;
    ++excessive_reward.transactions.front().outputs.front().amount;
    excessive_reward.header.merkle = merkle_root(excessive_reward.transactions);
    mine_header(excessive_reward.header, rules);
    try {
        node.accept_block(excessive_reward);
        require(false, "a candidate with an excessive subsidy must fail validation");
    } catch (const ConsensusViolation&) {
        require(node.restart_anchor() == anchor,
                "an invalid candidate cannot trigger body recovery or alter accepted history");
    }
    Listener winning_peer("127.0.0.1"), history_peer("::1");
    auto configuration = options();
    configuration.max_outbound = 1;
    configuration.sync.max_bytes = 64 * 1024;
    configuration.connect = {winning_peer.named(), history_peer.named()};
    configuration.sync_only = configuration.connect;
    const auto listening = free_endpoint("127.0.0.1");
    configuration.listen = {listening};
    RunControl control;
    Event finished, transfer_waits, inbound_served;
    Threads threads([&] { finished.set(); control.request_stop(); });
    std::size_t unavailable = 0, recovery_requests = 0, winner_downloads = 0;
    std::size_t winner_probes = 0, archive_probes = 0, continuations = 0;
    bool cut_session_budget = false, sent_wrong_body = false;
    std::set<Hash> requested_bodies;
    const std::array fork{fixture.b2, fixture.b3, fixture.b4, fixture.b5};
    threads.add([&] {
        serve_recovery_requests(winning_peer, rules, finished, [&](int fd, const Message& message) {
            if (message.type == body_session) {
                ++winner_probes;
                send_all(fd, frame(FAILURE, {}));
                return;
            }
            if (message.type == by_id) {
                ++unavailable;
                send_all(fd, frame(unavailable_reply, message.payload));
                return;
            }
            require(message.type == GETHEADERS, "winning peer receives either sync or a by-ID request");
            send_all(fd, frame(HEADERS, page(id(fixture.funding), fork)));
            if (const auto request = receive_or_close(fd); request && request->type != DONE) {
                require(request->type == GETBLOCK && get_hash(request->payload) == id(fixture.b5),
                        "the retry requests the same winning candidate");
                send_all(fd, frame(BLOCK, encode_block(fixture.b5)));
                ++winner_downloads;
                (void)receive_or_close(fd);
            }
        });
    });
    threads.add([&] {
        serve_recovery_requests(history_peer, rules, finished, [&](int fd, const Message& message) {
            if (message.type == GETHEADERS) {
                send_all(fd, frame(HEADERS, page(id(fixture.genesis), {})));
                expect(fd, DONE);
                return;
            }
            const bool session = message.type == body_session;
            if (session) {
                ++archive_probes;
                if (!prune_branches) {
                    send_all(fd, frame(FAILURE, {}));
                    return;
                }
            }
            std::optional<Message> request = message;
            bool continued = false;
            while (request) {
                require(request->type == by_id || request->type == body_session,
                        "fallback peer receives an independent historical request");
                const auto requested = get_hash(request->payload);
                requested_bodies.insert(requested);
                const auto block = std::ranges::find_if(omitted, [&](const auto* value) {
                    return id(*value) == requested;
                });
                require(block != omitted.end(), "the request names an exact omitted block");
                auto body = encode_block(**block);
                if (++recovery_requests == 1) {
                    transfer_waits.set();
                    require(inbound_served.wait(), "inbound service progresses while recovery waits for its body");
                }
                if ((!prune_branches && recovery_requests == 3) ||
                    (prune_branches && continued && !cut_session_budget)) {
                    // For a continued session the advertised payload would
                    // just fit on a fresh connection with no earlier reply.
                    const auto first_exchange = 2 * frame(HELLO, hello(rules)).size() +
                        frame(by_id, request->payload).size() + FRAME_BYTES;
                    body.resize(configuration.sync.max_bytes - (continued ? first_exchange : 0));
                    cut_session_budget = continued;
                    const auto response = frame(BLOCK, body);
                    const auto deadline = Clock::now() + 3s;
                    send_all(fd, std::span(response).first(FRAME_BYTES), deadline);
                    ready(fd, POLLIN, deadline);
                    Byte unused{};
                    require(::recv(fd, &unused, 1, MSG_DONTWAIT) == 0,
                            "the cumulative frame allowance closes the request before its body arrives");
                    return;
                }
                if (!sent_wrong_body && (!prune_branches || cut_session_budget)) {
                    body.back() ^= 1;
                    sent_wrong_body = true;
                }
                send_all(fd, frame(BLOCK, body));
                if (!session) return;
                request = receive_or_close(fd);
                if (request) {
                    ++continuations;
                    continued = true;
                    persistent_test::Database db(directory);
                    require(db.scalar("SELECT count(*) FROM blocks JOIN block_bodies USING(arrival) WHERE id=" +
                                      persistent_test::blob(requested) + " AND block_bodies.body IS NOT NULL") == 1,
                            "a session asks for its next body only after the verified prefix is durable");
                }
            }
        });
    });
    threads.add([&] {
        require(transfer_waits.wait(Clock::now() + 10s), "runtime reaches the fallback body peer");
        persistent_test::Database db(directory);
        db.execute("BEGIN IMMEDIATE");
        require(db.tip() == id(fixture.a4), "recovery network waits leave the write slot free and tip unchanged");
        db.execute("ROLLBACK");
        auto socket = connect(listening);
        client_hello(socket.get(), rules);
        send_all(socket.get(), frame(by_id, id(fixture.a4)));
        require(expect(socket.get(), BLOCK) == encode_block(fixture.a4),
                "runtime serves exact retained bytes while a recovery request is outstanding");
        inbound_served.set();
        require(finished.wait(Clock::now() + 10s), "runtime restores both omissions and retries the winner");
    });
    std::set<Hash> needed, missing_branches;
    std::size_t body_batches = 0;
    bool won = false;
    Probe probe;
    probe.database = capture.get();
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (outcome.endpoint != winning_peer.named()) return;
        if (const auto* failure = std::get_if<std::exception_ptr>(&outcome.outcome)) {
            try { std::rethrow_exception(*failure); }
            catch (const BlockBodyUnavailable& missing) {
                ++body_batches;
                require(!missing.recovery.empty() && missing.recovery.front() == missing.id,
                        "the blocked fork reports its required body group");
                needed.insert(missing.recovery.begin(), missing.recovery.end());
                require(node.chain().tip() == id(fixture.a4) && !node.chain().contains(id(fixture.b5)),
                        "missing history defers the winning candidate without publishing it");
            } catch (const BranchStateUnavailable& missing) {
                missing_branches.insert(missing.id);
                if (missing.id == id(fixture.b2))
                    require(missing.replay_through == id(fixture.b3),
                            "the blocked reconnect supplies the last accepted parent on its own path");
                require(node.restart_anchor() == anchor && !node.chain().contains(id(fixture.b5)),
                        "missing parent trees leave accepted history unchanged");
            }
        } else if (node.chain().tip() == id(fixture.b5)) {
            won = true;
            finished.set();
            control.request_stop();
        }
    }}, threads, probe);
    std::set<Hash> expected_bodies;
    for (const auto* body : omitted) expected_bodies.insert(id(*body));
    auto fork_bodies = expected_bodies;
    fork_bodies.erase(id(fixture.funding));
    require(won && requested_bodies == expected_bodies &&
                unavailable != 0 && recovery_requests == omitted.size() + 2 &&
                body_batches == 1 && needed == fork_bodies && winner_downloads >= missing_branches.size() + 2,
            "the runtime fetches bodies from both branches before retrying the winner");
    require(winner_probes == 1 && archive_probes != 0 &&
            (prune_branches ? cut_session_budget && continuations > 0
                            : archive_probes == 1 && continuations == 0),
            "archive peers can stream bodies while legacy peers need only one compatibility probe");
    require(probe.max_active_sockets <= 3, "one outbound slot covers both sync and by-ID recovery");
    branch_test::pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
    if (prune_branches) {
        require(missing_branches.contains(id(fixture.a2)) && missing_branches.contains(id(fixture.b2)),
                "the winning fork required repair on both accepted branches");
        require(!node.restore_omitted_body(fixture.funding), "the common ancestor was restored for branch replay");
        persistent_test::Database db(directory);
        require(db.scalar("SELECT count(*) FROM branch_omissions") == 1 &&
                db.scalar("SELECT count(*) FROM branch_omissions WHERE block_id=" +
                          persistent_test::blob(id(fixture.a3))) == 1,
                "one replay fills both consecutive parents on the candidate branch");
        for (const auto* block : {&fixture.funding, &fixture.a2, &fixture.b2, &fixture.b3})
            require(db.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(*block))) ==
                        persistent_test::stored_delta(fixture.deltas.at(id(*block))),
                    "automatic recovery retains validated undo on both repaired lineages");
        require(db.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(fixture.a3))).size() == 60,
                "an unreplayed tree keeps its undo omission");
        node.restore_omitted_branch(id(fixture.a3));
        require(db.bytes("SELECT undo FROM blocks WHERE id=" + persistent_test::blob(id(fixture.a3))) ==
                    persistent_test::stored_delta(fixture.deltas.at(id(fixture.a3))),
                "later recovery materializes the remaining lineage's original undo");
    } else {
        require(missing_branches.empty() && winner_downloads == 2,
                "body-only pruning retries the winning candidate once after the whole group completes");
        require(node.restore_omitted_body(fixture.funding), "the common-ancestor body remained omitted during the fork");
        persistent_test::Database db(directory);
        require(db.scalar("SELECT count(*) FROM blocks WHERE length(undo)=60") == 5,
                "body-only recovery and demand undo replay do not materialize unrelated records");
    }
    verify(node, fixture.states.at(id(fixture.b5)), id(fixture.b5));
}

void parallel_history_recovery(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob,
                               bool prune_branches = false) {
    constexpr Byte by_id = 13, body_session = 15;
    const auto& rules = branch_test::params;
    const branch_test::Forks fixture(alice, bob);
    const auto anchor = stage_recovery_fork(directory, fixture);
    if (prune_branches)
        require(Chainstate::prune_branch_state(directory, rules, anchor, 1, 4,
                    recovery_archive(fixture)).omitted_roots == 5,
                "the accepted parent needs replay from genesis");
    Node node(directory, rules, ChainstateMode::normal, {}, unix_time, anchor, false,
              OmittedBodyPolicy::allow_anchored);
    Listener winner("127.0.0.1"), archive("::1"), ordinary("127.0.0.1");
    auto configuration = options();
    configuration.connect = {winner.named(), archive.named(), ordinary.named()};
    configuration.sync_only = configuration.connect;
    configuration.max_outbound = 3;
    configuration.sync.max_duration = 15s;
    configuration.service.idle_timeout = 15s;
    RunControl control;
    Event finished, stalled, second_requested, ordinary_done, committed;
    Threads threads([&] { finished.set(); control.request_stop(); });
    const auto new_side_block = branch_test::candidate(fixture.b3.header, bob.owner(), 16);
    const auto target = id(prune_branches ? new_side_block : fixture.b5);
    const auto fork = prune_branches ? std::vector{fixture.b2, fixture.b3, new_side_block}
                                     : std::vector{fixture.b2, fixture.b3, fixture.b4, fixture.b5};
    const auto required = prune_branches ? std::vector{&fixture.funding, &fixture.b2, &fixture.b3}
                                         : std::vector{&fixture.a2, &fixture.a3, &fixture.b2, &fixture.b3};
    std::set<Hash> primary_ids, archive_ids;
    Hash held{};
    const auto send_body = [&](int fd, const Message& request) {
        require(request.type == by_id || request.type == body_session, "the recovery uses the by-ID protocol");
        const auto key = get_hash(request.payload);
        const auto found = std::ranges::find_if(required, [&](const Block* body) { return id(*body) == key; });
        require(found != required.end(), "the archive request names a required omitted body");
        send_all(fd, frame(BLOCK, encode_block(**found)));
    };
    const auto empty_pass = [&](int fd) {
        send_all(fd, frame(HEADERS, page(id(fixture.genesis), {})));
        expect(fd, DONE);
    };
    threads.add([&] {
        serve_recovery_requests(winner, rules, finished, [&](int fd, const Message& request) {
            if (request.type == GETHEADERS) {
                send_all(fd, frame(HEADERS, page(id(fixture.funding), fork)));
                require(get_hash(expect(fd, GETBLOCK)) == target, "sync asks for the new block");
                send_all(fd, frame(BLOCK, encode_block(fork.back())));
                (void)receive_or_close(fd);
                return;
            }
            std::optional<Message> next = request;
            while (next) {
                const auto key = get_hash(next->payload);
                require(primary_ids.insert(key).second, "the first archive receives each block ID once");
                if (!stalled.is_set()) {
                    held = key;
                    stalled.set();
                    require(committed.wait(), "another archive commits a body while the first transfer is stalled");
                }
                send_body(fd, *next);
                if (request.type != body_session) return;
                next = receive_or_close(fd);
            }
        });
    });
    threads.add([&] {
        serve_recovery_requests(archive, rules, finished, [&](int fd, const Message& request) {
            if (request.type == GETHEADERS) { empty_pass(fd); return; }
            require(stalled.wait(), "the first historical connection starts");
            second_requested.set();
            require(ordinary_done.wait(), "ordinary synchronization completes during both archive requests");
            std::optional<Message> next = request;
            while (next) {
                const auto key = get_hash(next->payload);
                require(key != held && archive_ids.insert(key).second,
                        "the other archive receives a distinct block ID for each request");
                send_body(fd, *next);
                require(request.type == body_session, "the archive can continue the queued batch");
                next = receive_or_close(fd);
                if (!committed.is_set()) {
                    require(next.has_value(), "the runtime continues after making the first body durable");
                    persistent_test::Database db(directory);
                    const auto disk_has_body = [&](const Hash& block) {
                        return db.scalar("SELECT count(*) FROM blocks JOIN block_bodies USING(arrival) WHERE id=" +
                                         persistent_test::blob(block) + " AND block_bodies.body IS NOT NULL") == 1;
                    };
                    require(disk_has_body(key) && !disk_has_body(held) && db.tip() == id(fixture.a4),
                            "the later reply is durable while the first body is still in flight");
                    if (prune_branches)
                        require(held == id(fixture.funding) && db.scalar("SELECT count(*) FROM branch_omissions") == 5,
                                "branch replay waits for the entire required lineage");
                    committed.set();
                }
            }
        });
    });
    threads.add([&] {
        serve_recovery_requests(ordinary, rules, finished, [&](int fd, const Message& request) {
            require(request.type == GETHEADERS, "the spare slot carries ordinary synchronization");
            require(second_requested.wait(), "an independent archive receives a request before the first times out");
            empty_pass(fd);
            ordinary_done.set();
        });
    });
    bool blocked = false, accepted = false;
    Probe probe;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (outcome.endpoint != winner.named()) return;
        if (const auto* failure = std::get_if<std::exception_ptr>(&outcome.outcome)) {
            try { std::rethrow_exception(*failure); }
            catch (const BlockBodyUnavailable& missing) {
                require(!prune_branches && missing.recovery.size() == required.size() &&
                            node.chain().tip() == id(fixture.a4),
                        "the blocked fork registers four bodies without advancing the tip");
                blocked = true;
            } catch (const BranchStateUnavailable& missing) {
                require(prune_branches && missing.id == id(fixture.b3) && node.restart_anchor() == anchor,
                        "the candidate waits for its accepted parent's tree");
                blocked = true;
            }
        } else if (node.chain().contains(target)) {
            accepted = true;
            finished.set();
            control.request_stop();
        }
    }}, threads, probe);
    for (const auto* body : required)
        require(primary_ids.contains(id(*body)) != archive_ids.contains(id(*body)),
                "each omitted body was requested from exactly one of the peers");
    require(blocked && accepted && committed.is_set() && ordinary_done.is_set() && probe.max_active_sockets == 3,
            "two archive transfers and ordinary synchronization share three outbound slots");
    if (prune_branches) {
        persistent_test::Database db(directory);
        require(db.scalar("SELECT count(*) FROM branch_omissions WHERE block_id IN (" +
                          persistent_test::blob(id(fixture.a2)) + "," + persistent_test::blob(id(fixture.a3)) +
                          ")") == 2 && db.scalar("SELECT count(*) FROM branch_omissions") == 2,
                "branch repair restores the required lineage and leaves the unrelated roots omitted");
        require(node.chain().tip() == id(fixture.a4), "the equal-work block leaves the selected tip intact");
        return;
    }
    branch_test::pending_is(node.pending(), {transaction_id(fixture.t), transaction_id(fixture.s)});
    require(node.restore_omitted_body(fixture.funding), "the common ancestor remained omitted");
    verify(node, fixture.states.at(id(fixture.b5)), id(fixture.b5));
}

void per_peer_cursor_and_remote_reorg(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    const auto funding = block(genesis.header, alice.owner(), params, 90);
    node.accept_block(funding);
    auto parent = funding.header;
    for (std::uint64_t height = 2; height <= 5; ++height) {
        const auto candidate = block(parent, alice.owner(), params, 90 + height);
        node.accept_block(candidate); parent = candidate.header;
    }
    const auto b2 = block(funding.header, bob.owner(), params, 102);
    const auto b3 = block(b2.header, bob.owner(), params, 103);
    const auto c2 = block(funding.header, alice.owner(), params, 202);
    std::vector<Block> replacement{funding};
    while (replacement.size() < 6)
        replacement.push_back(block(replacement.back().header, bob.owner(), params, 300 + replacement.size()));
    Listener b_peer("127.0.0.1"), c_peer("::1");
    auto configuration = options();
    configuration.connect = {b_peer.named(), c_peer.named()};
    configuration.sync.max_blocks = 1;
    configuration.limit_interval = 250ms;
    configuration.refresh_interval = 250ms;
    RunControl control;
    Event b_first, c_finished;
    Threads threads([&] { b_first.set(); c_finished.set(); control.request_stop(); });
    threads.add([&] {
        {
            auto socket = b_peer.accept();
            const auto served = serve_chain_page(socket.get(), params, {funding, b2, b3});
            require(!served.done && served.requested == std::vector<Hash>{id(b2)},
                    "first peer leaves a valid but unaccepted later header outside its cursor");
        }
        {
            auto socket = b_peer.accept();
            require(c_finished.is_set(), "unrelated peer acceptance precedes this peer's next pass");
            const auto served = serve_chain_page(socket.get(), params, {funding, b2, b3});
            require(std::find(served.locator.begin(), served.locator.end(), id(b2)) != served.locator.end() &&
                        std::find(served.locator.begin(), served.locator.end(), id(b3)) == served.locator.end() &&
                        served.anchor == id(b2) && served.requested == std::vector<Hash>{id(b3)} && served.done,
                    "per-peer cursor survives another arrival and advances only through accepted or known bodies");
        }
        bool complete = false;
        for (unsigned pass = 0; pass < 6 && !complete; ++pass) {
            auto socket = b_peer.accept();
            const auto served = serve_chain_page(socket.get(), params, replacement);
            if (pass == 0) {
                require(std::find(served.locator.begin(), served.locator.end(), id(b3)) != served.locator.end() &&
                            std::find(served.locator.begin(), served.locator.end(), id(genesis)) != served.locator.end() &&
                            served.anchor != id(b3),
                        "a remote reorganization falls back from its removed cursor to known active/genesis ancestry");
            }
            complete = served.done && !served.more;
        }
        require(complete, "remote replacement branch makes progress instead of retrying one stale hash forever");
    });
    threads.add([&] {
        auto socket = c_peer.accept();
        require(b_first.wait(), "unrelated side arrival is scheduled after the first limited pass");
        require(serve_chain_page(socket.get(), params, {funding, c2}).done, "unrelated peer accepts its distinct side body");
    });
    unsigned b_passes = 0, b_completions = 0;
    Probe probe; probe.database = capture.get();
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (outcome.endpoint == c_peer.named()) { require(result(outcome).new_blocks == 1, "other peer contributes one independent arrival"); c_finished.set(); }
        else {
            const auto& value = result(outcome);
            require(value.new_blocks == 1, "cursor pass accepts exactly one new branch body");
            if (++b_passes == 1) b_first.set();
            if (value.stop == SyncStop::complete && ++b_completions == 2) control.request_stop();
        }
    }}, threads, probe);
    require(b_passes == 7 && b_completions == 2 && node.chain().contains(id(c2)),
            "all peer-specific continuations and unrelated stored history survive the final reorganization");
    Ledger expected; for (const auto& value : replacement) expected_apply(expected, value);
    verify(node, expected, id(replacement.back()));
}

void recoverable_sql_failure(const std::filesystem::path& directory, const KeyPair& alice,
                             const KeyPair& bob, SqlFailure mode) {
    const SignedUnit fixture(alice, bob, params, 400);
    persistent_test::ConnectionCapture capture;
    Node node(directory, params);
    node.accept_block(fixture.funding); node.submit(fixture.transaction);
    const auto pending_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
    Listener peer("127.0.0.1");
    auto configuration = options(); configuration.connect = {peer.named()};
    RunControl control;
    Threads threads([&] { control.request_stop(); });
    threads.add([&] {
        for (unsigned attempt = 0; attempt < 2; ++attempt) {
            auto socket = peer.accept();
            const auto served = serve_chain_page(socket.get(), params, {fixture.funding, fixture.next});
            require(served.done == (attempt == 1), "clean SQL failure closes its pass and a later pass retries the same block");
            if (attempt == 0) {
                persistent_test::Database external(directory);
                external.ledger(fixture.before);
                require(external.tip() == id(fixture.funding) && read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == pending_file,
                        "reached precommit SQL failure preserves durable coins, tip and the previous pending file");
            }
        }
    });
    SqlFault fault(capture.get(), mode);
    Probe probe; probe.database = capture.get();
    std::size_t errors = 0, successes = 0;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (const auto* failure = std::get_if<std::exception_ptr>(&outcome.outcome)) {
            bool typed = false;
            try { std::rethrow_exception(*failure); }
            catch (const CoinViewError&) { typed = true; }
            catch (const Error&) { require(mode == SqlFailure::insert_once, "coin lookup failure retains CoinViewError dynamic type"); }
            require(mode == SqlFailure::insert_once || typed, "persistent lookup failure is not a successful limit stop");
            ++errors;
        } else {
            require(result(outcome).new_blocks == 1 && result(outcome).stop == SyncStop::complete,
                    "same usable node completes a valid retry after checked rollback");
            ++successes; control.request_stop();
        }
    }}, threads, probe);
    require(fault.failures == 1 && errors == 1 && successes == 1 && node.pending().empty(),
            "actual read/write rejection is reached once and leaves correct final pending publication");
    verify(node, fixture.after, id(fixture.next));
    persistent_test::require_closed(capture.get());
}

enum class FatalCase { commit_veto, wal_error, cleanup, read_stop, completed_error_stop, allocation, acknowledged_allocation };
void fatal_sql_failure(const std::filesystem::path& directory, const KeyPair& alice,
                      const KeyPair& bob, FatalCase mode) {
    const SignedUnit fixture(alice, bob, params, 410);
    const bool new_durable = mode == FatalCase::wal_error || mode == FatalCase::acknowledged_allocation;
    const bool new_live = mode == FatalCase::acknowledged_allocation;
    const bool poisoned = mode == FatalCase::commit_veto || mode == FatalCase::wal_error || mode == FatalCase::cleanup;
    {
        persistent_test::ConnectionCapture capture;
        Node node(directory, params);
        node.accept_block(fixture.funding); node.submit(fixture.transaction);
        const auto& held_chain = node.chain();
        const auto& held_pending = node.pending();
        const auto pending_file = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        Listener failing("127.0.0.1"), other("::1");
        auto configuration = options(); configuration.connect = {failing.named(), other.named()};
        const auto alternative = block(fixture.funding.header, alice.owner(), params, 412, {fixture.transaction}, 1000);
        RunControl control;
        Event other_requested;
        Threads threads([&] { other_requested.set(); control.request_stop(); });
        threads.add([&] {
            auto socket = failing.accept(); server_hello(socket.get(), params); (void)request_locator(socket.get());
            send_all(socket.get(), frame(HEADERS, page(id(fixture.funding), std::span<const Block>(&fixture.next, 1))));
            (void)expect(socket.get(), GETBLOCK);
            require(other_requested.wait(), "another outbound body is outstanding before the local failure boundary");
            send_all(socket.get(), frame(BLOCK, encode_block(fixture.next)));
            require(!receive_or_close(socket.get()), "local unit failure closes its stream without a success DONE");
        });
        threads.add([&] {
            auto socket = other.accept(); server_hello(socket.get(), params); (void)request_locator(socket.get());
            send_all(socket.get(), frame(HEADERS, page(id(fixture.funding), std::span<const Block>(&alternative, 1))));
            require(get_hash(expect(socket.get(), GETBLOCK)) == id(alternative), "other session reaches an independent outstanding body");
            other_requested.set();
            require(!receive_or_close(socket.get()), "fatal owner error closes every outstanding peer, including an otherwise healthy one");
        });
        std::unique_ptr<SqlFault> sql;
        std::unique_ptr<AckFault> acknowledgement;
        std::unique_ptr<persistent_test::SqlAudit> allocation;
        if (mode == FatalCase::cleanup || mode == FatalCase::read_stop || mode == FatalCase::completed_error_stop)
            sql = std::make_unique<SqlFault>(capture.get(), mode == FatalCase::cleanup ? SqlFailure::refused_cleanup :
                mode == FatalCase::read_stop ? SqlFailure::read_and_stop : SqlFailure::read_once, &control);
        else if (mode == FatalCase::allocation) {
            allocation = std::make_unique<persistent_test::SqlAudit>(capture.get());
            allocation->allocation = persistent_test::AllocationSite::insert_block;
        } else {
            const auto action = mode == FatalCase::commit_veto ? AckAction::veto :
                mode == FatalCase::wal_error ? AckAction::error_after_commit : AckAction::deny_allocation;
            acknowledgement = std::make_unique<AckFault>(capture.get(), action);
        }
        Probe probe; probe.database = capture.get();
        if (mode == FatalCase::completed_error_stop) {
            struct stat wake{};
            require(::fstat(control.signal_write_fd(), &wake) == 0 && S_ISFIFO(wake.st_mode),
                    "stop-race control identifies the actual runtime wake pipe");
            probe.control = &control;
            probe.wake_device = wake.st_dev;
            probe.wake_inode = wake.st_ino;
            probe.completed_sql_failures = &sql->failures;
        }
        std::size_t reported = 0;
        bool failed = false, bad_allocation = false, typed_lookup = false;
        {
            allocation_fault::Scope restore_fault;
            try {
                drive(node, configuration, control, {{}, [&](PeerSyncOutcome) { ++reported; control.request_stop(); }}, threads, probe);
            } catch (const std::bad_alloc&) { failed = true; bad_allocation = true; }
            catch (const CoinViewError&) { failed = true; typed_lookup = true; }
            catch (const Error&) { failed = true; }
        }
        // Assertion and inspection allocations occur after the failure scope unwinds.
        require(failed && reported == 0, "poison, allocation failure and stop-overlapping local error escape the complete runtime");
        require(bad_allocation == (mode == FatalCase::allocation || mode == FatalCase::acknowledged_allocation),
                "allocation failure retains its original dynamic type and is never a peer penalty");
        if (mode == FatalCase::read_stop || mode == FatalCase::completed_error_stop)
            require(typed_lookup, "simultaneous stop cannot erase an already detected CoinViewError");
        if (mode == FatalCase::completed_error_stop)
            require(probe.stop_after_error_reads == 1 && probe.closed_at_error_stop,
                    "stop arrives after failed Node validation and checked SQL cleanup, before peer-error notification");
        if (sql) require(sql->failures == 1 && (mode != FatalCase::cleanup || sql->refused_rollbacks > 0),
                         "lookup and refused-cleanup controls reach their actual SQL operations");
        if (acknowledgement) require(acknowledgement->calls == 1, "exact commit or WAL notification is reached once");
        if (allocation) require(allocation->armed, "allocation denial is armed inside candidate preparation");
        require(held_chain.tip() == (new_live ? id(fixture.next) : id(fixture.funding)) &&
                    held_chain.ledger() == (new_live ? fixture.after : fixture.before) &&
                    held_pending.size() == (new_live ? 0U : 1U),
                "fatal runtime return preserves the correct complete live Chain and pending side of the boundary");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == pending_file,
                "failure leaves the prior complete pending file available for recovery");
        persistent_test::Database external(directory);
        external.ledger(new_durable ? fixture.after : fixture.before);
        require(external.tip() == (new_durable ? id(fixture.next) : id(fixture.funding)),
                "separate SQL reader distinguishes commit veto from error after a durable commit");
        if (poisoned) rejects([&] { (void)node.chain(); }, "reopen");
        else require(node.chain().tip() == held_chain.tip(), "clean rollback or completed publication keeps the Node usable");
    }
    Node reopened(directory, params);
    verify(reopened, new_durable ? fixture.after : fixture.before, new_durable ? id(fixture.next) : id(fixture.funding));
    require(reopened.pending().size() == (new_durable ? 0U : 1U), "fresh Node load reconciles pending membership with the observed durable state");
}

void pending_file_failure(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const SignedUnit fixture(alice, bob, params, 420);
    {
        persistent_test::ConnectionCapture capture;
        Node node(directory, params);
        node.accept_block(fixture.funding); node.submit(fixture.transaction);
        const auto prior = read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES);
        std::filesystem::rename(directory / "mempool.dat", directory / "pending.backup");
        std::filesystem::create_directory(directory / "mempool.dat");
        Listener peer("::1");
        auto configuration = options(); configuration.connect = {peer.named()};
        RunControl control;
        Threads threads([&] { control.request_stop(); });
        threads.add([&] {
            auto socket = peer.accept();
            require(!serve_chain_page(socket.get(), params, {fixture.funding, fixture.next}).done,
                    "postcommit file failure does not report a completed peer pass");
        });
        Probe probe; probe.database = capture.get();
        std::size_t errors = 0;
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
            require(error_text(outcome).find("block was saved") != std::string::npos,
                    "owned error preserves the explicit committed-block/file-publication diagnostic");
            ++errors; control.request_stop();
        }}, threads, probe);
        require(errors == 1 && node.pending().empty(), "runtime reports the file failure while retaining coherent new pending state");
        verify(node, fixture.after, id(fixture.next));
        require(read_file(directory / "pending.backup", MAX_MEMPOOL_BYTES) == prior,
                "failed separate publication preserves the previous complete pending file");
        std::filesystem::remove_all(directory / "mempool.dat");
        std::filesystem::rename(directory / "pending.backup", directory / "mempool.dat");
    }
    Node reopened(directory, params);
    require(reopened.pending().empty(), "restart filters an old pending file against the already committed block");
    verify(reopened, fixture.after, id(fixture.next));
}

void coherent_stop_after_commit(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const SignedUnit fixture(alice, bob, params, 430);
    {
        persistent_test::ConnectionCapture capture;
        Node node(directory, params);
        node.accept_block(fixture.funding); node.submit(fixture.transaction);
        Listener peer("127.0.0.1");
        auto configuration = options(); configuration.connect = {peer.named()};
        RunControl control;
        Threads threads([&] { control.request_stop(); });
        threads.add([&] {
            auto socket = peer.accept();
            require(!serve_chain_page(socket.get(), params, {fixture.funding, fixture.next}).done,
                    "stop during the block unit prevents a later socket DONE");
        });
        AckFault stop(capture.get(), AckAction::stop_after_commit, &control);
        Probe probe; probe.database = capture.get();
        std::size_t outcomes = 0;
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome) { ++outcomes; }}, threads, probe);
        require(stop.calls == 1 && outcomes == 0 && node.pending().empty(),
                "stop requested by WAL acknowledgement finishes Chain and pending publication without inventing a completed pass");
        require(read_file(directory / "mempool.dat", MAX_MEMPOOL_BYTES) == Bytes(4, 0),
                "executing Node unit finishes its ordinary pending-file publication before shutdown");
        verify(node, fixture.after, id(fixture.next));
        persistent_test::require_closed(capture.get());
    }
    Node reopened(directory, params);
    require(reopened.pending().empty(), "normal shutdown releases the directory lock and keeps the acknowledged unit complete");
    verify(reopened, fixture.after, id(fixture.next));
}

void runtime_limit_results(const std::filesystem::path& directory, const KeyPair& key) {
    const auto next = block(genesis.header, key.owner(), params, 440);
    for (unsigned boundary = 0; boundary < 2; ++boundary) {
        Node node(directory / std::to_string(boundary), params);
        Listener peer("127.0.0.1");
        auto configuration = options(); configuration.connect = {peer.named()};
        const auto before_done = 2 * (FRAME_BYTES + hello(params).size()) + FRAME_BYTES + 4 + HASH_BYTES +
            FRAME_BYTES + page(id(genesis), {}).size();
        configuration.sync.max_bytes = before_done + FRAME_BYTES - boundary;
        RunControl control;
        Threads threads([&] { control.request_stop(); });
        threads.add([&] {
            auto socket = peer.accept();
            const auto served = serve_chain_page(socket.get(), params, {});
            require(served.done == (boundary == 0), "runtime sends DONE only when its exact reserved frame bytes fit");
        });
        Probe probe;
        std::size_t results = 0;
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
            const auto& value = result(outcome);
            require(value.new_blocks == 0 && value.stop == (boundary == 0 ? SyncStop::complete : SyncStop::byte_limit) &&
                        value.charged_bytes == (boundary == 0 ? before_done + FRAME_BYTES : before_done),
                    "continuous pass preserves exact empty-page/DONE charging and completion precedence");
            ++results; control.request_stop();
        }}, threads, probe);
        require(results == 1 && node.chain().arrival_order().empty(), "byte boundary has no hidden accepted-state effect");
    }
    Node node(directory / "time", params);
    Listener peer("::1");
    auto configuration = options(); configuration.connect = {peer.named()}; configuration.sync.max_duration = 500ms;
    RunControl control;
    Event release;
    Threads threads([&] { release.set(); control.request_stop(); });
    threads.add([&] {
        auto socket = peer.accept(); server_hello(socket.get(), params); (void)request_locator(socket.get());
        const auto incomplete = frame(HEADERS, page(id(genesis), std::span<const Block>(&next, 1)));
        send_all(socket.get(), std::span<const Byte>(incomplete).first(FRAME_BYTES + 1));
        require(release.wait(), "stalled valid page is released after its operation deadline result");
    });
    Probe probe;
    std::size_t results = 0;
    const auto started = Clock::now();
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        const auto expected = 2 * (FRAME_BYTES + hello(params).size()) + FRAME_BYTES + 4 + HASH_BYTES +
            FRAME_BYTES + page(id(genesis), std::span<const Block>(&next, 1)).size();
        require(result(outcome).stop == SyncStop::time_limit && result(outcome).new_blocks == 0 &&
                    result(outcome).charged_bytes == expected,
                "valid partial payload retains its complete reservation in a cooperative time-limit result");
        ++results; control.request_stop();
    }}, threads, probe);
    require(results == 1 && probe.admitted_partial_pages == 1 && Clock::now() - started < 2s,
            "operation deadline reaches an actually admitted partial frame without a five-second blocking wait");
}

void fair_retry_timers(const std::filesystem::path& directory, const KeyPair& key) {
    Node node(directory, params);
    const auto next = block(genesis.header, key.owner(), params, 450);
    Listener failing("127.0.0.1"), empty("::1"), useful("127.0.0.1");
    auto configuration = options(); configuration.connect = {failing.named(), empty.named(), useful.named()};
    configuration.max_outbound = 1;
    configuration.refresh_interval = 1ms;
    configuration.retry_initial = 30ms;
    configuration.retry_max = 60ms;
    RunControl control;
    Event finished;
    std::vector<Clock::time_point> attempts;
    Threads threads([&] { finished.set(); control.request_stop(); });
    threads.add([&] {
        for (unsigned index = 0; index < 3; ++index) {
            auto socket = failing.accept();
            attempts.push_back(Clock::now());
            (void)expect(socket.get(), HELLO);
            send_all(socket.get(), frame(FAILURE, {}));
            require(!receive_or_close(socket.get()), "rejected pass closes before its backoff begins");
        }
    });
    const auto repeat = [&](const Listener& listener, const std::vector<Block>& chain) {
        while (!finished.is_set()) {
            pollfd descriptor{listener.get(), POLLIN, 0};
            const auto ready = ::poll(&descriptor, 1, 30);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) throw Error("empty-peer fixture poll failed");
            if (ready == 0) continue;
            auto socket = listener.accept();
            try {
                const auto served = serve_chain_page(socket.get(), params, chain);
                if (!served.done && finished.is_set()) break;
                require(served.done, "eligible peer completes bounded repeated passes");
            } catch (const Error&) { if (finished.is_set()) break; throw; }
        }
    };
    threads.add([&] { repeat(empty, {}); });
    threads.add([&] { repeat(useful, {next}); });
    std::size_t failures = 0, empty_passes = 0, useful_additions = 0;
    std::vector<PeerEndpoint> first;
    first.reserve(3);
    Probe probe;
    drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
        if (first.size() < 3) first.push_back(outcome.endpoint);
        if (outcome.endpoint == failing.named()) {
            require(error_text(outcome).find("rejected") != std::string::npos, "peer rejection remains an owned recoverable Error"); ++failures;
        } else if (outcome.endpoint == useful.named()) { require(result(outcome).new_blocks <= 1, "queued useful peer imports its block only once"); useful_additions += result(outcome).new_blocks; }
        else { require(result(outcome).new_blocks == 0, "empty peer cannot invent progress"); ++empty_passes; }
        if (failures == 3 && useful_additions == 1) { finished.set(); control.request_stop(); }
    }}, threads, probe);
    require(first == configuration.connect && empty_passes > 0 && attempts.size() == 3,
            "eligibility rotates the roster before a fast empty or failing peer can monopolize the slot");
    require(attempts[1] - attempts[0] >= 25ms && attempts[2] - attempts[1] >= 55ms,
            "observed retry spacing doubles to the configured cap instead of spinning immediately");
    require(probe.max_connects <= 1 && probe.reused > 0, "bounded dial turns remain correct across actual descriptor reuse");
    Ledger expected; expected_apply(expected, next); verify(node, expected, id(next));
}

void io_deadlines(const std::filesystem::path& directory, const KeyPair& key) {
    {
        Node node(directory / "again", params);
        const auto next = block(genesis.header, key.owner(), params, 460);
        Listener blocked("127.0.0.1");
        // IPV6_V6ONLY permits these listeners to share one port.
        Listener useful("::1", blocked.port());
        auto configuration = options(); configuration.connect = {blocked.named(), useful.named()};
        configuration.service.idle_timeout = 150ms;
        configuration.sync.max_duration = 2s;
        RunControl control;
        Threads threads([&] { control.request_stop(); });
        threads.add([&] { auto socket = blocked.accept(); require(!receive_or_close(socket.get()), "output EAGAIN peer closes without any transferred greeting"); });
        threads.add([&] { auto socket = useful.accept(); require(serve_chain_page(socket.get(), params, {next}).done, "other outbound peer progresses while output is repeatedly blocked"); });
        Probe probe; probe.blocked_output = blocked.named();
        std::size_t failures = 0, successes = 0;
        const auto started = Clock::now();
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) {
            if (outcome.endpoint == blocked.named()) {
                require(error_text(outcome).find("peer transfer timed out") != std::string::npos,
                        "blocked peer expires at its idle deadline");
                ++failures;
            }
            else { require(result(outcome).new_blocks == 1, "ready peer receives its independent I/O turns"); ++successes; }
            if (failures == 1 && successes == 1) control.request_stop();
        }}, threads, probe);
        require(probe.again > 0 && probe.max_calls <= 16 && Clock::now() - started < 1s,
                "EAGAIN readiness and retries do not refresh idle time or exceed the per-turn attempt bound");
    }
    {
        Node node(directory / "life", params);
        const auto next = block(genesis.header, key.owner(), params, 461);
        Listener peer("::1");
        auto configuration = options(); configuration.connect = {peer.named()};
        configuration.service.idle_timeout = 120ms;
        configuration.service.max_lifetime = 350ms;
        configuration.sync.max_duration = 2s;
        RunControl control;
        Threads threads([&] { control.request_stop(); });
        std::size_t trickles = 0;
        threads.add([&] {
            auto socket = peer.accept(); server_hello(socket.get(), params); (void)request_locator(socket.get());
            const auto bytes = frame(HEADERS, page(id(genesis), std::span<const Block>(&next, 1)));
            send_all(socket.get(), std::span<const Byte>(bytes).first(FRAME_BYTES));
            const auto end = Clock::now() + 1200ms;
            bool closed = false;
            while (Clock::now() < end && trickles < 30) {
                Byte byte{};
                const auto read = ::recv(socket.get(), &byte, 1, MSG_PEEK | MSG_DONTWAIT);
                if (read == 0 || (read < 0 && errno == ECONNRESET)) { closed = true; break; }
                const auto sent = ::send(socket.get(), bytes.data() + FRAME_BYTES + trickles, 1, MSG_NOSIGNAL);
                if (sent <= 0) { closed = true; break; }
                ++trickles;
                std::this_thread::sleep_for(25ms);
            }
            require(closed, "absolute connection lifetime terminates a peer that keeps transferring partial payload bytes");
        });
        Probe probe;
        std::size_t failures = 0;
        const auto started = Clock::now();
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome outcome) { (void)error_text(outcome); ++failures; control.request_stop(); }}, threads, probe);
        require(failures == 1 && trickles >= 3 && trickles < 30 && Clock::now() - started < 1500ms &&
                    node.chain().arrival_order().empty(),
                "successful trickle reads refresh idle time without extending the absolute lifetime or accepting a block");
    }
}

void shutdown_boundaries(const std::filesystem::path& directory, const KeyPair& key) {
    for (unsigned mode = 0; mode < 2; ++mode) {
        Node node(directory / ("idle-" + std::to_string(mode)), params);
        auto configuration = options(); configuration.listen = {free_endpoint("127.0.0.1")};
        RunControl control;
        Probe probe; probe.control = &control; probe.stop_before_poll = mode == 1;
        Threads threads([&] { control.request_stop(); });
        if (mode == 0) threads.add([&] {
            require(until([&] { return probe.published_polls.load() != 0; }), "idle runtime reaches a native scheduling wait");
            control.request_stop();
        });
        const auto started = Clock::now();
        drive(node, configuration, control, {}, threads, probe);
        require(probe.polls != 0 && Clock::now() - started < 2s && probe.accepted == 0 && probe.connect_calls == 0,
                "wake pipe handles both an idle poll and stop between the owner's check and native poll");
        for (unsigned request = 0; request < 10'000; ++request) control.request_stop();
        Probe stopped;
        { runtime_io::Scope observe(stopped); run_peers(node, configuration, control); }
        require(stopped.socket_calls == 0, "full or repeated stop notification stays nonblocking and sticky across another call");
    }
    {
        Node node(directory / "connecting", params);
        Listener peer("127.0.0.1");
        auto configuration = options(); configuration.connect = {peer.named()};
        RunControl control;
        Probe probe; probe.control = &control; probe.stop_on_connect = true;
        Threads threads([&] { control.request_stop(); });
        std::size_t outcomes = 0;
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome) { ++outcomes; }}, threads, probe);
        require(probe.connect_calls == 1 && (probe.stopped_connect_result == 0 ||
                    (probe.stopped_connect_result == -1 && probe.stopped_connect_errno == EINPROGRESS)),
                "stop is reached immediately after one real nonblocking connection attempt to a bound listener");
        // Cancellation can remove the connection before the remote accept queue
        // receives it. Observe the owner rather than requiring remote admission.
        require(probe.used == 1 && probe.records[0].outbound && probe.records[0].closed &&
                    probe.records[0].sent == 0 && outcomes == 0 && node.chain().arrival_order().empty(),
                "connecting socket closes without a greeting, another dial, a completed pass or a Node unit");
    }
    {
        Node node(directory / "partial", params);
        const auto next = block(genesis.header, key.owner(), params, 470);
        Listener peer("::1");
        auto configuration = options(); configuration.connect = {peer.named()};
        RunControl control;
        Probe probe;
        Threads threads([&] { control.request_stop(); });
        threads.add([&] {
            run_case("shutdown partial peer", [&] {
                auto socket = peer.accept(); server_hello(socket.get(), params); (void)request_locator(socket.get());
                const auto bytes = frame(HEADERS, page(id(genesis), std::span<const Block>(&next, 1)));
                send_all(socket.get(), std::span<const Byte>(bytes).first(FRAME_BYTES + 1));
                require(until([&] { return probe.admitted_partial_pages.load() != 0; }), "shutdown waits for a genuinely admitted partial frame");
                control.request_stop();
                require(!receive_or_close(socket.get()), "partial frame is discarded promptly after explicit stop");
            });
        });
        std::size_t outcomes = 0;
        drive(node, configuration, control, {{}, [&](PeerSyncOutcome) { ++outcomes; }}, threads, probe);
        require(outcomes == 0 && node.chain().arrival_order().empty(), "stop does not invent a completed pass or accept an incomplete body");
    }
    {
        struct ReadyFailure {};
        Node node(directory / "callback", params);
        Listener peer("127.0.0.1");
        auto configuration = options();
        configuration.listen = {free_endpoint("127.0.0.1"), free_endpoint("::1")};
        configuration.connect = {peer.named()};
        RunControl control;
        Probe probe;
        bool failed = false;
        { runtime_io::Scope observe(probe);
          try { run_peers(node, configuration, control, {[] { throw ReadyFailure{}; }, {}}); }
          catch (const ReadyFailure&) { failed = true; } }
        probe.check_closed();
        require(failed && probe.bind_calls == 2 && probe.connect_calls == 0 && probe.accepted == 0,
                "readiness callback failure keeps its original type and unwinds all startup sockets");
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        const bool serialized = argc == 2 && std::string_view(argv[1]) == "--serialized-control";
        const bool nonloopback = argc == 2 && std::string_view(argv[1]) == "--nonloopback";
        if (argc != 1 && !serialized && !nonloopback) throw Error("invalid runtime fixture mode");
        persistent_test::TemporaryDirectory temporary;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        if (serialized) run_case("serialized", [&] { stalled_outbound(temporary.path / "serialized", alice, bob, false, true); });
        else if (nonloopback) {
            run_case("nonloopback-listeners", [&] { two_listeners(temporary.path / "nonloopback", alice, "192.0.2.1", "2001:db8::1"); });
            run_case("nonloopback-progress", [&] { stalled_outbound(temporary.path / "nonloopback-progress", alice, bob, false, false, "192.0.2.1", "2001:db8::1"); });
            run_case("nonloopback-reversed", [&] { stalled_outbound(temporary.path / "nonloopback-reversed", alice, bob, true, false, "192.0.2.1", "2001:db8::1"); });
            run_case("ipv4-source-limits", [&] {
                inbound_source_limits(temporary.path / "source-v4", "192.0.2.1",
                    {"192.0.2.2", "192.0.2.3", "192.0.2.4", "192.0.2.5", "198.51.100.2"});
            });
            run_case("ipv6-source-limits", [&] {
                inbound_source_limits(temporary.path / "source-v6", "2001:db8::1",
                    {"2001:db8:1:1::2", "2001:db8:1:2::3", "2001:db8:1:3::4",
                     "2001:db8:1:4::5", "2001:db8:2::2"});
            });
            run_case("discover-then-synchronize", [&] {
                discover_then_synchronize(temporary.path / "discover", alice, ConsensusParams{});
            });
            run_case("private-test-discover-then-synchronize", [&] {
                discover_then_synchronize(temporary.path / "private-discover", alice, private_test_params());
            });
            run_case("private-test-restore-learned", [&] {
                discover_then_synchronize(temporary.path / "restore-discover", alice, private_test_params(), true);
            });
            run_case("regtest-restore-learned", [&] {
                discover_then_synchronize(temporary.path / "regtest-restore-discover", alice,
                                          ConsensusParams{}, true);
            });
            run_case("discovery-candidate-bounds", [&] {
                bound_discovered_candidates(temporary.path / "discovery-bounds");
            });
            run_case("configured-progress-under-learned-stall", [&] {
                configured_progress_under_learned_stall(temporary.path / "learned-stall", alice);
            });
            run_case("cached-reporting-groups-ipv4-stall", [&] {
                distinct_reporter_progress(temporary.path / "reporters-ipv4-stall", alice, false);
            });
            run_case("cached-reporting-groups-ipv6-stall", [&] {
                distinct_reporter_progress(temporary.path / "reporters-ipv6-stall", alice, true);
            });
            run_case("alternate-ipv4-route", [&] {
                alternate_learned_route(temporary.path / "alternate-ipv4-route", alice, false);
            });
            run_case("alternate-ipv6-route", [&] {
                alternate_learned_route(temporary.path / "alternate-ipv6-route", alice, true);
            });
        } else {
            run_case("discovery-encoding", discovery_encoding);
            run_case("reject-learned-cache", [&] { reject_bad_learned_cache(temporary.path / "bad-learned"); });
            run_case("options", [&] { option_boundaries(temporary.path / "options"); });
            run_case("binding", [&] { coordinated_binding(temporary.path / "binding"); });
            run_case("listeners", [&] { two_listeners(temporary.path / "listeners", alice); });
            run_case("shared-listener-rate", [&] { shared_listener_rate(temporary.path / "shared-rate", alice); });
            run_case("progress", [&] { stalled_outbound(temporary.path / "progress", alice, bob); });
            run_case("reverse-progress", [&] { stalled_outbound(temporary.path / "reverse-progress", alice, bob, true); });
            run_case("saturation", [&] { saturated_inbound(temporary.path / "saturation", alice); });
            run_case("duplicate", [&] { outstanding_identity(temporary.path / "duplicate", alice, false); });
            run_case("changed-body", [&] { outstanding_identity(temporary.path / "changed-body", alice, true); });
            run_case("snapshot", [&] { offered_page_snapshot(temporary.path / "snapshot", alice, bob); });
            run_case("body-credit", [&] { independent_body_credit(temporary.path / "body-credit", alice); });
            run_case("oversized", [&] { oversized_body_header(temporary.path / "oversized", alice); });
            run_case("catchup", [&] { continuous_catchup(temporary.path / "catchup", alice, bob); });
            run_case("history-recovery", [&] { automatic_history_recovery(temporary.path / "history-recovery", alice, bob); });
            run_case("parallel-history-recovery", [&] {
                parallel_history_recovery(temporary.path / "parallel-history-recovery", alice, bob);
            });
            run_case("branch-recovery", [&] {
                automatic_history_recovery(temporary.path / "branch-recovery", alice, bob, true);
            });
            run_case("branch-undo-corruption", [&] {
                live_branch_undo_corruption(temporary.path / "branch-undo-corruption", alice, bob);
            });
            run_case("parallel-branch-recovery", [&] {
                parallel_history_recovery(temporary.path / "parallel-branch-recovery", alice, bob, true);
            });
            run_case("omitted-branch-stop", [&] { omitted_branch_during_stop(temporary.path / "omitted-branch-stop", alice); });
            run_case("cursors", [&] { per_peer_cursor_and_remote_reorg(temporary.path / "cursors", alice, bob); });
            run_case("read-retry", [&] { recoverable_sql_failure(temporary.path / "read-retry", alice, bob, SqlFailure::read_once); });
            run_case("write-retry", [&] { recoverable_sql_failure(temporary.path / "write-retry", alice, bob, SqlFailure::insert_once); });
            run_case("commit-veto", [&] { fatal_sql_failure(temporary.path / "commit-veto", alice, bob, FatalCase::commit_veto); });
            run_case("wal-error", [&] { fatal_sql_failure(temporary.path / "wal-error", alice, bob, FatalCase::wal_error); });
            run_case("cleanup", [&] { fatal_sql_failure(temporary.path / "cleanup", alice, bob, FatalCase::cleanup); });
            run_case("read-stop", [&] { fatal_sql_failure(temporary.path / "read-stop", alice, bob, FatalCase::read_stop); });
            run_case("completed-error-stop", [&] { fatal_sql_failure(temporary.path / "completed-error-stop", alice, bob, FatalCase::completed_error_stop); });
            run_case("allocation", [&] { fatal_sql_failure(temporary.path / "allocation", alice, bob, FatalCase::allocation); });
            run_case("ack-allocation", [&] { fatal_sql_failure(temporary.path / "ack-allocation", alice, bob, FatalCase::acknowledged_allocation); });
            run_case("pending-file", [&] { pending_file_failure(temporary.path / "pending-file", alice, bob); });
            run_case("stop-commit", [&] { coherent_stop_after_commit(temporary.path / "stop-commit", alice, bob); });
            run_case("limits", [&] { runtime_limit_results(temporary.path / "limits", alice); });
            run_case("backoff", [&] { fair_retry_timers(temporary.path / "backoff", alice); });
            run_case("deadlines", [&] { io_deadlines(temporary.path / "deadlines", alice); });
            run_case("shutdown", [&] { shutdown_boundaries(temporary.path / "shutdown", alice); });
        }
        std::cout << "network_runtime: " << checks.load() << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        allocation_fault::enabled = false;
        std::cerr << error.what() << '\n';
        return 1;
    }
}
