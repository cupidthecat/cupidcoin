// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"
#include <sqlite3.h>

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
#include <limits>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>

using namespace cupid;

namespace {
std::size_t checks = 0;
constexpr std::array<Byte, 8> MAGIC{'C','P','R','P','2','P','0','1'};
constexpr Byte HELLO = 1, GETHEADERS = 2, BLOCK = 3, DONE = 4;
constexpr Byte HEADERS = 7, GETBLOCK = 8, FAILURE = 255;
constexpr Byte GET_BODY_BY_ID = 13, BODY_UNAVAILABLE = 14;
constexpr Byte GET_BODY_SESSION = 15;
constexpr std::size_t PAGE_HEADERS = 16;

void check(bool condition, const char* what) {
    ++checks;
    if (!condition) throw std::runtime_error(what);
}

template <typename Action> void rejects(Action&& action, const char* what) {
    bool failed = false;
    try { action(); } catch (const Error&) { failed = true; }
    check(failed, what);
}

std::size_t complete_sync(Node& node, std::uint16_t port) {
    const auto result = sync_peer(node, port);
    check(result.stop == SyncStop::complete, "ordinary synchronization stopped at a limit");
    return result.new_blocks;
}

class Directory {
public:
    Directory() {
        std::string name = (std::filesystem::temp_directory_path() / "cupidcoin-network-XXXXXX").string();
        std::vector<char> buffer(name.begin(), name.end());
        buffer.push_back('\0');
        const auto result = ::mkdtemp(buffer.data());
        if (!result) throw Error("test directory creation failed");
        path = result;
    }
    ~Directory() { std::error_code ignored; std::filesystem::remove_all(path, ignored); }
    std::filesystem::path path;
};

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) { if (fd_ < 0) throw Error("test socket creation failed"); }
    ~Fd() { ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    int get() const { return fd_; }
private:
    int fd_;
};

sockaddr_in endpoint(std::uint16_t port) {
    sockaddr_in result{};
    result.sin_family = AF_INET;
    result.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    result.sin_port = htons(port);
    return result;
}

void set_timeout(int fd) {
    timeval timeout{};
    timeout.tv_sec = 5;
    if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0)
        throw Error("test socket timeout setup failed");
}

std::uint16_t free_port() {
    Fd socket(::socket(AF_INET, SOCK_STREAM, 0));
    auto local = endpoint(0);
    if (::bind(socket.get(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0)
        throw Error("test port allocation failed");
    socklen_t size = sizeof(local);
    if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&local), &size) != 0)
        throw Error("test port query failed");
    return ntohs(local.sin_port);
}

Fd connect_raw(std::uint16_t port) {
    const auto address = endpoint(port);
    for (unsigned attempt = 0; attempt < 500; ++attempt) {
        Fd socket(::socket(AF_INET, SOCK_STREAM, 0));
        if (::connect(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) {
            set_timeout(socket.get());
            return socket;
        }
        if (errno != ECONNREFUSED && errno != EINTR) throw Error("test peer connect failed");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    throw Error("test server did not start");
}

void send_all(int fd, std::span<const Byte> bytes) {
    while (!bytes.empty()) {
        const auto size = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) throw Error("test socket send failed");
        bytes = bytes.subspan(static_cast<std::size_t>(size));
    }
}

void receive_all(int fd, std::span<Byte> bytes) {
    while (!bytes.empty()) {
        const auto size = ::recv(fd, bytes.data(), bytes.size(), 0);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) throw Error("test socket receive failed");
        bytes = bytes.subspan(static_cast<std::size_t>(size));
    }
}

void put32(Bytes& bytes, std::uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<Byte>(value >> (8U * i)));
}

Bytes frame(Byte type, const Bytes& payload) {
    Bytes transcript;
    put32(transcript, REGTEST_NETWORK);
    transcript.push_back(type);
    transcript.insert(transcript.end(), payload.begin(), payload.end());
    const auto digest = tagged_hash("CupidCoin/wire/v1", transcript);
    Bytes result(MAGIC.begin(), MAGIC.end());
    result.push_back(type);
    put32(result, static_cast<std::uint32_t>(payload.size()));
    result.insert(result.end(), digest.begin(), digest.begin() + 16);
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}

Bytes hello(const ConsensusParams& params) {
    Bytes result;
    put32(result, 2);
    put32(result, params.network);
    const auto genesis = block_id(genesis_block(params).header);
    result.insert(result.end(), genesis.begin(), genesis.end());
    return result;
}

Bytes expect_frame(int fd, Byte type) {
    std::array<Byte, 29> header{};
    receive_all(fd, header);
    std::uint32_t size = 0;
    for (unsigned i = 0; i < 4; ++i)
        size |= static_cast<std::uint32_t>(header[9 + i]) << (8U * i);
    if (size > MAX_BLOCK_BYTES) throw Error("test peer frame too large");
    Bytes payload(size);
    receive_all(fd, payload);
    if (header[8] != type) throw Error("unexpected test peer message type");
    const auto expected = frame(type, payload);
    if (!std::equal(header.begin(), header.end(), expected.begin()))
        throw Error("invalid test peer frame header or checksum");
    return payload;
}

Bytes hash_bytes(const Hash& hash) {
    return Bytes(hash.begin(), hash.end());
}

Bytes locator_payload(const std::vector<Hash>& ids) {
    Bytes payload;
    put32(payload, static_cast<std::uint32_t>(ids.size()));
    for (const auto& id : ids) payload.insert(payload.end(), id.begin(), id.end());
    return payload;
}

Bytes page_payload(const Hash& anchor, bool more, const std::vector<BlockHeader>& headers) {
    Bytes payload = hash_bytes(anchor);
    payload.push_back(more ? 1 : 0);
    put32(payload, static_cast<std::uint32_t>(headers.size()));
    for (const auto& header : headers) {
        const auto bytes = encode_header(header);
        payload.insert(payload.end(), bytes.begin(), bytes.end());
    }
    return payload;
}

