// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "endpoint_support.hpp"

namespace test_io {
enum class Mode { observe, unknown_family, short_address, long_address, wrong_family,
                  scoped, link_local, multicast, mapped, remote_source, zero_port,
                  no_ipv6, no_v6only, pending_error, fatal_accept };
struct Counters {
    std::atomic<std::size_t> ipv4{0}, ipv6{0}, accepted{0}, closed{0}, listener_closed{0};
    std::atomic<std::size_t> v6only{0}, invalid_option{0}, injected{0}, overflow{0};
};
static_assert(std::atomic<std::size_t>::is_always_lock_free);
Counters* counters = nullptr;
Mode mode = Mode::observe;
bool injected = false;
int listener = -1;
std::array<int, 32> peers{};
void enable(Counters& target, Mode selected = Mode::observe) {
    counters = &target;
    mode = selected;
    injected = false;
    listener = -1;
    peers.fill(-1);
}
void disable() { counters = nullptr; }
class Observation {
public:
    Observation() {
        storage_ = ::mmap(nullptr, sizeof(Counters), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (storage_ == MAP_FAILED) throw cupid::Error("cannot share endpoint socket observations");
        new (storage_) Counters;
    }
    ~Observation() { get().~Counters(); ::munmap(storage_, sizeof(Counters)); }
    Counters& get() const { return *static_cast<Counters*>(storage_); }
private:
    void* storage_;
};
class Scope {
public:
    Scope(Counters& target, Mode selected = Mode::observe) { enable(target, selected); }
    ~Scope() { disable(); }
};
}

extern "C" int __real_socket(int, int, int);
extern "C" int __real_setsockopt(int, int, int, const void*, socklen_t);
extern "C" int __real_accept4(int, sockaddr*, socklen_t*, int);
extern "C" int __real_close(int);
extern "C" int __wrap_socket(int family, int type, int protocol) {
    using namespace test_io;
    if (counters) {
        if (family == AF_INET) ++counters->ipv4;
        if (family == AF_INET6) ++counters->ipv6;
        if (family == AF_INET6 && mode == Mode::no_ipv6) {
            ++counters->injected;
            errno = EAFNOSUPPORT;
            return -1;
        }
    }
    const auto result = __real_socket(family, type, protocol);
    if (counters && result >= 0) listener = result;
    return result;
}
extern "C" int __wrap_setsockopt(int fd, int level, int option, const void* value, socklen_t size) {
    using namespace test_io;
    if (counters && level == IPPROTO_IPV6 && option == IPV6_V6ONLY) {
        ++counters->v6only;
        int enabled = 0;
        if (size == sizeof(enabled) && value) std::memcpy(&enabled, value, sizeof(enabled));
        if (enabled != 1) ++counters->invalid_option;
        if (mode == Mode::no_v6only) {
            ++counters->injected;
            errno = ENOPROTOOPT;
            return -1;
        }
    }
    return __real_setsockopt(fd, level, option, value, size);
}
extern "C" int __wrap_accept4(int fd, sockaddr* address, socklen_t* size, int flags) {
    using namespace test_io;
    if (counters && !injected && (mode == Mode::pending_error || mode == Mode::fatal_accept)) {
        injected = true;
        ++counters->injected;
        errno = mode == Mode::pending_error ? ENETDOWN : EBADF;
        return -1;
    }
    const auto capacity = size ? *size : 0;
    const auto result = __real_accept4(fd, address, size, flags);
    if (!counters || result < 0) return result;
    ++counters->accepted;
    const auto slot = std::find(peers.begin(), peers.end(), -1);
    if (slot == peers.end()) ++counters->overflow;
    else *slot = result;
    if (injected || mode == Mode::observe || mode == Mode::pending_error || mode == Mode::fatal_accept)
        return result;
    if (!address || !size || capacity < sizeof(sockaddr_in6)) {
        ++counters->overflow;
        return result;
    }
    injected = true;
    ++counters->injected;
    sa_family_t accepted_family = AF_UNSPEC;
    std::memcpy(&accepted_family, address, sizeof(accepted_family));
    if (accepted_family == AF_INET && mode != Mode::wrong_family) {
        sockaddr_in replacement{};
        replacement.sin_family = mode == Mode::unknown_family ? AF_UNIX : AF_INET;
        replacement.sin_port = htons(mode == Mode::zero_port ? 0 : 12345);
        replacement.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (mode == Mode::remote_source) ::inet_pton(AF_INET, "192.0.2.9", &replacement.sin_addr);
        if (mode == Mode::multicast) ::inet_pton(AF_INET, "239.1.2.3", &replacement.sin_addr);
        std::memcpy(address, &replacement, sizeof(replacement));
        *size = mode == Mode::short_address ? sizeof(replacement) - 1 :
            mode == Mode::long_address ? sizeof(replacement) + 1 : sizeof(replacement);
        return result;
    }
    sockaddr_in6 replacement{};
    replacement.sin6_family = AF_INET6;
    replacement.sin6_port = htons(12345);
    replacement.sin6_addr = in6addr_loopback;
    switch (mode) {
    case Mode::unknown_family: replacement.sin6_family = AF_UNIX; break;
    case Mode::wrong_family: {
        if (accepted_family == AF_INET) break;
        sockaddr_in other{};
        other.sin_family = AF_INET;
        other.sin_port = htons(12345);
        other.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        std::memcpy(address, &other, sizeof(other));
        *size = sizeof(other);
        return result;
    }
    case Mode::scoped: replacement.sin6_scope_id = 1; break;
    case Mode::link_local: ::inet_pton(AF_INET6, "fe80::1", &replacement.sin6_addr); break;
    case Mode::multicast: ::inet_pton(AF_INET6, "ff02::1", &replacement.sin6_addr); break;
    case Mode::mapped: ::inet_pton(AF_INET6, "::ffff:127.0.0.1", &replacement.sin6_addr); break;
    case Mode::remote_source: ::inet_pton(AF_INET6, "2001:db8::9", &replacement.sin6_addr); break;
    case Mode::zero_port: replacement.sin6_port = 0; break;
    default: break;
    }
    std::memcpy(address, &replacement, sizeof(replacement));
    *size = mode == Mode::short_address ? sizeof(replacement) - 1 :
        mode == Mode::long_address ? sizeof(replacement) + 1 : sizeof(replacement);
    return result;
}
extern "C" int __wrap_close(int fd) {
    using namespace test_io;
    const auto result = __real_close(fd);
    if (counters && result == 0) {
        if (fd == listener) { ++counters->listener_closed; listener = -1; }
        const auto peer = std::find(peers.begin(), peers.end(), fd);
        if (peer != peers.end()) { ++counters->closed; *peer = -1; }
    }
    return result;
}

namespace {
using namespace endpoint_test;
using Family = PeerEndpoint::Family;
template<class Action> void transport_rejection(const PeerEndpoint& endpoint, Action action) {
    try { action(); }
    catch (const Error& error) {
        require(std::string_view(error.what()).find(endpoint.to_string()) != std::string_view::npos,
                "transport-created failure identifies the exact normalized endpoint");
        return;
    }
    throw Error("accepted failed endpoint transport operation");
}

void parsing_and_policy() {
    struct Valid { const char* input; const char* canonical; Family family; bool loopback; bool wildcard; };
    const std::vector<Valid> valid{
        {"127.0.0.1:1", "127.0.0.1:1", Family::ipv4, true, false},
        {"127.2.3.4:00065535", "127.2.3.4:65535", Family::ipv4, true, false},
        {"192.0.2.1:123", "192.0.2.1:123", Family::ipv4, false, false},
        {"10.1.2.3:123", "10.1.2.3:123", Family::ipv4, false, false},
        {"100.64.0.1:123", "100.64.0.1:123", Family::ipv4, false, false},
        {"0.0.0.0:123", "0.0.0.0:123", Family::ipv4, false, true},
        {"[::]:123", "[::]:123", Family::ipv6, false, true},
        {"[0:0:0:0:0:0:0:1]:00123", "[::1]:123", Family::ipv6, true, false},
        {"[2001:0DB8:0000:0000:0000:0000:0000:0001]:123", "[2001:db8::1]:123", Family::ipv6, false, false},
        {"[2001:db8:0:0:1:0:0:1]:123", "[2001:db8::1:0:0:1]:123", Family::ipv6, false, false},
        {"[2001:db8:0:1:2:3:4:5]:123", "[2001:db8:0:1:2:3:4:5]:123", Family::ipv6, false, false},
        {"[fd00::1]:123", "[fd00::1]:123", Family::ipv6, false, false},
        {"[fe7f::1]:123", "[fe7f::1]:123", Family::ipv6, false, false},
        {"[fec0::1]:123", "[fec0::1]:123", Family::ipv6, false, false},
        {"[::ffff:127.0.0.1]:123", "127.0.0.1:123", Family::ipv4, true, false},
        {"[0:0:0:0:0:FFFF:C000:201]:123", "192.0.2.1:123", Family::ipv4, false, false},
        {"[::ffff:0.0.0.0]:123", "0.0.0.0:123", Family::ipv4, false, true},
    };
    for (const auto& example : valid) {
        const auto endpoint = PeerEndpoint::parse(example.input);
        require(endpoint.to_string() == example.canonical && endpoint.family() == example.family &&
                    endpoint.is_loopback() == example.loopback && endpoint.is_unspecified() == example.wildcard,
                "numeric endpoint has its specified normalized display, family and classification");
        require(PeerEndpoint::parse(endpoint.to_string()) == endpoint &&
                    PeerEndpoint::from_bytes(endpoint.family(), endpoint.address_bytes(), endpoint.port()) == endpoint &&
                    endpoint.address_bytes().size() == (endpoint.family() == Family::ipv4 ? 4 : 16),
                "binary and textual round trips preserve one endpoint identity");
        if (example.wildcard) rejects("wildcard is not a peer destination", [&] { endpoint.require_peer(); });
        else endpoint.require_peer();
    }
    require(PeerEndpoint::loopback(123) == PeerEndpoint::parse("[::FFFF:127.0.0.1]:123") &&
                PeerEndpoint::loopback(123) != PeerEndpoint::loopback(124) &&
                PeerEndpoint::parse("127.0.0.1:123") != PeerEndpoint::parse("[::1]:123"),
            "mapped aliases normalize while distinct family and port identities remain distinct");
    const auto transition = PeerEndpoint::parse("[64:ff9b::192.0.2.1]:123");
    const auto compatible = PeerEndpoint::parse("[::192.0.2.1]:123");
    require(transition.family() == Family::ipv6 && compatible.family() == Family::ipv6 &&
                transition != PeerEndpoint::parse("192.0.2.1:123") &&
                PeerEndpoint::parse(compatible.to_string()) == compatible,
            "only the mapped IPv6 prefix becomes an IPv4 socket identity");
    const std::vector<std::string> invalid{
        "", "123", "localhost:123", "example.invalid:123", "127.0.0.1:http", "tcp://127.0.0.1:123",
        "127.0.0.1", ":123", "127.0.0.1:", "127.0.0.1:0", "127.0.0.1:65536", "127.0.0.1:-1",
        "127.0.0.1:+1", "127.0.0.1:1x", "127.0.0.1:18446744073709551616", "127.1:123",
        "2130706433:123", "0177.0.0.1:123", "127.0.0.01:123", "0x7f.0.0.1:123", "256.1.2.3:123",
        "127.0.0.1/8:123", "[127.0.0.1]:123", "::1:123", "[::1]", "[::1]:", "[::1]:0",
        "[::1]:65536", "[::1]:-1", "[::1]:+1", "[::1]:123junk", "[::1]x:123", "[[::1]]:123",
        "[:::1]:123", "[1:2:3:4:5:6:7:8:9]:123", "[::1%1]:123", "[::1%lo]:123", "[fe80::1]:123",
        "[febf:ffff::1]:123", "[fe80::1%25lo]:123", "[ff00::]:123", "[ffff::1]:123",
        "224.0.0.0:123", "239.255.255.255:123", "255.255.255.255:123", "[::ffff:224.1.2.3]:123",
        "[::ffff:255.255.255.255]:123", "[::ffff:127.0.0.01]:123", "[::127.00.0.1]:123",
        " 127.0.0.1:123", "127.0.0.1:123 ", "[::1]:123\n", "[::1\t]:123",
        "[" + std::string(4096, '1') + "]:123",
    };
    for (const auto& text : invalid) rejects("unsupported endpoint text", [&] { (void)PeerEndpoint::parse(text); });
    for (const std::size_t index : {std::size_t{0}, std::size_t{5}, std::size_t{11}}) {
        std::string nul = "127.0.0.1:123";
        nul.insert(index, 1, '\0');
        rejects("embedded NUL cannot truncate numeric input", [&] { (void)PeerEndpoint::parse(nul); });
    }
    std::array<Byte, 16> bytes{};
    rejects("legacy factory rejects zero port", [] { (void)PeerEndpoint::loopback(0); });
    for (const auto family : {Family::ipv4, Family::ipv6}) {
        rejects("binary factory rejects zero port", [&] { (void)PeerEndpoint::from_bytes(family,
            std::span<const Byte>(bytes).first(family == Family::ipv4 ? 4 : 16), 0); });
        rejects("binary factory rejects a short address", [&] { (void)PeerEndpoint::from_bytes(family,
            std::span<const Byte>(bytes).first(family == Family::ipv4 ? 3 : 15), 123); });
    }
    rejects("binary factory rejects oversized IPv4", [&] { (void)PeerEndpoint::from_bytes(Family::ipv4, bytes, 123); });
    rejects("binary factory rejects unknown family", [&] { (void)PeerEndpoint::from_bytes(static_cast<Family>(99), bytes, 123); });
}

void invalid_operation_options(const std::filesystem::path& directory) {
    Node node(directory, test_params());
    const auto tip = node.chain().tip();
    test_io::Observation observed;
    {
        test_io::Scope scope(observed.get());
        SyncLimits zero;
        zero.max_blocks = 0;
        zero.max_bytes = 0;
        zero.max_duration = 0ms;
        for (const auto text : {"0.0.0.0:123", "[::]:123", "[::ffff:0.0.0.0]:123"}) {
            const auto endpoint = PeerEndpoint::parse(text);
            rejects("zero work cannot hide invalid wildcard sync", [&] { (void)sync_peer(node, endpoint, zero); });
            rejects("wildcard relay cannot reach socket creation", [&] { (void)relay_transaction(Transaction{}, endpoint); });
        }
        rejects("zero work cannot hide invalid legacy port", [&] { (void)sync_peer(node, std::uint16_t{0}, zero); });
        rejects("legacy relay rejects zero port", [&] { (void)relay_transaction(Transaction{}, std::uint16_t{0}); });
        rejects("legacy serving rejects zero port", [&] { serve(node, std::uint16_t{0}, 1); });
        const auto result = sync_peer(node, PeerEndpoint::parse("[::1]:123"), zero);
        require(result.stop == SyncStop::time_limit && result.new_blocks == 0 && result.charged_bytes == 0,
                "valid IPv6 zero work preserves the established time/block/byte precedence");
        for (const auto duration : {-1ms, std::chrono::milliseconds::max()}) {
            auto invalid = zero;
            invalid.max_duration = duration;
            rejects("public duration validation rejects unrepresentable values", [&] { validate_sync_limits(invalid); });
            rejects("endpoint sync also rejects invalid duration before sockets", [&] {
                (void)sync_peer(node, PeerEndpoint::parse("[::1]:123"), invalid);
            });
        }
    }
    require(observed.get().ipv4 == 0 && observed.get().ipv6 == 0 && node.chain().tip() == tip && node.pending().empty(),
            "invalid endpoint purpose/options and zero allowances do no socket or selected-state work");
}

struct Source {
    Hash tip{};
    Ledger ledger;
    std::vector<Block> blocks;
    Transaction transaction;
};
Source prepare_source(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    Node node(directory, test_params());
    Source source;
    const auto time = unix_time() - 10;
    for (std::uint64_t index = 0; index < 3; ++index) source.blocks.push_back(node.mine(alice.owner(), time + index));
    source.tip = node.chain().tip();
    source.ledger = node.chain().ledger();
    source.transaction = payment(source.blocks.front(), alice, bob.owner());
    return source;
}

void check_server_descriptors(const test_io::Counters& stats, std::size_t expected) {
    require(stats.accepted == expected && stats.closed == expected && stats.listener_closed == 1 && stats.overflow == 0,
            "server closes every accepted descriptor and its listener exactly once");
}

void sync_and_relay(const std::filesystem::path& base, std::string_view host,
                    const KeyPair& alice, const KeyPair& bob, bool mapped_client = false) {
    const auto source_directory = base / "source";
    const auto client_directory = base / "client";
    const auto source = prepare_source(source_directory, alice, bob);
    const auto port = free_port(host);
    const auto endpoint = named(host, port);
    const auto target = mapped_client ? PeerEndpoint::parse("[::ffff:127.0.0.1]:" + std::to_string(port)) : endpoint;
    test_io::Observation observed;
    Child server([&] {
        Node node(source_directory, test_params());
        test_io::enable(observed.get());
        serve(node, endpoint, 5);
        require(node.pending().size() == 1 && transaction_id(node.pending().front()) == transaction_id(source.transaction),
                "signed endpoint relay reaches and persists in the real node");
    });
    // An acknowledged raw session proves startup before a non-loopback client,
    // whose connection policy deliberately makes only one refused-connect attempt.
    auto peer = connect_raw(host, port);
    handshake(peer.get(), test_params());
    send_all(peer.get(), frame(DONE, {}));
    peer.close();
    {
        Node client(client_directory, test_params());
        SyncLimits limited;
        limited.max_blocks = 1;
        const auto partial = sync_peer(client, target, limited);
        require(partial.stop == SyncStop::block_limit && partial.new_blocks == 1 && partial.charged_bytes > 0 &&
                    client.chain().tip() == block_id(source.blocks.front().header),
                "explicit endpoint synchronization returns exact durable partial progress");
    }
    {
        Node client(client_directory, test_params());
        const auto resumed = sync_peer(client, target);
        require(resumed.stop == SyncStop::complete && resumed.new_blocks == 2 &&
                    client.chain().tip() == source.tip && client.chain().ledger() == source.ledger,
                "a restarted explicit endpoint client resumes to the exact selected ledger");
        const auto known = sync_peer(client, target);
        require(known.stop == SyncStop::complete && known.new_blocks == 0,
                "known explicit endpoint bodies remain idempotent");
    }
    const auto relayed = relay_transaction(source.transaction, target);
    require(relayed == transaction_id(source.transaction), "explicit endpoint relay verifies the exact signed transaction ID");
    server.finish();
    check_server_descriptors(observed.get(), 5);
    if (endpoint.family() == Family::ipv6)
        require(observed.get().ipv6 == 1 && observed.get().ipv4 == 0 && observed.get().v6only == 1 &&
                    observed.get().invalid_option == 0,
                "IPv6 serving selects one IPv6-only listener without IPv4 fallback");
    else require(observed.get().ipv4 == 1 && observed.get().ipv6 == 0, "mapped IPv4 uses the IPv4 listener identity");
    Node reopened(source_directory, test_params());
    require(reopened.chain().tip() == source.tip && reopened.pending().size() == 1 &&
                transaction_id(reopened.pending().front()) == relayed,
            "endpoint synchronization and relay survive a server restart");
}
void ipv6_scheduler_cases(const std::filesystem::path& base, const KeyPair& alice, const KeyPair& bob) {
    const auto source_directory = base / "source";
    const auto source = prepare_source(source_directory, alice, bob);
    {
        const auto port = free_port("::1");
        const auto endpoint = named("::1", port);
        Child server([&] {
            Node node(source_directory, test_params());
            ServeLimits limits;
            limits.idle_timeout = 4s;
            limits.max_lifetime = 8s;
            serve(node, endpoint, 2, limits);
        });
        auto stalled = connect_raw("::1", port);
        handshake(stalled.get(), test_params());
        const auto request = frame(GETHEADERS, locator(block_id(genesis_block(test_params()).header)));
        send_all(stalled.get(), std::span<const Byte>(request).first(10));
        Node healthy(base / "healthy", test_params());
        SyncLimits limits;
        limits.max_duration = 2500ms;
        const auto result = sync_peer(healthy, endpoint, limits);
        require(result.stop == SyncStop::complete && result.new_blocks == 3 && healthy.chain().tip() == source.tip,
                "healthy IPv6 synchronization completes while an admitted peer leaves an incomplete request");
        Byte byte{};
        const auto peek = ::recv(stalled.get(), &byte, 1, MSG_PEEK | MSG_DONTWAIT);
        require(peek < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
                "healthy IPv6 completion precedes release of the still-admitted stalled peer");
        stalled.close();
        server.finish();
    }
    {
        const auto port = free_port("::1");
        Child server([&] {
            Node node(source_directory, test_params());
            ServeLimits limits;
            limits.max_io_bytes_per_peer = 7;
            serve(node, named("::1", port), 1, limits);
        });
        auto peer = connect_raw("::1", port);
        const auto genesis = block_id(genesis_block(test_params()).header);
        auto pipeline = frame(HELLO, greeting(test_params()));
        for (const auto& next : {frame(GETHEADERS, locator(genesis)), frame(GETBLOCK, source.tip), frame(DONE, {})})
            pipeline.insert(pipeline.end(), next.begin(), next.end());
        for (std::size_t index = 0; index < 10; ++index)
            send_all(peer.get(), std::span<const Byte>(pipeline).subspan(index, 1));
        send_all(peer.get(), std::span<const Byte>(pipeline).subspan(10));
        require(expect_frame(peer.get(), HELLO) == greeting(test_params()),
                "fragmented IPv6 greeting retains the exact protocol identity");
        Bytes expected(genesis.begin(), genesis.end());
        expected.push_back(0);
        put32(expected, 3);
        for (const auto& block : source.blocks) {
            const auto bytes = encode_header(block.header);
            expected.insert(expected.end(), bytes.begin(), bytes.end());
        }
        require(expect_frame(peer.get(), HEADERS) == expected &&
                    expect_frame(peer.get(), BLOCK) == encode_block(source.blocks.back()),
                "coalesced IPv6 requests preserve exact ordered header and body responses under fragmentation");
        expect_closed(peer.get());
        server.finish();
    }
    {
        const auto port = free_port("::1");
        Child server([&] {
            Node node(source_directory, test_params());
            serve(node, named("::1", port), 4);
            require(node.chain().tip() == source.tip && node.pending().empty(),
                    "malformed IPv6 sessions preserve the selected chain and pending state");
        });
        for (int kind = 0; kind < 4; ++kind) {
            auto peer = connect_raw("::1", port);
            auto payload = greeting(test_params());
            if (kind < 3) payload[static_cast<std::size_t>(kind) * 4] ^= 1;
            auto request = frame(HELLO, payload);
            if (kind == 3) request[13] ^= 1;
            send_all(peer.get(), request);
            require(expect_frame(peer.get(), FAILURE).empty(),
                    "IPv6 protocol/network/genesis/checksum failures retain real peer rejection");
            expect_closed(peer.get());
        }
        server.finish();
    }
}

void native_peer_rejections(const std::filesystem::path& base) {
    const std::vector<test_io::Mode> ipv6_invalid{
        test_io::Mode::unknown_family, test_io::Mode::short_address, test_io::Mode::long_address,
        test_io::Mode::wrong_family, test_io::Mode::scoped, test_io::Mode::link_local,
        test_io::Mode::multicast, test_io::Mode::mapped, test_io::Mode::remote_source, test_io::Mode::zero_port,
    };
    std::vector<std::pair<const char*, test_io::Mode>> invalid;
    for (const auto mode : ipv6_invalid) invalid.emplace_back("::1", mode);
    for (const auto mode : {test_io::Mode::unknown_family, test_io::Mode::short_address, test_io::Mode::long_address,
                           test_io::Mode::wrong_family, test_io::Mode::remote_source,
                           test_io::Mode::multicast, test_io::Mode::zero_port})
        invalid.emplace_back("127.0.0.1", mode);
    std::size_t index = 0;
    for (const auto& [host, mode] : invalid) {
        const auto directory = base / std::to_string(index++);
        const auto port = free_port(host);
        const auto endpoint = named(host, port);
        test_io::Observation observed;
        Child server([&] {
            Node node(directory / "server", test_params());
            test_io::enable(observed.get(), mode);
            serve(node, endpoint, 2);
            require(node.chain().tip_header().height == 0 && node.pending().empty(),
                    "rejected native peer metadata cannot alter node state");
        });
        auto rejected = connect_raw(host, port);
        expect_closed(rejected.get());
        Node client(directory / "client", test_params());
        const auto healthy = sync_peer(client, endpoint);
        require(healthy.stop == SyncStop::complete && healthy.new_blocks == 0,
                "native peer rejection releases its slot and leaves healthy service available");
        server.finish();
        check_server_descriptors(observed.get(), 2);
        const bool ipv6 = endpoint.family() == Family::ipv6;
        require(observed.get().injected == 1 && observed.get().ipv6 == (ipv6 ? 1 : 0) &&
                    observed.get().ipv4 == (ipv6 ? 0 : 1),
                "the exact native family/length/policy fault reaches an owned accepted socket");
    }
}

void socket_failure_cases(const std::filesystem::path& base) {
    std::size_t index = 0;
    for (const auto mode : {test_io::Mode::no_ipv6, test_io::Mode::no_v6only}) {
        const auto directory = base / std::to_string(index++);
        const auto port = free_port("::1");
        test_io::Observation observed;
        Child server([&] {
            Node node(directory, test_params());
            test_io::enable(observed.get(), mode);
            transport_rejection(named("::1", port), [&] {
                serve(node, named("::1", port), 1);
            });
        });
        server.finish();
        require(observed.get().injected == 1 && observed.get().ipv6 == 1 && observed.get().ipv4 == 0 &&
                    observed.get().listener_closed == (mode == test_io::Mode::no_v6only ? 1 : 0),
                "failed IPv6 startup closes any created socket and cannot fall back to IPv4");
        Node reopened(directory, test_params());
        require(reopened.chain().tip_header().height == 0 && reopened.pending().empty(),
                "failed IPv6 startup preserves durable node state");
    }
    {
        const auto port = free_port("::1");
        const auto address = native("::1", port);
        Fd held(::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0));
        const int one = 1;
        require(held.get() >= 0 && ::setsockopt(held.get(), IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) == 0 &&
                    ::bind(held.get(), address.address(), address.length) == 0 && ::listen(held.get(), 1) == 0,
                "bind-conflict fixture owns a real IPv6 listening endpoint");
        test_io::Observation observed;
        Child server([&] {
            Node node(base / "conflict", test_params());
            test_io::enable(observed.get());
            transport_rejection(named("::1", port), [&] { serve(node, named("::1", port), 1); });
        });
        server.finish();
        require(observed.get().ipv6 == 1 && observed.get().listener_closed == 1 && observed.get().accepted == 0,
                "bind conflict closes its new descriptor before any peer admission");
    }
    for (const bool fatal : {false, true}) {
        const auto port = free_port("::1");
        test_io::Observation observed;
        Child server([&] {
            Node node(base / (fatal ? "fatal-accept" : "pending-accept"), test_params());
            test_io::enable(observed.get(), fatal ? test_io::Mode::fatal_accept : test_io::Mode::pending_error);
            if (fatal) transport_rejection(named("::1", port), [&] { serve(node, named("::1", port), 1); });
            else serve(node, named("::1", port), 1);
        });
        auto peer = connect_raw("::1", port);
        if (fatal) expect_closed(peer.get());
        else {
            handshake(peer.get(), test_params());
            send_all(peer.get(), frame(DONE, {}));
            peer.close();
        }
        server.finish();
        require(observed.get().injected == 1 && observed.get().listener_closed == 1 &&
                    observed.get().accepted == (fatal ? 0 : 1) && observed.get().closed == (fatal ? 0 : 1),
                "pending-connection errors retry while listener errors terminate with owned cleanup");
    }
}

void truncated_ipv6_channel(const std::filesystem::path& directory) {
    const auto port = free_port("::1");
    const auto endpoint = named("::1", port);
    const auto address = native("::1", port);
    Fd listener(::socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0));
    const int one = 1;
    require(listener.get() >= 0 && ::setsockopt(listener.get(), IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) == 0 &&
                ::bind(listener.get(), address.address(), address.length) == 0 && ::listen(listener.get(), 1) == 0,
            "truncation fixture has a ready IPv6 listener before the client connects");
    Child peer([&] {
        Fd accepted(::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC));
        require(accepted.get() >= 0 && expect_frame(accepted.get(), HELLO) == greeting(test_params()),
                "truncating peer receives the genuine client greeting");
        const auto response = frame(HELLO, greeting(test_params()));
        send_all(accepted.get(), std::span<const Byte>(response).first(14));
    });
    Node client(directory, test_params());
    const auto tip = client.chain().tip();
    transport_rejection(endpoint, [&] { (void)sync_peer(client, endpoint); });
    require(client.chain().tip() == tip && client.chain().arrival_order().empty() && client.pending().empty(),
            "a truncated IPv6 handshake reports its endpoint without publishing state");
    peer.finish();
}

