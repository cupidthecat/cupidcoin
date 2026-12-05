// Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
#include "branch_support.hpp"
#include "cupid/local_rpc.hpp"
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <future>
#include <iostream>
#include <thread>
#include <utility>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
std::atomic<bool> reject_next_peer{false};
std::atomic<bool> delay_next_pool_sync{false};
std::atomic<unsigned> delayed_pool_syncs{0};
constexpr auto short_transport_timeout = std::chrono::milliseconds{300};
// Simulate a slow durable write, without changing the result of fsync.
constexpr auto pool_sync_delay = std::chrono::milliseconds{400};
static_assert(short_transport_timeout < pool_sync_delay);
static_assert(pool_sync_delay < cupid::LOCAL_RPC_TIMEOUT);
}

extern "C" int __real_getsockopt(int, int, int, void*, socklen_t*);
extern "C" int __wrap_getsockopt(int fd, int level, int option, void* value, socklen_t* length) {
    const auto result = __real_getsockopt(fd, level, option, value, length);
    if (result == 0 && level == SOL_SOCKET && option == SO_PEERCRED &&
        *length == sizeof(struct ucred) && reject_next_peer.exchange(false)) {
        auto& cred = *static_cast<struct ucred*>(value);
        cred.uid = cred.uid == 0 ? 1 : 0;
    }
    return result;
}

extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
    if (delay_next_pool_sync.load()) {
        const auto link = "/proc/self/fd/" + std::to_string(fd);
        std::array<char, 4096> path{};
        const auto size = ::readlink(link.c_str(), path.data(), path.size());
        if (size > 0 && std::string_view(path.data(), static_cast<std::size_t>(size)).find("/mempool.dat.tmp.") !=
                std::string_view::npos && delay_next_pool_sync.exchange(false)) {
            ++delayed_pool_syncs;
            std::this_thread::sleep_for(pool_sync_delay);
        }
    }
    return __real_fsync(fd);
}