Fd listen_raw(std::uint16_t port) {
    Fd listener(::socket(AF_INET, SOCK_STREAM, 0));
    const int reuse = 1;
    const auto local = endpoint(port);
    if (::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0 ||
        ::bind(listener.get(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0 ||
        ::listen(listener.get(), 1) != 0) throw Error("test peer listen failed");
    return listener;
}

Fd accept_raw(int listener) {
    Fd socket(::accept(listener, nullptr, nullptr));
    set_timeout(socket.get());
    return socket;
}

Bytes begin_mock_sync(int fd, const ConsensusParams& params) {
    if (expect_frame(fd, HELLO) != hello(params)) throw Error("wrong client greeting");
    send_all(fd, frame(HELLO, hello(params)));
    return expect_frame(fd, GETHEADERS);
}

void begin_raw_request(int fd, const ConsensusParams& params) {
    send_all(fd, frame(HELLO, hello(params)));
    if (expect_frame(fd, HELLO) != hello(params)) throw Error("wrong server greeting");
}

void expect_disconnect(int fd) {
    Byte value{};
    for (;;) {
        const auto count = ::recv(fd, &value, 1, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count == 0 || (count < 0 && errno == ECONNRESET)) return;
        throw Error("client sent another message or did not disconnect");
    }
}

class Child {
public:
    template <typename Action> explicit Child(Action action) {
        pid_ = ::fork();
        if (pid_ < 0) throw Error("test fork failed");
        if (pid_ == 0) {
            try { action(); ::_exit(0); }
            catch (const std::exception& error) {
                std::cerr << "network child failure: " << error.what() << '\n';
                ::_exit(80);
            }
        }
    }
    ~Child() {
        if (pid_ > 0) {
            ::kill(pid_, SIGTERM);
            int status = 0;
            while (::waitpid(pid_, &status, 0) < 0 && errno == EINTR) {}
        }
    }
    void finish() {
        for (unsigned attempt = 0; attempt < 500; ++attempt) {
            int status = 0;
            const auto result = ::waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                pid_ = -1;
                check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "server process failed");
                return;
            }
            if (result < 0 && errno != EINTR) throw Error("test child wait failed");
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        throw Error("test server did not stop after its connection limit");
    }
private:
    pid_t pid_ = -1;
};

void rejects_frame(std::uint16_t port, const Bytes& wire, bool half_close = false) {
    auto socket = connect_raw(port);
    send_all(socket.get(), wire);
    if (half_close && ::shutdown(socket.get(), SHUT_WR) != 0) throw Error("test half close failed");
    std::array<Byte, 29> response{};
    receive_all(socket.get(), response);
    check(response[8] == 255, "malformed request was not rejected");
}

void check_indexed_blocks(const Chain& chain, std::span<const Block> blocks) {
    check(chain.genesis_id() == block_id(genesis_block(chain.params()).header),
          "indexed chain has the configured genesis");
    for (const auto& block : blocks) {
        const auto id = block_id(block.header);
        check(chain.active_id(block.header.height) == id && chain.is_active(id),
              "active index differs from the expected persisted branch");
    }
}

void integration() {
    Directory directory;
    ConsensusParams params;
    params.coinbase_maturity = 1;
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    const auto source_path = directory.path / "source";
    Hash expected_tip{};
    Block invalid;
    {
        Node source(source_path, params);
        invalid = source.mine(alice.owner());
        source.mine(alice.owner());
        expected_tip = source.chain().tip();
    }
    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        serve(source, port, 10);
        if (source.pending().size() != 1) throw Error("server mempool has the wrong accepted transaction count");
    });
    Node client(directory.path / "client", params);
    check(complete_sync(client, port) == 2, "peer did not transfer two blocks");
    check(client.chain().tip() == expected_tip, "peer tip mismatch");
    check(client.balance(alice.owner()) == 100 * COIN, "synced UTXO balance mismatch");
    check(complete_sync(client, port) == 0, "duplicate blocks were counted as new");
    const auto payment = client.payment(alice, bob.owner(), COIN, 1000);
    check(relay_transaction(payment, port) == transaction_id(payment), "transaction relay acknowledgement mismatch");
    auto modified = payment;
    ++modified.outputs.front().amount;
    rejects([&] { relay_transaction(modified, port); }, "peer accepted a modified signed payment");

    auto wrong_network = hello(params);
    wrong_network[4] ^= 1;
    rejects_frame(port, frame(HELLO, wrong_network));
    auto legacy = hello(params);
    legacy[0] = 1;
    rejects_frame(port, frame(HELLO, legacy));
    auto oversized = frame(HELLO, {});
    const auto size = static_cast<std::uint32_t>(MAX_BLOCK_BYTES + 1);
    for (unsigned i = 0; i < 4; ++i) oversized[9 + i] = static_cast<Byte>(size >> (8U * i));
    rejects_frame(port, oversized);
    // This is smaller than a block, but too large for HELLO. Send only the
    // header; the server must reject without waiting for the claimed payload.
    auto wrong_length = frame(HELLO, Bytes(57));
    wrong_length.resize(29);
    rejects_frame(port, wrong_length);
    auto bad_checksum = frame(HELLO, hello(params));
    bad_checksum[13] ^= 1;
    rejects_frame(port, bad_checksum);
    const auto complete = frame(HELLO, hello(params));
    rejects_frame(port, Bytes(complete.begin(), complete.begin() + 10), true);
    server.finish();

    {
        Node source(source_path, params);
        check(source.pending().size() == 1, "relayed transaction was not persisted");
        check(transaction_id(source.pending().front()) == transaction_id(payment), "wrong transaction persisted");
        source.mine(alice.owner());
        check(source.balance(bob.owner()) == COIN, "relayed payment was not mined");
    }

    // A valid transport checksum does not authorize an invalid block body.
    invalid.transactions.front().outputs.front().owner.front() ^= 1;
    const auto bad_port = free_port();
    Child malicious([&] {
        auto listener = listen_raw(bad_port);
        auto socket = accept_raw(listener.get());
        const auto genesis = block_id(genesis_block(params).header);
        if (begin_mock_sync(socket.get(), params) != locator_payload({genesis}))
            throw Error("unexpected initial locator");
        send_all(socket.get(), frame(HEADERS, page_payload(genesis, false, {invalid.header})));
        if (expect_frame(socket.get(), GETBLOCK) != hash_bytes(block_id(invalid.header)))
            throw Error("invalid block was not requested by its valid header");
        send_all(socket.get(), frame(BLOCK, encode_block(invalid)));
        expect_disconnect(socket.get());
    });
    Node victim(directory.path / "victim", params);
    const auto original_tip = victim.chain().tip();
    rejects([&] { sync_peer(victim, bad_port); }, "wire checksum bypassed block validation");
    check(victim.chain().tip() == original_tip && victim.chain().ledger().coins.empty(),
          "invalid incoming block altered the ledger");
    malicious.finish();
}