void loopback_alias(const std::filesystem::path& directory) {
    const auto port = free_port("127.0.0.1");
    Child server([&] { Node node(directory, test_params()); serve(node, PeerEndpoint::loopback(port), 1); });
    auto peer = connect_raw("127.0.0.1", port, "127.0.0.2");
    handshake(peer.get(), test_params());
    send_all(peer.get(), frame(DONE, {}));
    peer.close();
    server.finish();
}

void refuses_connection(std::string_view host, std::uint16_t port) {
    const auto address = native(host, port);
    Fd socket(::socket(address.family, SOCK_STREAM | SOCK_CLOEXEC, 0));
    require(socket.get() >= 0 && ::connect(socket.get(), address.address(), address.length) < 0 && errno == ECONNREFUSED,
            "a live listener is not reachable through an unbound family or non-loopback address");
}

void wildcard_and_bind_isolation(const std::filesystem::path& base, std::string_view host) {
    const bool ipv6 = host.find(':') != std::string_view::npos;
    const auto local = ipv6 ? "::1" : "127.0.0.1";
    const auto wildcard = ipv6 ? "::" : "0.0.0.0";
    {
        const auto port = free_port(host);
        test_io::Observation observed;
        Child server([&] {
            Node node(base / "wildcard", test_params());
            test_io::enable(observed.get());
            serve(node, named(wildcard, port), 2);
        });
        auto peer = connect_raw(host, port);
        handshake(peer.get(), test_params());
        if (ipv6) refuses_connection("127.0.0.1", port);
        send_all(peer.get(), frame(DONE, {}));
        peer.close();
        Node client(base / "client", test_params());
        require(sync_peer(client, named(host, port)).stop == SyncStop::complete,
                "explicit wildcard binds accept real unicast node synchronization");
        server.finish();
        check_server_descriptors(observed.get(), 2);
        if (ipv6) require(observed.get().v6only == 1 && observed.get().invalid_option == 0 && observed.get().ipv4 == 0,
                          "IPv6 wildcard reachability is explicitly IPv6-only");
    }
    {
        const auto port = free_port(local);
        Child server([&] { Node node(base / "loopback", test_params()); serve(node, named(local, port), 1); });
        auto peer = connect_raw(local, port);
        handshake(peer.get(), test_params());
        refuses_connection(host, port);
        send_all(peer.get(), frame(DONE, {}));
        peer.close();
        server.finish();
    }
}

