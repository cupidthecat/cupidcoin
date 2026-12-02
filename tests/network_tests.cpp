// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "cupid/network.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <iostream>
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
    check(sync_peer(client, port) == 2, "peer did not transfer two blocks");
    check(client.chain().tip() == expected_tip, "peer tip mismatch");
    check(client.balance(alice.owner()) == 100 * COIN, "synced UTXO balance mismatch");
    check(sync_peer(client, port) == 0, "duplicate blocks were counted as new");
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
    // after restart. The remaining 46 blocks take exactly three pages.
    const auto port = free_port();
    Child server([&] {
        Node source(source_path, params);
        check_indexed_blocks(source.chain(), remote);
        serve(source, port, 10);
    });
    {
        Node client(client_path, params);
        check(client.chain().tip() == local_tip, "restart lost the local best chain");
        check(client.loaded_chainstate(), "interrupted client did not restore its cached chain");
        check_indexed_blocks(client.chain(), std::span<const Block>(remote).first(common_blocks));
        check_indexed_blocks(client.chain(), local);
        check(!client.chain().is_active(block_id(remote[common_blocks].header)),
              "restored side branch became active before it accumulated enough work");
        check(sync_peer(client, port) == remote_fork - received_before_interrupt,
              "resumed sync did not download the remaining competing branch");
        check(client.chain().tip() == remote_tip, "greater competing work did not win");
        check_indexed_blocks(client.chain(), remote);
        check(!client.chain().is_active(local_tip), "synchronized index retains the replaced tip");
        check(client.balance(bob.owner()) == remote_fork * 50 * COIN, "fork UTXO balance mismatch");
        check(client.balance(alice.owner()) == common_blocks * 50 * COIN, "old fork UTXOs survived reorganization");
        check(sync_peer(client, port) == 0, "repeat paged sync added duplicate blocks");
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
    check(sync_peer(client, port) == 2 && client.chain().tip() == block_id(second.header),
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
    check(sync_peer(client, port) == blocks.size() - PAGE_HEADERS,
          "paged synchronization failed across difficulty adjustments");
    check(client.chain().tip() == block_id(blocks.back().header), "retarget sync tip mismatch");
    check(sync_peer(client, port) == 0, "retarget sync requested duplicate bodies");
    server.finish();
}
} // namespace

int main() {
    try {
        integration();
        competing_fork();
        rejects_bad_pages();
        retarget_pages();
        std::cout << "network checks passed: " << checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "network test failure: " << error.what() << '\n';
        return 1;
    }
}