void competing_fork() {
    Directory directory;
    ConsensusParams params;
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    const auto source_path = directory.path / "fork-source";
    const auto client_path = directory.path / "fork-client";
    std::vector<Block> remote, local;
    constexpr std::size_t common_blocks = 3;
    constexpr std::size_t local_fork = 37;
    constexpr std::size_t remote_fork = 53;
    constexpr std::size_t received_before_interrupt = 7;
    const auto genesis = block_id(genesis_block(params).header);
    Hash remote_tip{}, local_tip{};
    {
        Node source(source_path, params);
        Node client(client_path, params);
        for (std::size_t i = 0; i < common_blocks; ++i) {
            remote.push_back(source.mine(alice.owner()));
            client.accept_block(remote.back());
        }
        for (std::size_t i = 0; i < local_fork; ++i)
            local.push_back(client.mine(alice.owner()));
        for (std::size_t i = 0; i < remote_fork; ++i)
            remote.push_back(source.mine(bob.owner()));
        local_tip = client.chain().tip();
        remote_tip = source.chain().tip();
        for (const auto& block : local) source.accept_block(block);
        check(source.chain().contains(local_tip) && source.chain().tip() == remote_tip,
              "source must retain a losing side branch");

        // Simulate an interruption before the competing fork overtakes the
        // local tip. Include known common blocks in the page and check every
        // request so a count of new imports cannot hide duplicate downloads.
        const auto port = free_port();
        Child interrupted([&] {
            auto listener = listen_raw(port);
            auto socket = accept_raw(listener.get());
            const auto locator = begin_mock_sync(socket.get(), params);
            if (locator.size() < 52 ||
                !std::equal(genesis.begin(), genesis.end(), locator.end() - 48))
                throw Error("locator omitted genesis");
            std::vector<BlockHeader> headers;
            for (std::size_t i = 0; i < PAGE_HEADERS; ++i)
                headers.push_back(remote[i].header);
            send_all(socket.get(), frame(HEADERS, page_payload(genesis, true, headers)));
            for (std::size_t i = common_blocks; i <= common_blocks + received_before_interrupt; ++i) {
                if (expect_frame(socket.get(), GETBLOCK) != hash_bytes(block_id(remote[i].header)))
                    throw Error("client requested a known or out-of-order block");
                if (i < common_blocks + received_before_interrupt)
                    send_all(socket.get(), frame(BLOCK, encode_block(remote[i])));
            }
            // Disconnect without returning the last requested block.
        });
        rejects([&] { sync_peer(client, port); }, "interrupted sync unexpectedly succeeded");
        interrupted.finish();
        check(client.chain().tip() == local_tip, "short competing fork replaced local chain");
        for (std::size_t i = common_blocks; i < common_blocks + received_before_interrupt; ++i)
            check(client.chain().contains(block_id(remote[i].header)), "partial side branch was lost");
        check(!client.chain().contains(block_id(remote[common_blocks + received_before_interrupt].header)),
              "unreceived block was added");
    }

    // The latest stored side-branch block belongs in the initial locator
    // after restart. Stop again after 17 bodies, while the fork is still losing,
    // then restart and resume without downloading any previously stored body.
    constexpr std::size_t limited_blocks = 17;
    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        check_indexed_blocks(source.chain(), remote);
        serve(source, port, 11);
    });
    {
        Node client(client_path, params);
        check(client.chain().tip() == local_tip, "restart lost the local best chain");
        check(client.loaded_chainstate(), "interrupted client did not restore its cached chain");
        check_indexed_blocks(client.chain(), std::span<const Block>(remote).first(common_blocks));
        check_indexed_blocks(client.chain(), local);
        check(!client.chain().is_active(block_id(remote[common_blocks].header)),
              "restored side branch became active before it accumulated enough work");
        SyncLimits limits;
        limits.max_blocks = limited_blocks;
        const auto partial = sync_peer(client, port, limits);
        check(partial.stop == SyncStop::block_limit && partial.new_blocks == limited_blocks,
              "whole-sync block limit did not stop within the second page");
        check(client.chain().tip() == local_tip, "limited side branch replaced the stronger local chain");
        const auto next = common_blocks + received_before_interrupt + limited_blocks;
        check(client.chain().contains(block_id(remote[next - 1].header)) &&
              !client.chain().contains(block_id(remote[next].header)),
              "block-limited sync stored too many or too few side-branch blocks");
    }
    {
        Node client(client_path, params);
        check(client.loaded_chainstate() && client.chain().tip() == local_tip,
              "restart lost the block-limited side branch or selected tip");
        check(complete_sync(client, port) == remote_fork - received_before_interrupt - limited_blocks,
              "resumed sync did not download the remaining competing branch");
        check(client.chain().tip() == remote_tip, "greater competing work did not win");
        check_indexed_blocks(client.chain(), remote);
        check(!client.chain().is_active(local_tip), "synchronized index retains the replaced tip");
        check(client.balance(bob.owner()) == remote_fork * 50 * COIN, "fork UTXO balance mismatch");
        check(client.balance(alice.owner()) == common_blocks * 50 * COIN, "old fork UTXOs survived reorganization");
        check(complete_sync(client, port) == 0, "repeat paged sync added duplicate blocks");
    }
    {
        Node client(client_path, params);
        check(client.chain().tip() == remote_tip, "restarted client lost synchronized chain");
        check(client.loaded_chainstate(), "synchronized client did not restore its cached chain");
        check_indexed_blocks(client.chain(), remote);
        check(!client.chain().is_active(local_tip), "cached index restored a losing branch as active");
    }

    // Exercise the serving side's page state and active-chain restrictions.
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        std::vector<Hash> locator{local_tip};
        for (Byte i = 0; i < 78; ++i)
            locator.push_back(tagged_hash("CupidCoin/test/unknown-locator", Bytes{i}));
        const auto anchor = block_id(remote[common_blocks - 1].header);
        locator.push_back(anchor);
        send_all(socket.get(), frame(GETHEADERS, locator_payload(locator)));
        std::vector<BlockHeader> headers;
        for (std::size_t i = common_blocks; i < common_blocks + PAGE_HEADERS; ++i)
            headers.push_back(remote[i].header);
        check(expect_frame(socket.get(), HEADERS) == page_payload(anchor, true, headers),
              "maximum locator failed to skip unknown and inactive entries");
        send_all(socket.get(), frame(DONE, {}));
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        auto bad = locator_payload({genesis});
        bad[0] = 2;
        send_all(socket.get(), frame(GETHEADERS, bad));
        expect_frame(socket.get(), FAILURE);
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GETHEADERS, locator_payload({local_tip})));
        expect_frame(socket.get(), FAILURE);
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        auto unsolicited = frame(GETBLOCK, hash_bytes(local_tip));
        unsolicited.resize(29);
        send_all(socket.get(), unsolicited);
        expect_frame(socket.get(), FAILURE);
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GETHEADERS, locator_payload({genesis})));
        std::vector<BlockHeader> headers;
        for (std::size_t i = 0; i < PAGE_HEADERS; ++i)
            headers.push_back(remote[i].header);
        check(expect_frame(socket.get(), HEADERS) == page_payload(genesis, true, headers),
              "server did not offer the bounded active-chain page");
        send_all(socket.get(), frame(GETBLOCK, hash_bytes(local_tip)));
        expect_frame(socket.get(), FAILURE);
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GETHEADERS, locator_payload({genesis})));
        expect_frame(socket.get(), HEADERS);
        const auto request = frame(GETBLOCK, hash_bytes(block_id(remote.front().header)));
        send_all(socket.get(), request);
        check(expect_frame(socket.get(), BLOCK) == encode_block(remote.front()),
              "server returned wrong requested body");
        send_all(socket.get(), request);
        expect_frame(socket.get(), FAILURE);
    }
    server.finish();
}

