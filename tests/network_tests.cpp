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
    put32(result, 1);
    put32(result, params.network);
    const auto genesis = block_id(genesis_block(params).header);
    result.insert(result.end(), genesis.begin(), genesis.end());
    return result;
}

void discard_frame(int fd) {
    std::array<Byte, 29> header{};
    receive_all(fd, header);
    std::uint32_t size = 0;
    for (unsigned i = 0; i < 4; ++i)
        size |= static_cast<std::uint32_t>(header[9 + i]) << (8U * i);
    if (size > MAX_BLOCK_BYTES) throw Error("test peer frame too large");
    Bytes payload(size);
    receive_all(fd, payload);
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
        serve(source, port, 8);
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
    rejects_frame(port, frame(1, wrong_network));
    auto oversized = frame(1, {});
    const auto size = static_cast<std::uint32_t>(MAX_BLOCK_BYTES + 1);
    for (unsigned i = 0; i < 4; ++i) oversized[9 + i] = static_cast<Byte>(size >> (8U * i));
    rejects_frame(port, oversized);
    auto bad_checksum = frame(1, hello(params));
    bad_checksum[13] ^= 1;
    rejects_frame(port, bad_checksum);
    const auto complete = frame(1, hello(params));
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
        Fd listener(::socket(AF_INET, SOCK_STREAM, 0));
        const int reuse = 1;
        ::setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        const auto local = endpoint(bad_port);
        if (::bind(listener.get(), reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0 ||
            ::listen(listener.get(), 1) != 0) throw Error("malicious test peer listen failed");
        Fd socket(::accept(listener.get(), nullptr, nullptr));
        set_timeout(socket.get());
        discard_frame(socket.get());
        send_all(socket.get(), frame(1, hello(params)));
        discard_frame(socket.get());
        send_all(socket.get(), frame(3, encode_block(invalid)));
    });
    Node victim(directory.path / "victim", params);
    const auto original_tip = victim.chain().tip();
    rejects([&] { sync_peer(victim, bad_port); }, "wire checksum bypassed block validation");
    check(victim.chain().tip() == original_tip && victim.chain().ledger().coins.empty(),
          "invalid incoming block altered the ledger");
    malicious.finish();
}
} // namespace

int main() {
    try {
        integration();
        std::cout << "network checks passed: " << checks << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "network test failure: " << error.what() << '\n';
        return 1;
    }
}