void refused_remote_is_single_attempt(const std::filesystem::path& directory, std::string_view host) {
    const auto port = free_port(host);
    const auto endpoint = named(host, port);
    Node node(directory, test_params());
    const auto tip = node.chain().tip();
    test_io::Observation observed;
    std::string error;
    {
        test_io::Scope scope(observed.get());
        try { (void)sync_peer(node, endpoint); }
        catch (const Error& failure) { error = failure.what(); }
    }
    require(!error.empty() && error.find(endpoint.to_string()) != std::string::npos &&
                observed.get().ipv4 + observed.get().ipv6 == 1 && observed.get().listener_closed == 1,
            "refused explicit non-loopback peer gets one owned attempt and a canonical endpoint diagnostic");
    require(node.chain().tip() == tip && node.pending().empty(), "failed remote connection preserves selected and pending state");
}
} // namespace

int main(int argc, char** argv) {
    try {
        const bool nonloopback = argc == 2 && std::string_view(argv[1]) == "--nonloopback";
        if (argc != 1 && !nonloopback) throw Error("usage: endpoint_tests [--nonloopback]");
        Directory directory;
        const auto alice = KeyPair::generate();
        const auto bob = KeyPair::generate();
        if (nonloopback) {
            // The Python runner supplies these addresses only in an isolated namespace.
            for (const auto host : {"192.0.2.1", "2001:db8::1"}) {
                const auto family = std::string_view(host).find(':') == std::string_view::npos ? "ipv4" : "ipv6";
                const auto base = directory.path / family;
                sync_and_relay(base / "sessions", host, alice, bob);
                wildcard_and_bind_isolation(base / "binding", host);
                refused_remote_is_single_attempt(base / "refusal", host);
            }
        } else {
            parsing_and_policy();
            invalid_operation_options(directory.path / "invalid-options");
            sync_and_relay(directory.path / "ipv6", "::1", alice, bob);
            sync_and_relay(directory.path / "mapped", "127.0.0.1", alice, bob, true);
            ipv6_scheduler_cases(directory.path / "scheduler", alice, bob);
            native_peer_rejections(directory.path / "native");
            socket_failure_cases(directory.path / "sockets");
            truncated_ipv6_channel(directory.path / "truncated-channel");
            loopback_alias(directory.path / "loopback-alias");
        }
        std::cout << (nonloopback ? "endpoint_namespace: " : "endpoint: ") << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