void rejects_bad_pages() {
    Directory directory;
    ConsensusParams params;
    const auto owner = KeyPair::generate().owner();
    const auto genesis_header = genesis_block(params).header;
    const auto genesis = block_id(genesis_header);
    Block first, second;
    {
        Node source(directory.path / "source", params);
        first = source.mine(owner);
        second = source.mine(owner);
    }
    Node client(directory.path / "client", params);

    auto reject_response = [&](const Bytes& response) {
        const auto port = free_port();
        Child peer([&] {
            auto listener = listen_raw(port);
            auto socket = accept_raw(listener.get());
            begin_mock_sync(socket.get(), params);
            send_all(socket.get(), response);
            expect_disconnect(socket.get()); // No GETBLOCK for any header in this page.
        });
        rejects([&] { sync_peer(client, port); }, "client accepted invalid header response");
        peer.finish();
        check(client.chain().tip() == genesis && client.chain().arrival_order().empty(),
              "invalid header response altered the chain");
    };

    auto oversized = frame(HEADERS, Bytes(53 + (PAGE_HEADERS + 1) * BLOCK_HEADER_BYTES));
    oversized.resize(29);
    reject_response(oversized);
    auto malformed = page_payload(genesis, false, {first.header});
    malformed[49] = 2;
    reject_response(frame(HEADERS, malformed));
    reject_response(frame(HEADERS, page_payload(genesis, true, {first.header})));
    reject_response(frame(HEADERS, page_payload(Hash{}, false, {})));
    auto bad = second.header;
    bad.previous.front() ^= 1;
    mine_header(bad, params);
    reject_response(frame(HEADERS, page_payload(genesis, false, {first.header, bad})));
    bad = second.header;
    while (valid_proof(bad, params)) ++bad.nonce;
    reject_response(frame(HEADERS, page_payload(genesis, false, {first.header, bad})));
    bad = second.header;
    bad.bits = 0x3000ffffU;
    mine_header(bad, params);
    reject_response(frame(HEADERS, page_payload(genesis, false, {first.header, bad})));
    bad = first.header;
    bad.timestamp = genesis_header.timestamp;
    mine_header(bad, params);
    reject_response(frame(HEADERS, page_payload(genesis, false, {bad})));
    bad = first.header;
    ++bad.network;
    mine_header(bad, params);
    reject_response(frame(HEADERS, page_payload(genesis, false, {bad})));
    auto unsolicited = frame(BLOCK, encode_block(first));
    unsolicited.resize(29);
    reject_response(unsolicited);

    // A valid block with a different header cannot satisfy a request.
    {
        const auto port = free_port();
        Child peer([&] {
            auto listener = listen_raw(port);
            auto socket = accept_raw(listener.get());
            begin_mock_sync(socket.get(), params);
            send_all(socket.get(), frame(HEADERS, page_payload(genesis, false, {first.header})));
            if (expect_frame(socket.get(), GETBLOCK) != hash_bytes(block_id(first.header)))
                throw Error("client requested the wrong block");
            send_all(socket.get(), frame(BLOCK, encode_block(second)));
            expect_disconnect(socket.get());
        });
        rejects([&] { sync_peer(client, port); }, "client accepted an unrequested body");
        peer.finish();
        check(client.chain().tip() == genesis, "unrequested body altered the chain");
    }

    const auto port = free_port();
    Child server([&] {
        Node source(directory.path / "source", params);
        serve(source, port, 1);
    });
    check(complete_sync(client, port) == 2 && client.chain().tip() == block_id(second.header),
          "rejected responses prevented later valid synchronization");
    server.finish();
}

void retarget_pages() {
    Directory directory;
    ConsensusParams params;
    params.no_retarget = false;
    params.retarget_interval = 32;
    params.target_spacing = 10;
    const auto owner = KeyPair::generate().owner();
    const auto source_path = directory.path / "source";
    std::vector<Block> blocks;
    {
        Node source(source_path, params);
        for (std::uint64_t height = 1; height <= 65; ++height)
            blocks.push_back(source.mine(owner, params.genesis_timestamp + height * params.target_spacing));
    }
    check(blocks[31].header.bits != blocks[30].header.bits,
          "retarget fixture did not change difficulty");
    Node client(directory.path / "client", params);
    for (std::size_t i = 0; i < PAGE_HEADERS; ++i) client.accept_block(blocks[i]);
    const auto anchor = client.chain().tip();

    // This page ends on a retarget. Its difficulty uses headers preceding the
    // usual eleven-header median-time window at the page's anchor.
    const auto bad_port = free_port();
    Child malicious([&] {
        auto listener = listen_raw(bad_port);
        auto socket = accept_raw(listener.get());
        begin_mock_sync(socket.get(), params);
        std::vector<BlockHeader> headers;
        for (std::size_t i = PAGE_HEADERS; i < 2 * PAGE_HEADERS; ++i)
            headers.push_back(blocks[i].header);
        headers.back().bits = headers[headers.size() - 2].bits;
        mine_header(headers.back(), params);
        send_all(socket.get(), frame(HEADERS, page_payload(anchor, true, headers)));
        expect_disconnect(socket.get());
    });
    rejects([&] { sync_peer(client, bad_port); }, "invalid page retarget was accepted");
    malicious.finish();
    check(client.chain().tip() == anchor && client.chain().arrival_order().size() == PAGE_HEADERS,
          "client downloaded bodies before checking the page's retarget");

    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        serve(source, port, 5);
    });
    check(complete_sync(client, port) == blocks.size() - PAGE_HEADERS,
          "paged synchronization failed across difficulty adjustments");
    check(client.chain().tip() == block_id(blocks.back().header), "retarget sync tip mismatch");
    check(complete_sync(client, port) == 0, "retarget sync requested duplicate bodies");
    server.finish();
}

void asert_pages_and_restart() {
    Directory directory;
    ConsensusParams params;
    params.no_retarget = false;
    params.asert = AsertSchedule{128, 0x30100000U};
    params.pow_limit_bits = 0x3100ffffU;
    params.target_spacing = 8;
    const auto owner = KeyPair::generate().owner();
    const auto source_path = directory.path / "asert-source";
    const auto client_path = directory.path / "asert-client";
    std::vector<BlockHeader> page;
    Hash shorter_tip{};
    Work shorter_work{};
    {
        Node source(source_path, params);
        for (std::uint64_t height = 1; height <= 35; ++height) {
            const auto block = source.mine(owner, params.genesis_timestamp + height * 7);
            if (height <= PAGE_HEADERS) page.push_back(block.header);
        }
        check(page.back().bits != page.front().bits, "ASERT fixture never adjusted its target");
        check(source.chain().validation_ancestry(source.chain().tip()).size() == 11,
              "ASERT needed more than the median-time window");
        shorter_tip = source.chain().tip();
        shorter_work = source.chain().work();
        source.verify();
    }
    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        serve(source, port, 4);
    });
    const auto alternate = block_id(page[1]);
    Hash taller_tip{};
    {
        Node client(client_path, params);
        for (std::uint64_t height = 1; height <= 40; ++height)
            client.mine(owner, params.genesis_timestamp + height * 40);
        taller_tip = client.chain().tip();
        check(client.chain().work() < shorter_work, "longer ASERT branch did not have less work");

        const auto bad_port = free_port();
        const auto genesis = client.chain().genesis_id();
        Child wrong_target([&] {
            auto listener = listen_raw(bad_port);
            auto socket = accept_raw(listener.get());
            begin_mock_sync(socket.get(), params);
            page.back().bits = params.pow_limit_bits;
            mine_header(page.back(), params);
            send_all(socket.get(), frame(HEADERS, page_payload(genesis, true, page)));
            expect_disconnect(socket.get());
        });
        rejects([&] { sync_peer(client, bad_port); }, "ASERT accepted a wrong target with valid proof");
        wrong_target.finish();
        check(client.chain().tip() == taller_tip && client.chain().arrival_order().size() == 40,
              "ASERT admitted bodies from a page with an invalid target");

        SyncLimits limits;
        limits.max_blocks = 2;
        const auto partial = sync_peer(client, port, limits);
        check(partial.stop == SyncStop::block_limit && partial.new_blocks == 2 &&
              client.chain().contains(alternate) && client.chain().tip() == taller_tip,
              "bounded ASERT download did not retain a losing branch");
    }
    {
        auto mismatched = params;
        ++mismatched.asert->half_life;
        rejects([&] { Node different(client_path, mismatched); }, "chainstate accepted a changed ASERT schedule");
        mismatched = params;
        mismatched.asert->initial_bits = 0x30200000U;
        rejects([&] { Node different(client_path, mismatched); }, "chainstate accepted a changed ASERT anchor");
    }
    {
        Node client(client_path, params);
        check(client.chain().contains(alternate) && client.chain().tip() == taller_tip,
              "reopening lost the losing ASERT branch");
        check(complete_sync(client, port) == 33 && client.chain().tip_header().height == 35 &&
              client.chain().tip() == shorter_tip && client.chain().work() == shorter_work &&
              !client.chain().is_active(taller_tip), "ASERT sync did not select the shorter branch by work");
        client.verify();
    }
    server.finish();
}