namespace {
using namespace branch_test;
using namespace std::chrono_literals;

class Socket {
public:
    explicit Socket(int fd) : fd_(fd) { require(fd >= 0, "opened test socket"); }
    ~Socket() { ::close(fd_); }
    Socket(Socket&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    int fd() const { return fd_; }
private:
    int fd_;
};

sockaddr_un address_of(const std::filesystem::path& path) {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    const auto name = path.string();
    require(name.size() < sizeof(address.sun_path), "test socket path fits");
    std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
    return address;
}

Socket raw_connect(const std::filesystem::path& directory) {
    Socket socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    const auto address = address_of(directory / LOCAL_RPC_SOCKET);
    require(::connect(socket.fd(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
            "connected actual Unix socket");
    const timeval timeout{2, 0};
    require(::setsockopt(socket.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
            "set test receive timeout");
    return socket;
}

Socket raw_listener(const std::filesystem::path& directory, int type = SOCK_STREAM) {
    Socket socket(::socket(AF_UNIX, type | SOCK_CLOEXEC, 0));
    const auto path = directory / LOCAL_RPC_SOCKET;
    const auto address = address_of(path);
    require(::bind(socket.fd(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0,
            "bound test socket");
    require(::chmod(path.c_str(), 0600) == 0, "set test socket mode");
    if (type == SOCK_STREAM) require(::listen(socket.fd(), 8) == 0, "listened on test socket");
    return socket;
}

void send_bytes(int fd, std::span<const Byte> data, bool allow_auth_close = false) {
    while (!data.empty()) {
        const auto count = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
        if (count < 0 && errno == EINTR) continue;
        // A credential rejection closes the connection before reading its
        // request. Either the attempted write or the subsequent read may
        // observe that close, depending on which thread runs first.
        if (count < 0 && allow_auth_close && (errno == EPIPE || errno == ECONNRESET)) return;
        require(count > 0, "sent test bytes");
        data = data.subspan(static_cast<std::size_t>(count));
    }
}

Bytes frame(std::span<const Byte> payload) {
    Bytes result;
    result.reserve(4 + payload.size());
    const auto length = static_cast<std::uint32_t>(payload.size());
    for (unsigned i = 0; i < 4; ++i) result.push_back(static_cast<Byte>(length >> (8 * i)));
    result.insert(result.end(), payload.begin(), payload.end());
    return result;
}

Bytes read_response(int fd) {
    Bytes result;
    std::array<Byte, 4096> buffer{};
    for (;;) {
        const auto count = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && errno == ECONNRESET) return result;
        require(count >= 0, "received response without timeout");
        if (count == 0) return result;
        result.insert(result.end(), buffer.begin(), buffer.begin() + count);
    }
}

Bytes raw_request(const std::filesystem::path& directory, std::span<const Byte> wire,
                  bool allow_auth_close = false) {
    const auto socket = raw_connect(directory);
    send_bytes(socket.fd(), wire, allow_auth_close);
    (void)::shutdown(socket.fd(), SHUT_WR);
    return read_response(socket.fd());
}

class Service {
public:
    explicit Service(std::filesystem::path directory,
                     std::chrono::milliseconds timeout = LOCAL_RPC_TIMEOUT)
        : thread_([this, directory = std::move(directory), timeout](std::stop_token stop) {
            try {
                LocalRpcServer server(directory, params, timeout);
                ready_.set_value();
                while (!stop.stop_requested()) server.serve_one(25ms);
            } catch (...) {
                failure_ = std::current_exception();
                try { ready_.set_exception(failure_); } catch (...) {}
            }
        }) {
        ready_.get_future().get();
    }
    ~Service() { thread_.request_stop(); if (thread_.joinable()) thread_.join(); }
    void stop() {
        thread_.request_stop();
        if (thread_.joinable()) thread_.join();
        if (failure_) std::rethrow_exception(failure_);
    }
private:
    std::promise<void> ready_;
    std::exception_ptr failure_;
    std::jthread thread_;
};

void check_rejected(const Bytes& response, Byte operation) {
    require(response == frame(Bytes{1, operation, 1}), "malformed request returned only rejection");
}

void check_transport(const std::filesystem::path& directory) {
    LocalRpcClient client(directory);
    const auto socket = directory / LOCAL_RPC_SOCKET;
    struct stat status{};
    require(::lstat(socket.c_str(), &status) == 0 && S_ISSOCK(status.st_mode) &&
            status.st_uid == ::geteuid() && (status.st_mode & 0777) == 0600,
            "real socket is owner-only");
    rejects("second node cannot start", [&] { LocalRpcServer duplicate(directory, params); });
    require(std::filesystem::exists(socket), "second server preserved active socket");

    require(raw_request(directory, frame(Bytes{2, 1})).empty(), "unknown protocol version closed");
    check_rejected(raw_request(directory, frame(Bytes{1, 255})), 255);
    check_rejected(raw_request(directory, frame(Bytes{1, 1, 42})), 1);
    check_rejected(raw_request(directory, frame(Bytes{1, 2, 1, 0, 0, 0})), 2);
    check_rejected(raw_request(directory, frame(Bytes{1, 2, 0xff, 0xff, 0xff, 0xff})), 2);
    require(raw_request(directory, Bytes{0xff, 0xff, 0xff, 0x7f}).empty(), "oversize frame closed");
    require(raw_request(directory, Bytes{4, 0, 0, 0, 1, 1}).empty(), "truncated frame closed");
    auto trailing = frame(Bytes{1, 1});
    trailing.push_back(0);
    require(raw_request(directory, trailing).empty(), "trailing stream bytes closed");

    reject_next_peer = true;
    require(raw_request(directory, frame(Bytes{1, 1}), true).empty(), "server rejected mismatched peer UID");
    require(!reject_next_peer, "server performed SO_PEERCRED check");
    // The client must reject a wrong UID before sending requests. Use a
    // raw listener without an accepting server to make the injected check
    // unambiguous and to test timeouts separately below.
    require(client.info().tip_height == 1, "healthy service survives malformed peers");
}

void check_partial_frame_timeout(const std::filesystem::path& directory) {
    Service service(directory, short_transport_timeout);
    LocalRpcClient client(directory);
    const auto start = std::chrono::steady_clock::now();
    const auto slow = raw_connect(directory);
    send_bytes(slow.fd(), Bytes{2, 0});
    require(read_response(slow.fd()).empty(), "partial request timed out");
    const auto elapsed = std::chrono::steady_clock::now() - start;
    require(elapsed >= short_transport_timeout, "partial request remained open until deadline");
    require(elapsed < 2s, "server timeout bounded");
    require(client.info().tip_height == 1, "slow client did not wedge service");
    service.stop();
}

void check_queries(const std::filesystem::path& directory, const KeyPair& alice, const KeyPair& bob) {
    const auto alice_owner = alice.owner(), bob_owner = bob.owner();
    const WatchOwners both(std::array{alice_owner, bob_owner});
    Transaction signed_tx;
    {
        Node node(directory, params);
        const auto funding = candidate(node.chain().tip_header(), alice_owner, 1, {}, 0,
                                       std::vector<Amount>{20 * COIN, 30 * COIN});
        node.accept_block(funding, now);
        signed_tx = spend(point(funding.transactions[0]), coin(funding.transactions[0], 1),
                          alice, bob_owner, 1000);
    }
    check_partial_frame_timeout(directory);
    {
        Service service(directory);
        LocalRpcClient client(directory);
        const auto info = client.info();
        require(info.tip_height == 1 && info.pending_count == 0, "info reports selected node");
        const auto balance = client.watch_balance(both);
        require(balance.tip == info.tip && balance.confirmed == 50 * COIN &&
                balance.mature_next_block == 50 * COIN, "watch balance uses selected ledger");
        const auto history = client.watch_history(both, 1, 1, info.tip);
        require(history.history.entries.size() == 1 && history.history.entries.front().received == 50 * COIN,
                "history reports reward");
        rejects("stale history tip", [&] { client.watch_history(both, 1, 1, Hash{}); });
        const auto receipts = client.watch_first_receipts(both, 1, 1, info.tip);
        require(receipts.tip == info.tip && receipts.tip_height == 1 && receipts.entries.size() == 2,
                "first receipts identify the selected snapshot");
        for (std::size_t i = 0; i < both.values().size(); ++i) {
            const auto& receipt = receipts.entries[i];
            require(receipt.owner == both.values()[i] &&
                    receipt.height == (receipt.owner == alice_owner ? std::optional<std::uint64_t>{1} : std::nullopt),
                    "first receipts retain canonical owner order and represent no match");
        }
        rejects("stale receipt tip", [&] { client.watch_first_receipts(both, 1, 1, Hash{}); });
        rejects("receipt range beyond selected tip", [&] { client.watch_first_receipts(both, 1, 2, info.tip); });
        rejects("receipt range over the RPC block limit", [&] {
            client.watch_first_receipts(both, 1, MAX_HISTORY_BLOCKS + 1, info.tip);
        });
        const auto page = client.watch_utxos(both, 1);
        require(page.entries.size() == 1 && page.cursor, "UTXO page returns continuation");
        const auto tail = client.watch_utxos(both, 1, page.cursor);
        require(tail.entries.size() == 1 && !tail.cursor &&
                page.entries.front().amount + tail.entries.front().amount == 50 * COIN,
                "UTXO continuation returns remaining coin");
        require(client.watch_pending(both).entries.empty(), "no pending activity");
        const auto request = client.prepare_payment(alice_owner, bob_owner, COIN, 1000);
        require(inspect_payment_request(request).intent.amount == COIN, "public payment preparation round trip");
        check_transport(directory);

        const auto txid = transaction_id(signed_tx);
        rejects("client checks mandatory expected ID", [&] { client.submit(signed_tx, Hash{}); });
        auto wrong = Bytes{1, 6};
        wrong.resize(2 + Hash{}.size());
        const auto encoded = encode_transaction(signed_tx);
        wrong.insert(wrong.end(), encoded.begin(), encoded.end());
        check_rejected(raw_request(directory, frame(wrong)), 6);
        auto damaged = signed_tx;
        damaged.inputs.front().signature.front() ^= 1;
        rejects("node validates signature even with correct base ID", [&] { client.submit(damaged, txid); },
                "Local RPC request rejected by node");
        require(client.info().pending_count == 0, "rejected transactions did not enter mempool");
        const auto before_syncs = delayed_pool_syncs.load();
        delay_next_pool_sync = true;
        require(client.submit(signed_tx, txid) == txid, "valid signed submission acknowledged");
        require(!delay_next_pool_sync && delayed_pool_syncs == before_syncs + 1,
                "valid submission crossed injected durable pool sync delay");
        require(client.info().pending_count == 1 && client.watch_pending(both).entries.size() == 1,
                "submission visible through node queries");
        require(client.submit(signed_tx, txid) == txid, "existing validated submission is idempotent");
        service.stop();
    }
    require(!std::filesystem::exists(directory / LOCAL_RPC_SOCKET), "graceful stop cleaned socket");
    {
        Service service(directory);
        LocalRpcClient client(directory);
        require(client.info().pending_count == 1, "restart reloads queued payment");
        service.stop();
    }
}

void check_replacement(const std::filesystem::path& directory) {
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    Transaction original, replacement;
    constexpr Amount fee = 10000;
    {
        Node node(directory, params);
        const auto funding = candidate(node.chain().tip_header(), alice.owner(), 1);
        node.accept_block(funding, now);
        const auto& reward = funding.transactions.front();
        original = spend(point(reward), coin(reward, 1), alice, bob.owner(), 100);
        replacement = spend(point(reward), coin(reward, 1), alice, bob.owner(), fee);
    }
    const auto old_id = transaction_id(original), new_id = transaction_id(replacement);
    {
        Service service(directory);
        LocalRpcClient client(directory);
        require(client.submit(original, old_id) == old_id, "ordinary submission precedes replacement");
        rejects("ordinary submit rejects conflicting replacement", [&] { client.submit(replacement, new_id); });
        rejects("client rejects mismatched replacement ID", [&] { client.replace_pending(old_id, replacement, Hash{}, fee); });
        rejects("server rejects mismatched fee approval", [&] { client.replace_pending(old_id, replacement, new_id, fee - 1); });
        auto damaged = replacement;
        damaged.inputs.front().signature.front() ^= 1;
        rejects("server validates replacement signature", [&] { client.replace_pending(old_id, damaged, new_id, fee); });
        require(client.transaction_status(old_id).status == TransactionStatus::pending &&
                client.transaction_status(new_id).status == TransactionStatus::unknown,
                "RPC rejection preserves the original ID");
        require(client.replace_pending(old_id, replacement, new_id, fee) == new_id &&
                client.transaction_status(old_id).status == TransactionStatus::unknown &&
                client.transaction_status(new_id).status == TransactionStatus::pending && client.info().pending_count == 1,
                "explicit RPC replacement acknowledges only the new ID");
        service.stop();
    }
    {
        Node node(directory, params);
        require(node.pending().size() == 1 && encode_transaction(node.pending().front()) == encode_transaction(replacement),
                "RPC replacement restores exact signed bytes");
    }
}

void check_expired_submission(const std::filesystem::path& directory) {
    const auto alice = KeyPair::generate();
    const auto bob = KeyPair::generate();
    Transaction signed_tx;
    {
        Node node(directory, params);
        const auto funding = candidate(node.chain().tip_header(), alice.owner(), 1, {}, 0,
                                       std::vector<Amount>{50 * COIN});
        node.accept_block(funding, now);
        signed_tx = spend(point(funding.transactions[0]), coin(funding.transactions[0], 1),
                          alice, bob.owner(), 1000);
    }
    const auto txid = transaction_id(signed_tx);
    {
        Service service(directory, short_transport_timeout);
        LocalRpcClient client(directory);
        const auto before_syncs = delayed_pool_syncs.load();
        delay_next_pool_sync = true;
        // Synchronous dispatch cannot be interrupted by the transport deadline.
        // The write succeeds, but the expired server must not send a late reply.
        rejects("expired submission loses its acknowledgement", [&] { client.submit(signed_tx, txid); },
                "Local RPC truncated frame or read failure");
        require(!delay_next_pool_sync && delayed_pool_syncs == before_syncs + 1,
                "expired submission crossed injected durable pool sync delay");
        require(client.transaction_status(txid).status == TransactionStatus::pending &&
                client.info().pending_count == 1, "status resolves lost acknowledgement without resubmission");
        service.stop();
    }
    {
        Service service(directory);
        LocalRpcClient client(directory);
        require(client.transaction_status(txid).status == TransactionStatus::pending &&
                client.info().pending_count == 1, "unacknowledged submission survived restart");
        service.stop();
    }
}

Bytes manifest_request(std::span<const Hash> owners, const Hash& tip, const Hash& change,
                       const Hash& recipient, Amount amount, Amount fee) {
    Bytes result{1, 10};
    const auto integer = [&](std::uint64_t value, unsigned width) {
        for (unsigned i = 0; i < width; ++i) result.push_back(static_cast<Byte>(value >> (8 * i)));
    };
    const auto append = [&](const Hash& hash) { result.insert(result.end(), hash.begin(), hash.end()); };
    integer(owners.size(), 4);
    for (const auto& owner : owners) append(owner);
    append(tip);
    append(change);
    append(recipient);
    integer(amount, 8);
    integer(fee, 8);
    return result;
}

void check_manifest(const std::filesystem::path& directory) {
    const auto alice = KeyPair::generate();
    auto bob = KeyPair::generate();
    while (std::abs(static_cast<int>(alice.owner()[0]) - static_cast<int>(bob.owner()[0])) < 2)
        bob = KeyPair::generate();
    const auto change = KeyPair::generate();
    const auto recipient = KeyPair::generate().owner();
    const auto low = std::min(alice.owner(), bob.owner());
    const auto high = std::max(alice.owner(), bob.owner());
    std::vector<Hash> owners{alice.owner(), bob.owner(), change.owner()};
    for (std::uint32_t i = 0; owners.size() < MAX_LOCAL_RPC_PAYMENT_OWNERS; ++i) {
        Hash filler{};
        filler[0] = static_cast<Byte>(low[0] + 1);
        filler[1] = static_cast<Byte>(i);
        filler[2] = static_cast<Byte>(i >> 8);
        if (filler != change.owner()) owners.push_back(filler);
    }
    std::sort(owners.begin(), owners.end());
    require(std::lower_bound(owners.begin(), owners.end(), high) -
            std::lower_bound(owners.begin(), owners.end(), low) >=
                static_cast<std::ptrdiff_t>(MAX_WATCH_OWNERS),
            "funded owners lie in separate selector pages");
    Hash tip{}, old_tip{};
    PaymentRequest direct;
    PaymentRequest direct_rate;
    PaymentRequest direct_policy;
    const EconomicalPaymentPolicy policy{1000, 2000, 100000, 0, 2, false};
    {
        Node node(directory, params);
        node.mine(alice.owner(), now);
        old_tip = node.chain().tip();
        node.mine(bob.owner(), now + 1);
        tip = node.chain().tip();
        direct = node.prepare_payment(WatchOwners(std::array{alice.owner(), bob.owner(), change.owner()}),
                                      change.owner(), recipient, 60 * COIN, 1000);
        bool sent = false;
        direct_rate = node.prepare_payment_batches_at_rate([&]() -> std::optional<WatchOwners> {
            if (std::exchange(sent, true)) return std::nullopt;
            return WatchOwners(std::array{alice.owner(), bob.owner(), change.owner()});
        }, change.owner(), recipient, 60 * COIN, 1000);
        sent = false;
        direct_policy = node.prepare_payment_batches_economical([&]() -> std::optional<WatchOwners> {
            if (std::exchange(sent, true)) return std::nullopt;
            return WatchOwners(std::array{alice.owner(), bob.owner(), change.owner()});
        }, change.owner(), recipient, 60 * COIN, policy);
    }
    {
        Service service(directory, 3s);
        LocalRpcClient client(directory, 3s);
        const auto start = std::chrono::steady_clock::now();
        auto reverse = owners;
        std::reverse(reverse.begin(), reverse.end());
        const auto request = client.prepare_payment_batches(reverse, tip, change.owner(), recipient, 60 * COIN, 1000);
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        std::cout << "1024-owner RPC prepare: " << elapsed.count() << " ms\n";
        require(encode_payment_request(request) == encode_payment_request(direct),
                "max-size manifest selects the same funded coins as direct preparation");
        const auto checked = inspect_payment_request(request);
        require(checked.prevouts.size() == 2 && checked.change == 40 * COIN - 1000 &&
                client.info().pending_count == 0, "exact intent and no reservation");
        const auto rate_request = client.prepare_payment_batches_at_rate(reverse, tip, change.owner(),
                                                                         recipient, 60 * COIN, 1000);
        const auto rate_checked = inspect_payment_request(rate_request);
        require(encode_payment_request(rate_request) == encode_payment_request(direct_rate) &&
                rate_checked.intent.fee == quote_fee(2, 2, 1000).fee &&
                client.info().pending_count == 0, "bounded RPC selects exact rate across owner pages");
        const auto economical = client.prepare_payment_batches_economical(reverse, tip, change.owner(),
            recipient, 60 * COIN, policy);
        require(encode_payment_request(economical) == encode_payment_request(direct_policy) &&
                inspect_economical_payment(economical, policy).terms.excess_fee == 0 &&
                client.info().pending_count == 0, "economical RPC shares selection and review across 1024 owners");
        auto tight = policy;
        tight.max_inputs = 1;
        rejects("economical RPC input cap", [&] {
            client.prepare_payment_batches_economical(owners, tip, change.owner(), recipient, 60 * COIN, tight);
        });
        rejects("stale economical RPC tip", [&] {
            client.prepare_payment_batches_economical(owners, old_tip, change.owner(), recipient, 60 * COIN, policy);
        });
        rejects("stale rate preparation tip", [&] {
            client.prepare_payment_batches_at_rate(owners, old_tip, change.owner(), recipient, 60 * COIN, 1000);
        });
        rejects("stale real selected tip", [&] {
            client.prepare_payment_batches(owners, old_tip, change.owner(), recipient, 60 * COIN, 1000);
        });
        rejects("zero expected tip", [&] {
            client.prepare_payment_batches(owners, {}, change.owner(), recipient, 60 * COIN, 1000);
        }, "tip");
        auto over = owners;
        over.push_back(recipient);
        rejects("client manifest cap", [&] {
            client.prepare_payment_batches(over, tip, change.owner(), recipient, COIN, 1000);
        }, "count");
        auto repeated = owners;
        repeated[MAX_WATCH_OWNERS] = repeated.front();
        rejects("duplicate across pages", [&] {
            client.prepare_payment_batches(repeated, tip, change.owner(), recipient, COIN, 1000);
        }, "duplicate");
        check_rejected(raw_request(directory, frame(manifest_request(over, tip, change.owner(), recipient, COIN, 1000))), 10);
        check_rejected(raw_request(directory, frame(manifest_request(repeated, tip, change.owner(), recipient, COIN, 1000))), 10);
        check_rejected(raw_request(directory, frame(manifest_request(reverse, tip, change.owner(), recipient, COIN, 1000))), 10);
        auto zero = owners;
        zero.front() = {};
        check_rejected(raw_request(directory, frame(manifest_request(zero, tip, change.owner(), recipient, COIN, 1000))), 10);
        check_rejected(raw_request(directory, frame(manifest_request(owners, tip, recipient, recipient, COIN, 1000))), 10);
        auto trailing = manifest_request(owners, tip, change.owner(), recipient, COIN, 1000);
        trailing.push_back(0);
        check_rejected(raw_request(directory, frame(trailing)), 10);
        check_rejected(raw_request(directory, frame(Bytes{1, 10, 0xff, 0xff, 0xff, 0xff})), 10);
        const auto tx = sign_payment_request(request, std::array{alice, bob, change}, change.owner(),
                                             checked.txid, recipient, 60 * COIN, 1000);
        require(client.submit(tx, checked.txid) == checked.txid, "locally signed paged request validates on real node");
        require(client.info().pending_count == 1, "service survives rejected manifests");
        service.stop();
    }
}

void check_work_budget(const std::filesystem::path& directory) {
    const auto dense = KeyPair::generate().owner();
    const auto scattered = KeyPair::generate().owner();
    const auto recipient = KeyPair::generate().owner();
    Hash tip{};
    {
        Node node(directory, params);
        for (std::size_t i = 0; i < MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS + 1; ++i)
            node.mine(scattered, now + i);
        const auto blocks = MAX_LOCAL_RPC_PAYMENT_COIN_ROWS / MAX_OUTPUTS + 1;
        for (std::size_t i = 0; i < blocks; ++i) {
            const auto block = candidate(node.chain().tip_header(), dense, 100 + i, {}, 0,
                                         std::vector<Amount>(MAX_OUTPUTS, 1000));
            node.accept_block(block, now + 10000);
        }
        tip = node.chain().tip();
        const auto prepare = [&](const Hash& owner, Amount amount, const PaymentPreparationLimits& budget) {
            bool sent = false;
            return node.prepare_payment_batches([&]() -> std::optional<WatchOwners> {
                if (std::exchange(sent, true)) return std::nullopt;
                return WatchOwners(std::span(&owner, 1));
            }, owner, recipient, amount, 0, budget);
        };
        const PaymentPreparationLimits bounded{MAX_LOCAL_RPC_PAYMENT_COIN_ROWS,
                                               MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS, std::nullopt};
        const Amount scattered_amount = MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS * 50 * COIN + 1;
        rejects("parent block budget", [&] { prepare(scattered, scattered_amount, bounded); }, "parent-block budget");
        require(prepare(scattered, scattered_amount, {}).transaction.inputs.size() ==
                MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS + 1, "unbounded direct selection retains existing behavior");
        rejects("dense owner row budget", [&] { prepare(dense, 1001, bounded); }, "coin-row budget");
        require(prepare(dense, 1001, {}).transaction.inputs.size() == 2, "dense owner remains usable after rejection");
        auto expired = bounded;
        expired.deadline = std::chrono::steady_clock::now();
        rejects("expired work budget", [&] { prepare(dense, 1001, expired); }, "deadline");
        require(node.chain().tip() == tip && node.pending().empty(), "budget failures never poison or mutate node");
    }
    {
        Service service(directory, 3s);
        LocalRpcClient client(directory, 3s);
        const auto start = std::chrono::steady_clock::now();
        rejects("server parent block cap", [&] {
            client.prepare_payment_batches(std::span(&scattered, 1), tip, scattered, recipient,
                                            MAX_LOCAL_RPC_PAYMENT_PARENT_BLOCKS * 50 * COIN + 1, 0);
        });
        rejects("server dense owner work cap", [&] {
            client.prepare_payment_batches(std::span(&dense, 1), tip, dense, recipient, 1001, 0);
        });
        rejects("server dense owner rate work cap", [&] {
            client.prepare_payment_batches_at_rate(std::span(&dense, 1), tip, dense, recipient, 1001, 1);
        });
        rejects("server dense owner economical work cap", [&] {
            client.prepare_payment_batches_economical(std::span(&dense, 1), tip, dense, recipient, 1001,
                EconomicalPaymentPolicy{1, 2, 1000, 0, 128, false});
        });
        std::cout << "Two capped RPC rejections: " << std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count() << " ms\n";
        require(client.info().tip == tip && client.info().pending_count == 0,
                "server remains responsive after work-limit failures");
        service.stop();
    }
}

void check_confirmation_estimate(const std::filesystem::path& directory) {
    const auto alice = KeyPair::generate();
    const auto recipient = KeyPair::generate().owner();
    ConfirmationFeeEstimate direct;
    Hash previous{};
    {
        Node node(directory, params);
        const auto funding = candidate(node.chain().tip_header(), alice.owner(), 1, {}, 0,
                                       std::vector<Amount>(24, 10000));
        node.accept_block(funding, now);
        previous = node.chain().tip();
        for (std::uint32_t i = 0; i < 24; ++i) {
            const auto& reward = funding.transactions.front();
            const auto tx = spend(point(reward, i), coin(reward, funding.header.height, i), alice, recipient, 0);
            node.submit(tx);
            if (i % 6 == 5) node.mine(alice.owner(), now + i);
        }
        direct = node.estimate_confirmation_fee(1);
        require(direct.status == ConfirmationFeeStatus::estimated && direct.rate_per_kb == 0 &&
                direct.observations == 24 && direct.successes == 24,
                "sufficient real zero-fee admissions produce an explicit zero estimate");
    }
    {
        Service service(directory, 3s);
        LocalRpcClient client(directory, 3s);
        require(client.fee_estimate(1, direct.tip) == direct,
                "typed RPC preserves the exact target, zero rate and mature sample evidence");
        const auto sparse = client.fee_estimate(24, direct.tip);
        require(sparse.status == ConfirmationFeeStatus::insufficient_samples &&
                sparse.immature == 24 && !sparse.rate_per_kb, "RPC does not shorten a sparse target");
        rejects("stale confirmation estimate tip", [&] { client.fee_estimate(1, previous); });
        rejects("invalid confirmation estimate target", [&] { client.fee_estimate(25); });
        service.stop();
    }
}

void check_filesystem(const std::filesystem::path& directory) {
    create_directories_durable(directory);
    const auto socket = directory / LOCAL_RPC_SOCKET;
    const LocalRpcClient client(directory, 100ms);
    require(::chmod(directory.c_str(), 0755) == 0, "made directory nonprivate");
    rejects("server refuses nonprivate directory", [&] { LocalRpcServer server(directory, params); });
    rejects("client refuses nonprivate directory", [&] { client.info(); });
    require(::chmod(directory.c_str(), 0700) == 0, "restored directory mode");
    write_file_new(socket, Bytes{1, 2, 3});
    rejects("server refuses occupied regular file", [&] { LocalRpcServer server(directory, params); });
    rejects("client refuses regular file", [&] { client.info(); });
    require(read_file(socket, 3) == Bytes({1, 2, 3}), "occupied file preserved");
    std::filesystem::remove(socket);
    const auto target = directory / "target";
    write_file_new(target, Bytes{4});
    std::filesystem::create_symlink(target, socket);
    rejects("server refuses symlink socket", [&] { LocalRpcServer server(directory, params); });
    rejects("client refuses symlink socket", [&] { client.info(); });
    require(std::filesystem::is_symlink(socket) && read_file(target, 1) == Bytes{4}, "symlink preserved");
    std::filesystem::remove(socket);
    const auto directory_link = directory.parent_path() / "directory-link";
    std::filesystem::create_directory_symlink(directory, directory_link);
    rejects("server refuses symlink directory", [&] { LocalRpcServer server(directory_link, params); });
    rejects("client refuses symlink directory", [&] { LocalRpcClient(directory_link).info(); });
    rejects("client refuses symlink with trailing slash", [&] {
        LocalRpcClient(directory_link.string() + "/").info();
    });
    std::filesystem::remove(directory_link);
    const auto unsafe = directory / "unsafe";
    create_directories_durable(unsafe);
    require(::chmod(unsafe.c_str(), 0777) == 0, "created unsafe ancestor");
    rejects("server refuses writable nonsticky ancestor", [&] { LocalRpcServer server(unsafe / "node", params); });
    require(!std::filesystem::exists(unsafe / "node"), "unsafe ancestor rejected before creation");
    {
        const auto stale = raw_listener(directory);
    }
    rejects("server refuses stale socket", [&] { LocalRpcServer server(directory, params); });
    rejects("client cannot connect to stale socket", [&] { client.info(); });
    require(std::filesystem::exists(socket), "stale socket preserved");
    std::filesystem::remove(socket);
    {
        const auto wrong_type = raw_listener(directory, SOCK_DGRAM);
        rejects("client refuses datagram socket", [&] { client.info(); });
    }
    std::filesystem::remove(socket);
    {
        const auto listener = raw_listener(directory);
        require(::chmod(socket.c_str(), 0666) == 0, "changed socket mode for rejection");
        rejects("unsafe socket mode", [&] { client.info(); });
        require(::chmod(socket.c_str(), 0600) == 0, "restored socket mode");
        reject_next_peer = true;
        rejects("client refuses mismatched peer UID", [&] { client.info(); });
        require(!reject_next_peer, "client performed SO_PEERCRED check");
        rejects("unresponsive server times out", [&] { client.info(); }, "deadline");
    }
    std::filesystem::remove(socket);
    {
        LocalRpcServer server(directory, params);
        std::filesystem::remove(socket);
        write_file_new(socket, Bytes{9});
        rejects("service detects replaced socket", [&] { server.serve_one(); });
    }
    require(read_file(socket, 1) == Bytes{9}, "cleanup did not unlink replacement");
}

void check_scoped_reply(const std::filesystem::path& directory) {
    create_directories_durable(directory);
    require(::chmod(directory.c_str(), 0700) == 0, "private test socket directory");
    const auto listener = raw_listener(directory);
    const auto profile = testnet_v1_params();
    const auto genesis = block_id(genesis_block(profile).header);
    const auto network = std::array<Byte, 4>{0x54, 0x50, 0x55, 0x43};
    Bytes request{2, 1};
    request.insert(request.end(), network.begin(), network.end());
    request.insert(request.end(), genesis.begin(), genesis.end());
    auto peer = std::async(std::launch::async, [&] {
        Socket connection(::accept4(listener.fd(), nullptr, nullptr, SOCK_CLOEXEC));
        const timeval timeout{2, 0};
        require(::setsockopt(connection.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
                "set test peer receive timeout");
        require(read_response(connection.fd()) == frame(request), "client sent the named profile and genesis");
        Bytes reply{2, 1, 0};
        reply.insert(reply.end(), request.begin() + 2, request.end());
        reply.back() ^= 1;
        send_bytes(connection.fd(), frame(reply));
    });
    const LocalRpcClient client(directory, profile, 2s);
    std::exception_ptr client_failure;
    try { (void)client.info(); }
    catch (...) { client_failure = std::current_exception(); }
    // The peer's socket helpers also update the shared assertion counter.
    // Join before making another assertion on this thread.
    peer.get();
    rejects("client refuses wrong genesis in successful reply", [&] {
        if (client_failure) std::rethrow_exception(client_failure);
    }, "genesis mismatch");
}
} // namespace

int main() {
    std::string_view phase = "filesystem";
    try {
        TemporaryDirectory temporary;
        check_filesystem(temporary.path / "paths");
        phase = "scoped reply";
        check_scoped_reply(temporary.path / "scope");
        phase = "queries and submission";
        check_queries(temporary.path / "queries", KeyPair::generate(), KeyPair::generate());
        phase = "explicit replacement";
        check_replacement(temporary.path / "replacement");
        phase = "expired submission";
        check_expired_submission(temporary.path / "expired-submission");
        phase = "owner manifest";
        check_manifest(temporary.path / "manifest");
        phase = "confirmation estimate";
        check_confirmation_estimate(temporary.path / "confirmation-estimate");
        phase = "work budget";
        check_work_budget(temporary.path / "work-budget");
        std::cout << checks << " local RPC checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << phase << ": " << error.what() << '\n';
        std::cerr << "Delayed pool syncs: " << delayed_pool_syncs.load() << '\n';
        return 1;
    }
}