std::vector<BlockHeader> headers_of(std::span<const Block> blocks) {
    std::vector<BlockHeader> headers;
    for (const auto& block : blocks) headers.push_back(block.header);
    return headers;
}

std::size_t page_charge(const ConsensusParams& params, const Hash& anchor, bool more,
                        std::span<const Block> blocks) {
    auto bytes = 2 * frame(HELLO, hello(params)).size() +
                 frame(GETHEADERS, locator_payload({anchor})).size() +
                 frame(HEADERS, page_payload(anchor, more, headers_of(blocks))).size();
    for (const auto& block : blocks)
        bytes += frame(GETBLOCK, hash_bytes(block_id(block.header))).size() + frame(BLOCK, encode_block(block)).size();
    return bytes + frame(DONE, {}).size();
}

bool done_or_closed(int fd) {
    Byte next{};
    ssize_t received = -1;
    do { received = ::recv(fd, &next, 1, MSG_PEEK); } while (received < 0 && errno == EINTR);
    if (received == 0 || (received < 0 && errno == ECONNRESET)) return false;
    if (received < 0) throw Error("test peer did not finish or disconnect");
    expect_frame(fd, DONE);
    return true;
}

void byte_limits_and_deadlines() {
    Directory directory;
    ConsensusParams params;
    Hash owner{};
    owner.back() = 1;
    const auto genesis = block_id(genesis_block(params).header);
    std::vector<Block> blocks;
    const auto source_path = directory.path / "source";
    const auto client_path = directory.path / "client";
    {
        Node source(source_path, params);
        for (std::size_t i = 0; i < 33; ++i) blocks.push_back(source.mine(owner));
    }
    const auto first_page = std::span<const Block>(blocks).first(PAGE_HEADERS);
    const auto first_charge = page_charge(params, genesis, true, first_page);
    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        serve(source, port, 3);
    });
    {
        Node client(client_path, params);
        SyncLimits limits;
        limits.max_bytes = first_charge;
        const auto partial = sync_peer(client, port, limits);
        check(partial.stop == SyncStop::byte_limit && partial.new_blocks == PAGE_HEADERS &&
              partial.charged_bytes == first_charge,
              "whole-sync byte budget did not include the complete first page and framing");
        check(client.chain().tip() == block_id(blocks[PAGE_HEADERS - 1].header),
              "byte-limited sync accepted a block from a later page");
    }
    {
        Node client(client_path, params);
        check(client.loaded_chainstate(), "byte-limited progress did not survive restart");
        check(complete_sync(client, port) == blocks.size() - PAGE_HEADERS,
              "resumed byte-limited sync did not fetch exactly the missing blocks");
        check(client.chain().tip() == block_id(blocks.back().header), "byte-limited resume selected the wrong tip");
    }
    server.finish();

    // Completion at an exact cap is allowed only if the closing DONE frame fits.
    const auto one_block = std::span<const Block>(blocks).first(1);
    const auto complete_charge = page_charge(params, genesis, false, one_block);
    for (const bool omit_done : {false, true}) {
        const auto single_port = free_port();
        const auto suffix = omit_done ? "short-done" : "exact";
        Child single([&] {
            Node source(directory.path / (std::string(suffix) + "-source"), params);
            source.accept_block(blocks.front());
            serve(source, single_port, 1);
        });
        Node client(directory.path / suffix, params);
        SyncLimits limits;
        limits.max_blocks = 1;
        limits.max_bytes = complete_charge - (omit_done ? 1 : 0);
        const auto result = sync_peer(client, single_port, limits);
        check(result.new_blocks == 1 && result.stop == (omit_done ? SyncStop::byte_limit : SyncStop::complete),
              "exact block/byte limit completion or DONE reservation is incorrect");
        check(result.charged_bytes == complete_charge - (omit_done ? frame(DONE, {}).size() : 0),
              "rejected DONE bytes were counted as admitted");
        single.finish();
    }

    // A peer can offer old, valid headers. They still consume the operation's
    // byte allowance even though none of their bodies need downloading.
    {
        Node client(client_path, params);
        const auto known_port = free_port();
        Child known([&] {
            auto listener = listen_raw(known_port);
            for (std::size_t offset = 0; offset < blocks.size(); offset += PAGE_HEADERS) {
                auto socket = accept_raw(listener.get());
                begin_mock_sync(socket.get(), params);
                const auto count = std::min(PAGE_HEADERS, blocks.size() - offset);
                const auto anchor = offset == 0 ? genesis : block_id(blocks[offset - 1].header);
                const auto headers = headers_of(std::span<const Block>(blocks).subspan(offset, count));
                send_all(socket.get(), frame(HEADERS, page_payload(anchor, offset + count < blocks.size(), headers)));
                if (!done_or_closed(socket.get())) return;
            }
        });
        SyncLimits limits;
        limits.max_bytes = 4000;
        const auto result = sync_peer(client, known_port, limits);
        check(result.stop == SyncStop::byte_limit && result.new_blocks == 0 && result.charged_bytes <= limits.max_bytes,
              "known header pages bypassed the shared byte allowance");
        check(client.chain().tip() == block_id(blocks.back().header), "known header pages changed the selected chain");
        known.finish();
    }

    // Neither page individually reaches 800 ms. Their combined waits do.
    // Bind before starting the clock so process startup is not the tested delay.
    {
        Node client(client_path, params);
        const auto slow_port = free_port();
        auto listener = listen_raw(slow_port);
        Child slow([&] {
            {
                auto socket = accept_raw(listener.get());
                begin_mock_sync(socket.get(), params);
                std::this_thread::sleep_for(std::chrono::milliseconds(450));
                send_all(socket.get(), frame(HEADERS, page_payload(genesis, true, headers_of(first_page))));
                expect_frame(socket.get(), DONE);
            }
            auto socket = accept_raw(listener.get());
            begin_mock_sync(socket.get(), params);
            std::this_thread::sleep_for(std::chrono::milliseconds(450));
            Byte next{};
            const auto received = ::recv(socket.get(), &next, 1, MSG_PEEK | MSG_DONTWAIT);
            if (received == 0 || (received < 0 && errno == ECONNRESET)) return;
            if (received >= 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
                throw Error("unexpected client state during deadline test");
            // A client that reset its deadline gets a valid final page, allowing
            // the parent assertion to distinguish that bug from a normal stop.
            send_all(socket.get(), frame(HEADERS, page_payload(block_id(blocks[15].header), false,
                headers_of(std::span<const Block>(blocks).subspan(16, 1)))));
            expect_frame(socket.get(), DONE);
        });
        SyncLimits limits;
        limits.max_duration = std::chrono::milliseconds(800);
        const auto result = sync_peer(client, slow_port, limits);
        check(result.stop == SyncStop::time_limit && result.new_blocks == 0,
              "operation deadline restarted at the next page");
        slow.finish();
    }
}

void budget_frame_boundaries() {
    Directory directory;
    ConsensusParams params;
    Hash owner{};
    owner.back() = 1;
    Block block;
    {
        Node source(directory.path / "source", params);
        block = source.mine(owner);
    }
    const auto genesis = block_id(genesis_block(params).header);
    const auto prefix = 2 * frame(HELLO, hello(params)).size() +
                        frame(GETHEADERS, locator_payload({genesis})).size() +
                        frame(HEADERS, page_payload(genesis, false, {block.header})).size() +
                        frame(GETBLOCK, hash_bytes(block_id(block.header))).size() + 29;
    for (const bool malformed : {false, true}) {
        Node client(directory.path / (malformed ? "malformed" : "unaffordable"), params);
        const auto port = free_port();
        Child peer([&] {
            auto listener = listen_raw(port);
            auto socket = accept_raw(listener.get());
            begin_mock_sync(socket.get(), params);
            send_all(socket.get(), frame(HEADERS, page_payload(genesis, false, {block.header})));
            expect_frame(socket.get(), GETBLOCK);
            auto header = frame(BLOCK, encode_block(block));
            const auto advertised = static_cast<std::uint32_t>(MAX_BLOCK_BYTES + (malformed ? 1 : 0));
            for (unsigned i = 0; i < 4; ++i) header[9 + i] = static_cast<Byte>(advertised >> (8U * i));
            header.resize(29);
            send_all(socket.get(), header);
            // No payload is sent: admission must stop at its size, before an
            // allocation or blocking read of the advertised maximum-size body.
            expect_disconnect(socket.get());
        });
        SyncLimits limits;
        limits.max_bytes = prefix + 1;
        if (malformed) {
            rejects([&] { (void)sync_peer(client, port, limits); },
                    "malformed advertised size was converted to a byte-limit result");
        } else {
            const auto result = sync_peer(client, port, limits);
            check(result.stop == SyncStop::byte_limit && result.new_blocks == 0 && result.charged_bytes == prefix,
                  "unaffordable body was read or charged before rejecting its reservation");
        }
        check(client.chain().tip() == genesis, "rejected body changed the selected ledger");
        peer.finish();
    }

    // Admit a valid HELLO payload, read its first byte, then wait for the deadline.
    Node client(directory.path / "partial-frame", params);
    const auto port = free_port();
    auto listener = listen_raw(port);
    Child stalled([&] {
        auto socket = accept_raw(listener.get());
        expect_frame(socket.get(), HELLO);
        auto response = frame(HELLO, hello(params));
        response.resize(30);
        send_all(socket.get(), response);
        expect_disconnect(socket.get());
    });
    SyncLimits limits;
    limits.max_duration = std::chrono::milliseconds(250);
    const auto start = std::chrono::steady_clock::now();
    const auto result = sync_peer(client, port, limits);
    check(result.stop == SyncStop::time_limit && result.new_blocks == 0 &&
          result.charged_bytes == 2 * frame(HELLO, hello(params)).size(),
          "partial admitted frame did not retain its reservation at the time limit");
    check(std::chrono::steady_clock::now() - start < std::chrono::seconds(3),
          "socket receive ignored the shorter operation deadline");
    stalled.finish();
}

void budget_options() {
    Directory directory;
    Node client(directory.path / "client");
    const auto port = free_port();
    auto listener = listen_raw(port);
    for (const auto stop : {SyncStop::block_limit, SyncStop::byte_limit, SyncStop::time_limit}) {
        SyncLimits limits;
        if (stop == SyncStop::block_limit) limits.max_blocks = 0;
        if (stop == SyncStop::byte_limit) limits.max_bytes = 0;
        if (stop == SyncStop::time_limit) limits.max_duration = std::chrono::milliseconds::zero();
        const auto result = sync_peer(client, port, limits);
        check(result.stop == stop && result.new_blocks == 0 && result.charged_bytes == 0,
              "zero allowance did not stop before peer work");
    }
    SyncLimits zero{0, 0, std::chrono::milliseconds::zero()};
    check(sync_peer(client, port, zero).stop == SyncStop::time_limit, "zero-limit precedence changed");
    rejects([&] { (void)sync_peer(client, 0, zero); }, "zero allowance masked an invalid peer port");
    for (const auto duration : {std::chrono::milliseconds(-1), std::chrono::milliseconds::max()}) {
        auto invalid = zero;
        invalid.max_duration = duration;
        rejects([&] { (void)sync_peer(client, port, invalid); }, "invalid duration reached deadline arithmetic");
    }
    pollfd pending{listener.get(), POLLIN, 0};
    check(::poll(&pending, 1, 0) == 0, "zero or invalid allowances opened a peer connection");

    SyncLimits limits;
    limits.max_duration = std::chrono::milliseconds(100);
    const auto start = std::chrono::steady_clock::now();
    const auto result = sync_peer(client, free_port(), limits);
    check(result.stop == SyncStop::time_limit && result.new_blocks == 0 && result.charged_bytes == 0,
          "connection retries did not respect the operation deadline");
    check(std::chrono::steady_clock::now() - start < std::chrono::seconds(3),
          "connection retries used their full independent timeout");
}

void headers_do_not_load_bodies() {
    Directory directory;
    ConsensusParams params;
    Hash owner{};
    owner.back() = 1;
    std::vector<Block> blocks;
    const auto source_path = directory.path / "source";
    {
        Node source(source_path, params);
        for (std::size_t i = 0; i < 2; ++i) blocks.push_back(source.mine(owner));
    }
    const auto port = free_port();
    const auto genesis = block_id(genesis_block(params).header);
    Child server([&] {
        Node source(source_path, params);
        sqlite3* database = nullptr;
        if (sqlite3_open_v2((source_path / "chainstate.sqlite").c_str(), &database,
                            SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            sqlite3_close(database);
            throw Error("cannot open body-corruption fixture");
        }
        const auto result = sqlite3_exec(database,
            "PRAGMA foreign_keys=OFF; UPDATE blocks SET body_hash=zeroblob(48) WHERE arrival=1;"
            "DELETE FROM blocks WHERE arrival=2", nullptr, nullptr, nullptr);
        sqlite3_close(database);
        if (result != SQLITE_OK) throw Error("cannot corrupt body checksum and remove known body fixture");
        serve(source, port, 4);
    });
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GETHEADERS, locator_payload({genesis})));
        check(expect_frame(socket.get(), HEADERS) == page_payload(genesis, false, headers_of(blocks)),
              "header serving unnecessarily read a stored block body");
        send_all(socket.get(), frame(DONE, {}));
    }
    Node client(directory.path / "client", params);
    rejects([&] { (void)sync_peer(client, port); }, "body serving ignored a stored checksum mismatch");
    check(client.chain().tip() == genesis && client.chain().arrival_order().empty(),
          "invalid on-demand body changed the receiving chain");
    client.accept_block(blocks.front());
    rejects([&] { (void)fetch_historical_body(client, PeerEndpoint::loopback(port),
                                             block_id(blocks.front().header)); },
            "corrupt known body was reported as unavailable or returned");
    client.accept_block(blocks.back());
    rejects([&] { (void)fetch_historical_body(client, PeerEndpoint::loopback(port),
                                             block_id(blocks.back().header)); },
            "missing known body row was reported as unavailable or returned");
    server.finish();
}

void historical_body_requests() {
    Directory directory;
    ConsensusParams params;
    const auto source_path = directory.path / "source";
    const auto client_path = directory.path / "client";
    { Node seed(client_path, params, ChainstateMode::persistent_branches); }
    Node client(client_path, params, ChainstateMode::indexed_metadata, {}, unix_time, std::nullopt, true);
    check(client.chain().indexed_metadata() && client.chain().disk_selected(),
          "historical fixture did not use authenticated indexed metadata");
    Hash owner{};
    owner.front() = 1;
    Block first, tip, side, missing;
    {
        Node source(source_path, params);
        first = source.mine(owner);
        tip = source.mine(owner);
        ++owner.front();
        Node fork(directory.path / "fork", params);
        side = fork.mine(owner);
        source.accept_block(side);
        ++owner.front();
        Node other(directory.path / "other", params);
        missing = other.mine(owner);
    }
    for (const auto& block : {first, tip, side, missing}) client.accept_block(block);
    const auto tip_id = block_id(tip.header);
    const auto side_id = block_id(side.header);
    const auto missing_id = block_id(missing.header);
    check(client.chain().tip() == tip_id && !client.chain().is_active(side_id),
          "historical fixture did not retain an inactive block");
    const auto arrivals = [&] {
        std::vector<Hash> ids;
        client.chain().visit_arrivals([&](const Hash& id) { ids.push_back(id); });
        return ids;
    };
    const auto initial_arrivals = arrivals();
    const auto port = free_port();
    const auto peer = PeerEndpoint::loopback(port);
    Child server([&] {
        Node source(source_path, params);
        serve(source, port, 14);
    });
    const auto base_charge = 2 * frame(HELLO, hello(params)).size() +
                             frame(GET_BODY_BY_ID, hash_bytes(tip_id)).size() + 29;
    for (const auto& block : {tip, side, genesis_block(params)}) {
        const auto encoded = encode_block(block);
        const auto result = fetch_historical_body(client, peer, block_id(block.header));
        check(result.stop == SyncStop::complete && result.body == encoded &&
              result.charged_bytes == base_charge + encoded.size(),
              "historical body request did not return exact bytes within frame accounting");
    }
    const auto unavailable = fetch_historical_body(client, peer, missing_id);
    check(unavailable.stop == SyncStop::complete && !unavailable.body &&
          unavailable.charged_bytes == base_charge + Hash{}.size(),
          "unknown remote block did not return explicit unavailability");
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GETBLOCK, hash_bytes(tip_id)));
        check(expect_frame(socket.get(), FAILURE).empty(), "unscoped GETBLOCK was accepted");
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GETHEADERS, locator_payload({tip_id})));
        check(expect_frame(socket.get(), HEADERS) == page_payload(tip_id, false, {}),
              "same-tip header page was not empty");
        send_all(socket.get(), frame(GET_BODY_BY_ID, hash_bytes(side_id)));
        check(expect_frame(socket.get(), FAILURE).empty(), "historical request bypassed page scope");
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GET_BODY_BY_ID, hash_bytes(side_id)));
        check(expect_frame(socket.get(), BLOCK) == encode_block(side), "raw historical response differed");
        expect_disconnect(socket.get());
    }
    for (const auto length : {47, 49}) {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        auto invalid = frame(GET_BODY_BY_ID, Bytes(length));
        invalid.resize(29); // Reject the length without waiting for the body.
        send_all(socket.get(), invalid);
        check(expect_frame(socket.get(), FAILURE).empty(), "historical request admitted a malformed ID length");
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GET_BODY_SESSION, hash_bytes(missing_id)));
        check(expect_frame(socket.get(), BODY_UNAVAILABLE) == hash_bytes(missing_id),
              "an archive session did not identify its unavailable first body");
        send_all(socket.get(), frame(GET_BODY_BY_ID, hash_bytes(side_id)));
        check(expect_frame(socket.get(), BLOCK) == encode_block(side), "an archive session lost the inactive body");
        check(::shutdown(socket.get(), SHUT_WR) == 0, "cannot finish the archive session early");
        expect_disconnect(socket.get());
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        for (unsigned i = 0; i < 16; ++i) {
            send_all(socket.get(), frame(i == 0 ? GET_BODY_SESSION : GET_BODY_BY_ID, hash_bytes(missing_id)));
            check(expect_frame(socket.get(), BODY_UNAVAILABLE) == hash_bytes(missing_id),
                  "an unavailable body consumed the wrong archive session allowance");
        }
        expect_disconnect(socket.get());
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        send_all(socket.get(), frame(GET_BODY_SESSION, hash_bytes(tip_id)));
        check(expect_frame(socket.get(), BLOCK) == encode_block(tip), "invalid archive session setup");
        send_all(socket.get(), frame(GETHEADERS, locator_payload({tip_id})));
        check(expect_frame(socket.get(), FAILURE).empty(), "an archive session admitted a header request");
    }
    {
        auto socket = connect_raw(port);
        begin_raw_request(socket.get(), params);
        auto invalid = frame(GET_BODY_SESSION, Bytes(47));
        invalid.resize(29);
        send_all(socket.get(), invalid);
        check(expect_frame(socket.get(), FAILURE).empty(), "archive session admitted a malformed ID length");
    }
    check(complete_sync(client, port) == 0, "historical extension changed ordinary synchronization");
    server.finish();
    check(client.chain().tip() == tip_id && arrivals() == initial_arrivals,
          "historical retrieval mutated accepted chain metadata");

    const auto low_port = free_port();
    Child constrained([&] {
        Node source(source_path, params);
        ServeLimits limits;
        limits.max_buffer_bytes = 512;
        serve(source, low_port, 2, limits);
    });
    const auto low_peer = PeerEndpoint::loopback(low_port);
    rejects([&] { (void)fetch_historical_body(client, low_peer, tip_id); },
            "server emitted a body without maximum body credit");
    const auto low_unavailable = fetch_historical_body(client, low_peer, missing_id);
    check(low_unavailable.stop == SyncStop::complete && !low_unavailable.body,
          "unknown block unnecessarily consumed body credit");
    constrained.finish();
}

void historical_body_validation() {
    Directory directory;
    Node client(directory.path / "client");
    const auto params = client.chain().params();
    Hash owner{};
    owner.back() = 1;
    const auto first = client.mine(owner);
    const auto block = client.mine(owner);
    const auto id = block_id(block.header);
    const auto encoded = encode_block(block);
    auto altered = block;
    ++altered.transactions.front().outputs.front().amount;
    const auto bad_body = encode_block(altered);
    check(block_id(altered.header) == id && block_body_checksum(bad_body) != block_body_checksum(encoded),
          "altered body fixture did not preserve header identity");
    const auto port = free_port();
    auto listener = listen_raw(port);
    const auto peer = PeerEndpoint::loopback(port);
    const auto base_charge = 2 * frame(HELLO, hello(params)).size() +
                             frame(GET_BODY_BY_ID, hash_bytes(id)).size() + 29;
    auto begin = [&](int fd) {
        if (expect_frame(fd, HELLO) != hello(params)) throw Error("wrong historical client greeting");
        send_all(fd, frame(HELLO, hello(params)));
        if (expect_frame(fd, GET_BODY_BY_ID) != hash_bytes(id)) throw Error("wrong historical request ID");
    };
    auto truncated = frame(BLOCK, encoded);
    truncated.pop_back();
    auto oversized = frame(BLOCK, {});
    const auto size = static_cast<std::uint32_t>(MAX_BLOCK_BYTES + 1);
    for (unsigned i = 0; i < 4; ++i) oversized[9 + i] = static_cast<Byte>(size >> (8U * i));
    auto corrupt_frame = frame(BLOCK, encoded);
    corrupt_frame[13] ^= 1;
    auto short_unavailable = frame(BODY_UNAVAILABLE, Bytes(47));
    short_unavailable.resize(29);
    auto long_unavailable = frame(BODY_UNAVAILABLE, Bytes(49));
    long_unavailable.resize(29);
    for (const auto& response : {frame(BLOCK, encode_block(first)), frame(BLOCK, bad_body),
                                 frame(BODY_UNAVAILABLE, hash_bytes(block_id(first.header))),
                                 frame(FAILURE, {}), truncated, oversized, corrupt_frame,
                                 short_unavailable, long_unavailable}) {
        Child server([&] {
            auto socket = accept_raw(listener.get());
            begin(socket.get());
            send_all(socket.get(), response);
        });
        rejects([&] { (void)fetch_historical_body(client, peer, id); },
                "historical request accepted an invalid or unsupported response");
        server.finish();
    }
    for (const auto offset : {0, 4, 8}) {
        auto wrong = hello(params);
        wrong[offset] ^= 1; // Version, network and genesis respectively.
        Child server([&] {
            auto socket = accept_raw(listener.get());
            if (expect_frame(socket.get(), HELLO) != hello(params)) throw Error("wrong historical greeting");
            send_all(socket.get(), frame(HELLO, wrong));
            expect_disconnect(socket.get());
        });
        rejects([&] { (void)fetch_historical_body(client, peer, id); },
                "historical client accepted an incompatible greeting");
        server.finish();
    }
    for (const auto stop : {SyncStop::block_limit, SyncStop::byte_limit, SyncStop::time_limit}) {
        SyncLimits limits;
        if (stop == SyncStop::block_limit) limits.max_blocks = 0;
        if (stop == SyncStop::byte_limit) limits.max_bytes = 0;
        if (stop == SyncStop::time_limit) limits.max_duration = std::chrono::milliseconds::zero();
        const auto result = fetch_historical_body(client, peer, id, limits);
        check(result.stop == stop && !result.body && result.charged_bytes == 0,
              "zero historical allowance did not stop before peer work");
    }
    Hash unknown{};
    rejects([&] { (void)fetch_historical_body(client, peer, unknown); },
            "historical client requested an ID without an independent local commitment");
    pollfd pending{listener.get(), POLLIN, 0};
    check(::poll(&pending, 1, 0) == 0, "invalid or zero historical request opened a connection");

    SyncLimits refused_limits;
    refused_limits.max_duration = std::chrono::milliseconds(100);
    const auto start = std::chrono::steady_clock::now();
    const auto refused = fetch_historical_body(client, PeerEndpoint::loopback(free_port()), id, refused_limits);
    check(refused.stop == SyncStop::time_limit && !refused.body && refused.charged_bytes == 0 &&
          std::chrono::steady_clock::now() - start < std::chrono::seconds(3),
          "historical connection retries exceeded the operation deadline");

    for (const auto allowance : {base_charge + encoded.size() - 1, base_charge + encoded.size()}) {
        Child server([&] {
            auto socket = accept_raw(listener.get());
            begin(socket.get());
            send_all(socket.get(), frame(BLOCK, encoded));
        });
        SyncLimits limits;
        limits.max_bytes = allowance;
        const auto result = fetch_historical_body(client, peer, id, limits);
        if (allowance < base_charge + encoded.size()) {
            check(result.stop == SyncStop::byte_limit && !result.body && result.charged_bytes == base_charge,
                  "historical payload exceeded operation allowance");
        } else {
            check(result.stop == SyncStop::complete && result.body == encoded &&
                  result.charged_bytes == allowance, "historical exact frame allowance failed");
        }
        server.finish();
    }
    {
        Child stalled([&] {
            auto socket = accept_raw(listener.get());
            begin(socket.get());
            const auto response = frame(BLOCK, encoded);
            send_all(socket.get(), std::span<const Byte>(response).first(30));
            expect_disconnect(socket.get());
        });
        SyncLimits limits;
        limits.max_duration = std::chrono::milliseconds(300);
        const auto result = fetch_historical_body(client, peer, id, limits);
        check(result.stop == SyncStop::time_limit && !result.body &&
              result.charged_bytes == base_charge + encoded.size(),
              "historical timeout lost admitted frame accounting");
        stalled.finish();
    }
    check(client.chain().tip() == id && client.chain().arrival_count() == 2,
          "historical failure or retry changed accepted state");
}
} // namespace

int main() {
    try {
        integration();
        competing_fork();
        rejects_bad_pages();
        retarget_pages();
        asert_pages_and_restart();
        byte_limits_and_deadlines();
        budget_frame_boundaries();
        budget_options();
        headers_do_not_load_bodies();
        historical_body_requests();
        historical_body_validation();
        std::cout << "network checks passed: " << checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "network test failure: " << error.what() << '\n';
        return 1;
    }
}
